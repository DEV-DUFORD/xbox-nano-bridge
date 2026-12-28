#include "ble_central.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include <bluetooth/gatt_dm.h>
#include <bluetooth/scan.h>
#include <bluetooth/services/bas_client.h>
#include <bluetooth/services/hogp.h>

#include "bridge_state.h"
#include "nano_hid.h"
#include "reconnect.h"
#include "usb_xinput.h"

LOG_MODULE_REGISTER(ble_central, LOG_LEVEL_INF);

#define BLE_APPEARANCE_GAMEPAD  0x03C4U

/* Port-swap combo: Back (0x0020) + LB (0x0100) + RB (0x0200) + D-Pad */
#define COMBO_MOD_MASK          (0x0020U | 0x0100U | 0x0200U)
#define COMBO_DPAD_UP           0x01U
#define COMBO_DPAD_DOWN         0x02U
#define COMBO_DPAD_LEFT         0x04U
#define COMBO_DPAD_RIGHT        0x08U

enum dm_stage {
	DM_STAGE_NONE = 0,
	DM_STAGE_DIS_QUEUED,
	DM_STAGE_DIS_ACTIVE,
	DM_STAGE_HIDS_QUEUED,
	DM_STAGE_HIDS_ACTIVE,
	DM_STAGE_BAS_QUEUED,
	DM_STAGE_BAS_ACTIVE,
};

struct ble_slot {
	uint8_t idx;
	uint8_t port; /* Assigned USB port 0..3 */
	struct bt_conn *conn;
	struct bt_hogp hogp;
	struct bt_hogp_rep_info *gamepad_rep;
	struct bt_hogp_rep_info *rumble_rep;
	struct bt_bas_client bas;

	bool sec_ok;
	bool discovery_started;
	bool has_separate_guide;
	bool guide_pressed;
	bool combo_latched;
	bool key_missing;
	bool inactive_host;
	struct host_check host_check;
	atomic_t input_seen;

	uint16_t vid;
	uint16_t pid;
	uint8_t last_report_raw[64];
	size_t last_report_len;

	enum dm_stage dm_stage;

	struct k_spinlock rumble_lock;
	uint8_t rumble_big;
	uint8_t rumble_small;
	bool rumble_dirty;

	struct k_work hids_ready_work;
	struct k_work hids_subscribe_work;
	struct k_work_delayable dis_delay_work;
	struct k_work_delayable bas_delay_work;
	struct k_work_delayable rumble_work;
	struct k_work_delayable setup_timeout_work;
};

static struct ble_slot g_slots[BRIDGE_MAX_PORTS];

/* Global serialized GATT Discovery Manager state */
static struct ble_slot *g_dm_owner;
static struct bt_gatt_dm *g_dis_dm;
static struct bt_gatt_read_params g_pnp_read_params;
static struct k_work g_dm_pump_work;

/* Global scanner & connecting state */
static struct bt_conn *g_connecting_conn;
static bool g_scanning;
static const struct bt_le_conn_param conn_param = BT_LE_CONN_PARAM_INIT(6, 12, 0, 400);
#define MULTILINK_INTERVAL BT_GAP_US_TO_SCAN_INTERVAL(7500)
#define MULTILINK_WINDOW   BT_GAP_US_TO_SCAN_WINDOW(2500)

static const struct bt_le_scan_param scan_param = {
	.type = BT_LE_SCAN_TYPE_ACTIVE,
	.options = BT_LE_SCAN_OPT_NONE,
	.interval = BT_GAP_MS_TO_SCAN_INTERVAL(30),
	.window = BT_GAP_MS_TO_SCAN_WINDOW(25),
};

#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
BUILD_ASSERT(CONFIG_BT_CTLR_FAL_SIZE >= CONFIG_BT_MAX_PAIRED);
static atomic_t g_auto_active;
static atomic_t g_rearm_on_recycle;
#endif

static struct {
	bt_addr_le_t addr;
	struct reconnect_retry retry;
} g_retries[CONFIG_BT_MAX_PAIRED];

static struct k_work_delayable g_rescan_work;
static struct k_work_delayable g_conn_create_timeout_work;

static void dm_pump(void);
static void schedule_rescan(uint32_t delay_ms);
static void finish_hids_subscribe(struct ble_slot *slot);

/* ---------- Helpers ---------- */

static bool str_contains_ci(const char *haystack, const char *needle)
{
	if (!haystack || !needle || !needle[0]) {
		return false;
	}
	size_t nlen = strlen(needle);
	for (const char *p = haystack; *p != '\0'; p++) {
		size_t i = 0;
		while (i < nlen && p[i] != '\0' &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == nlen) {
			return true;
		}
	}
	return false;
}

static const char *xbox_name_for_pid(uint16_t pid)
{
	switch (pid) {
	case XBOX_NANO_PID_BLE:
		return "Xbox Nano";
	case XBOX_SERIES_PID_BLE:
		return "Xbox Series";
	case XBOX_ONES_PID_BLE:
	case XBOX_ONES_PID_BLE_OLD:
	case XBOX_ONES_PID_BLE_NEW:
		return "Xbox One S";
	case XBOX_ELITE2_PID_BLE:
	case XBOX_ELITE2_PID_BLE_NEW:
		return "Xbox Elite 2";
	case XBOX_ADAPTIVE_PID_BLE:
	case XBOX_ADAPTIVE_PID_BLE_NEW:
		return "Xbox Adaptive";
	default:
		return "Xbox BLE";
	}
}

static struct ble_slot *slot_by_conn(struct bt_conn *conn)
{
	if (conn == NULL) {
		return NULL;
	}
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn == conn) {
			return &g_slots[i];
		}
	}
	return NULL;
}

static struct ble_slot *slot_by_port(uint8_t port)
{
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn != NULL && g_slots[i].port == port) {
			return &g_slots[i];
		}
	}
	return NULL;
}

static struct ble_slot *slot_by_addr(const bt_addr_le_t *addr)
{
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn != NULL &&
		    bt_addr_le_eq(bt_conn_get_dst(g_slots[i].conn), addr)) {
			return &g_slots[i];
		}
	}
	return NULL;
}

static uint8_t active_slot_count(void)
{
	uint8_t n = 0U;
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn != NULL) {
			n++;
		}
	}
	return n;
}

static uint8_t find_lowest_free_port(void)
{
	for (uint8_t p = 0; p < BRIDGE_MAX_PORTS; p++) {
		if (slot_by_port(p) == NULL) {
			return p;
		}
	}
	return 0U;
}

static struct ble_slot *alloc_slot(struct bt_conn *conn)
{
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn == NULL) {
			struct ble_slot *s = &g_slots[i];
			s->port = find_lowest_free_port();
			s->conn = conn;
			s->gamepad_rep = NULL;
			s->rumble_rep = NULL;
			s->sec_ok = false;
			s->discovery_started = false;
			s->has_separate_guide = false;
			s->guide_pressed = false;
			s->combo_latched = false;
			s->key_missing = false;
			s->inactive_host = false;
			s->host_check = (struct host_check){0};
			atomic_clear(&s->input_seen);
			s->vid = XBOX_VID;
			s->pid = 0U;
			s->last_report_len = 0U;
			s->dm_stage = DM_STAGE_NONE;
			s->rumble_dirty = false;
			return s;
		}
	}
	return NULL;
}

/* Port-swap and multi-controller USB interface scaling is driven automatically
 * by usb_xinput_set_port_connected(); evaluate_usb_mode() only surfaces a brief
 * toast when transitioning into multi-controller view.
 */
static void evaluate_usb_mode(void)
{
	static bool was_multi;
	uint8_t n = active_slot_count();
	bool is_multi = (n >= 2U);

	if (is_multi && !was_multi) {
		bridge_state_set_toast("MULTI-PAD USB", 2000);
	}
	was_multi = is_multi;
}

/* ---------- Bond helpers ---------- */

static void count_bonds_cb(const struct bt_bond_info *info, void *user_data)
{
	ARG_UNUSED(info);
	int *count = user_data;
	(*count)++;
}

static int get_bond_count(void)
{
	int count = 0;
	bt_foreach_bond(BT_ID_DEFAULT, count_bonds_cb, &count);
	bridge_state_set_paired_exists(count > 0);
	return count;
}

static struct reconnect_retry *retry_for_peer(const bt_addr_le_t *addr, bool create)
{
	size_t free_idx = ARRAY_SIZE(g_retries);

	for (size_t i = 0; i < ARRAY_SIZE(g_retries); i++) {
		if (g_retries[i].retry.failures == 0U) {
			free_idx = i;
		} else if (bt_addr_le_eq(addr, &g_retries[i].addr)) {
			return &g_retries[i].retry;
		}
	}
	if (!create) {
		return NULL;
	}
	if (free_idx == ARRAY_SIZE(g_retries)) {
		LOG_ERR("No free bonded peer retry entry");
		return NULL;
	}
	bt_addr_le_copy(&g_retries[free_idx].addr, addr);
	return &g_retries[free_idx].retry;
}

static void clear_retry(const bt_addr_le_t *addr)
{
	struct reconnect_retry *retry = retry_for_peer(addr, false);
	if (retry != NULL) {
		*retry = (struct reconnect_retry){0};
	}
}

struct adv_parsed {
	char name[32];
	uint16_t appearance;
	bool has_appearance;
	bool has_ms_mfg;
};

static bool parse_adv_cb(struct bt_data *data, void *user_data)
{
	struct adv_parsed *out = user_data;

	switch (data->type) {
	case BT_DATA_NAME_COMPLETE:
	case BT_DATA_NAME_SHORTENED: {
		size_t n = MIN(data->data_len, sizeof(out->name) - 1U);
		memcpy(out->name, data->data, n);
		out->name[n] = '\0';
		break;
	}
	case BT_DATA_GAP_APPEARANCE:
		if (data->data_len >= 2) {
			out->appearance = sys_get_le16(data->data);
			out->has_appearance = true;
		}
		break;
	case BT_DATA_MANUFACTURER_DATA:
		if (data->data_len >= 2 && sys_get_le16(data->data) == XBOX_VID) {
			out->has_ms_mfg = true;
		}
		break;
	default:
		break;
	}
	return true;
}

/* Workaround for Xbox Wireless / Adaptive BLE controllers that send malformed
 * 128-bit UUIDs like 00002a4a-0000-0000-0000-000000000000 in Find Info replies.
 */
static void patch_broken_uuids(struct bt_gatt_dm *dm)
{
	const struct bt_gatt_dm_attr *attr = NULL;

	while ((attr = bt_gatt_dm_attr_next(dm, attr)) != NULL) {
		if (attr->uuid->type == BT_UUID_TYPE_128) {
			const uint8_t *val = BT_UUID_128(attr->uuid)->val;
			bool needs_fix = true;

			for (int i = 0; i < 16; i++) {
				if (i != 12 && i != 13 && val[i] != 0U) {
					needs_fix = false;
					break;
				}
			}
			if (needs_fix) {
				uint16_t uuid16 = (uint16_t)val[12] | ((uint16_t)val[13] << 8);
				struct bt_uuid_16 *u16 = (struct bt_uuid_16 *)attr->uuid;

				u16->uuid.type = BT_UUID_TYPE_16;
				u16->val = uuid16;
				LOG_INF("Patched malformed Xbox UUID128 -> 0x%04x", uuid16);
			}
		}
	}
}

/* ---------- Per-slot Rumble & Setup Watchdog ---------- */

static void rumble_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ble_slot *slot = CONTAINER_OF(dwork, struct ble_slot, rumble_work);
	k_spinlock_key_t key;
	uint8_t big, small;
	bool dirty;

	if (slot->conn == NULL || slot->rumble_rep == NULL ||
	    !bt_hogp_ready_check(&slot->hogp) || slot->pid == XBOX_NANO_PID_BLE) {
		return;
	}

	key = k_spin_lock(&slot->rumble_lock);
	dirty = slot->rumble_dirty;
	big = slot->rumble_big;
	small = slot->rumble_small;
	slot->rumble_dirty = false;
	k_spin_unlock(&slot->rumble_lock, key);

	if (!dirty) {
		return;
	}

	uint8_t payload[8] = {
		0x0F,
		0x00,
		0x00,
		(uint8_t)(((uint16_t)big * 100U) / 255U),
		(uint8_t)(((uint16_t)small * 100U) / 255U),
		0xFF,
		0x00,
		0xEB,
	};

	(void)bt_hogp_rep_write_wo_rsp(&slot->hogp, slot->rumble_rep,
				       payload, sizeof(payload), NULL);
}

static void setup_timeout_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ble_slot *slot = CONTAINER_OF(dwork, struct ble_slot, setup_timeout_work);

	if (slot->conn == NULL) {
		return;
	}
	LOG_WRN("P%u BLE setup timed out (sec_ok=%d); disconnecting",
		slot->port + 1U, slot->sec_ok);
	bridge_state_set_event("Setup retry");
	bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

/* ---------- Port Swapping ---------- */

void ble_central_swap_ports(uint8_t port_a, uint8_t port_b)
{
	if (port_a >= BRIDGE_MAX_PORTS || port_b >= BRIDGE_MAX_PORTS || port_a == port_b) {
		return;
	}

	struct ble_slot *sa = slot_by_port(port_a);
	struct ble_slot *sb = slot_by_port(port_b);

	if (sa == NULL && sb == NULL) {
		return;
	}

	if (sa != NULL) {
		sa->port = port_b;
	}
	if (sb != NULL) {
		sb->port = port_a;
	}

	bridge_state_port_swap(port_a, port_b);
	/* Atomically swap logical ports without dropping USB */
	usb_xinput_swap_ports(port_a, port_b);

	char msg[28];
	if (sa != NULL && sb != NULL) {
		snprintf(msg, sizeof(msg), "SWAP P%u <-> P%u", port_a + 1U, port_b + 1U);
	} else {
		snprintf(msg, sizeof(msg), "MOVED P%u -> P%u", port_a + 1U, port_b + 1U);
	}
	LOG_INF("%s", msg);
	bridge_state_set_toast(msg, 2500);
	evaluate_usb_mode();
}

static bool handle_port_swap_combo(struct ble_slot *slot,
				   const struct bridge_controller_state *st)
{
	/* Combo: Back (0x0020) + LB (0x0100) + RB (0x0200) + D-Pad */
	if ((st->buttons & COMBO_MOD_MASK) != COMBO_MOD_MASK) {
		slot->combo_latched = false;
		return false;
	}

	uint8_t d = st->dpad;
	if (d == 0U) {
		slot->combo_latched = false;
		return false;
	}

	int target = -1;
	if (d == COMBO_DPAD_UP) {
		target = 0;
	} else if (d == COMBO_DPAD_RIGHT) {
		target = 1;
	} else if (d == COMBO_DPAD_DOWN) {
		target = 2;
	} else if (d == COMBO_DPAD_LEFT) {
		target = 3;
	}

	if (target >= 0 && !slot->combo_latched) {
		slot->combo_latched = true;
		if ((uint8_t)target != slot->port) {
			ble_central_swap_ports(slot->port, (uint8_t)target);
		} else {
			char msg[28];
			snprintf(msg, sizeof(msg), "ALREADY ON P%u", slot->port + 1U);
			bridge_state_set_toast(msg, 1500);
		}
	}

	/* Suppress combo buttons from leaking to the USB host game */
	return true;
}

/* ---------- Battery Service Client ---------- */

static void bas_notify_cb(struct bt_bas_client *bas, uint8_t battery_level)
{
	struct ble_slot *slot = CONTAINER_OF(bas, struct ble_slot, bas);
	if (battery_level <= BT_BAS_VAL_MAX) {
		bridge_state_port_set_battery(slot->port, battery_level);
		usb_xinput_set_port_battery(slot->port, battery_level);
	}
}

static void bas_read_cb(struct bt_bas_client *bas, uint8_t battery_level, int err)
{
	struct ble_slot *slot = CONTAINER_OF(bas, struct ble_slot, bas);
	if (err == 0 && battery_level <= BT_BAS_VAL_MAX) {
		LOG_INF("P%u battery: %u%%", slot->port + 1U, battery_level);
		bridge_state_port_set_battery(slot->port, battery_level);
		usb_xinput_set_port_battery(slot->port, battery_level);
	}
}

static void bas_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	struct ble_slot *slot = context;
	int err;

	patch_broken_uuids(dm);
	err = bt_bas_handles_assign(dm, &slot->bas);
	bt_gatt_dm_data_release(dm);

	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;

	if (err == 0 && slot->conn != NULL) {
		(void)bt_bas_read_battery_level(&slot->bas, bas_read_cb);
		(void)bt_bas_subscribe_battery_level(&slot->bas, bas_notify_cb);
	}
	k_work_submit(&g_dm_pump_work);
}

static void bas_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(conn);
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;
	k_work_submit(&g_dm_pump_work);
}

static void bas_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;
	k_work_submit(&g_dm_pump_work);
}

static const struct bt_gatt_dm_cb bas_dm_cb = {
	.completed = bas_dm_completed,
	.service_not_found = bas_dm_not_found,
	.error_found = bas_dm_error,
};

static void bas_delay_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ble_slot *slot = CONTAINER_OF(dwork, struct ble_slot, bas_delay_work);

	if (slot->conn == NULL || !slot->sec_ok) {
		return;
	}
	slot->dm_stage = DM_STAGE_BAS_QUEUED;
	k_work_submit(&g_dm_pump_work);
}

/* ---------- HOGP Client ---------- */

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
static void update_link_rssi(struct ble_slot *slot)
{
	uint16_t handle;
	int err = bt_hci_get_conn_handle(slot->conn, &handle);
	if (err) {
		LOG_WRN("Cannot read connection handle (%d)", err);
		return;
	}
	struct net_buf *buf = bt_hci_cmd_alloc(K_NO_WAIT);
	if (!buf) {
		LOG_WRN("No command buffer for RSSI");
		return;
	}
	struct bt_hci_cp_read_rssi *cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);
	struct net_buf *rsp;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp);
	if (err) {
		LOG_WRN("Read RSSI failed (%d)", err);
		return;
	}
	const struct bt_hci_rp_read_rssi *rp = (const void *)rsp->data;
	if (rp->rssi != BT_GAP_RSSI_INVALID) {
		bridge_state_port_set_rssi(slot->port, rp->rssi);
	}
	net_buf_unref(rsp);
}
#endif

static uint8_t hogp_notify_cb(struct bt_hogp *hogp,
			      struct bt_hogp_rep_info *rep,
			      uint8_t err,
			      const uint8_t *data)
{
	struct ble_slot *slot = CONTAINER_OF(hogp, struct ble_slot, hogp);

	if (err != 0 || data == NULL) {
		/* A queued CCC write can still fail after bt_hogp_rep_subscribe returns. */
		struct bt_conn_info info;
		if (slot->conn != NULL && bt_hogp_rep_id(rep) == 0x01U &&
		    bt_conn_get_info(slot->conn, &info) == 0 &&
		    info.state == BT_CONN_STATE_CONNECTED) {
			LOG_WRN("P%u gamepad subscription lost; reconnecting", slot->port + 1U);
			bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		return BT_GATT_ITER_STOP;
	}

	uint8_t rep_id = bt_hogp_rep_id(rep);
	uint8_t size = bt_hogp_rep_size(rep);

	if (rep_id == 0x01U) {
		uint8_t xinput[XINPUT_REPORT_SIZE];
		struct bridge_controller_state st;

		if (xbox_ble_hid_to_xinput(data, size, slot->pid,
					   slot->has_separate_guide, slot->guide_pressed,
					   xinput, &st)) {
			size_t copy_len = MIN((size_t)size, sizeof(slot->last_report_raw));
			memcpy(slot->last_report_raw, data, copy_len);
			slot->last_report_len = copy_len;

			if (atomic_cas(&slot->input_seen, 0, 1)) {
				slot->host_check.watching = false;
				clear_retry(bt_conn_get_dst(slot->conn));
				LOG_INF("P%u first live HID input (size=%u pid=0x%04x)",
					slot->port + 1U, size, slot->pid);
			}

			if (handle_port_swap_combo(slot, &st)) {
				uint8_t neutral[XINPUT_REPORT_SIZE];
				nano_hid_neutral_xinput(neutral);
				usb_xinput_send_report(slot->port, neutral);
				return BT_GATT_ITER_CONTINUE;
			}

			bridge_state_port_update_input(slot->port, &st);
			usb_xinput_send_report(slot->port, xinput);
		}
	} else if (rep_id == 0x02U && size >= 1U) {
		slot->has_separate_guide = true;
		slot->guide_pressed = (data[0] & 0x01U) != 0U;

		if (slot->last_report_len >= 15U) {
			uint8_t xinput[XINPUT_REPORT_SIZE];
			struct bridge_controller_state st;

			if (xbox_ble_hid_to_xinput(slot->last_report_raw, slot->last_report_len,
						   slot->pid, true, slot->guide_pressed,
						   xinput, &st)) {
				bridge_state_port_update_input(slot->port, &st);
				usb_xinput_send_report(slot->port, xinput);
			}
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t hogp_read_probe_cb(struct bt_hogp *hogp,
				  struct bt_hogp_rep_info *rep,
				  uint8_t err,
				  const uint8_t *data)
{
	struct ble_slot *slot = CONTAINER_OF(hogp, struct ble_slot, hogp);
	ARG_UNUSED(rep);
	ARG_UNUSED(data);

	if (err) {
		LOG_WRN("P%u HID read failed (ATT 0x%02x)", slot->port + 1U, err);
	}
	return BT_GATT_ITER_STOP;
}

static void start_host_check(struct ble_slot *slot)
{
	if (host_check_start(&slot->host_check, k_uptime_get_32(), slot->gamepad_rep != NULL,
			     atomic_get(&slot->input_seen))) {
		schedule_rescan(0);
	}
}

static void finish_hids_subscribe(struct ble_slot *slot)
{
	struct bt_hogp_rep_info *rep = NULL;

	if (slot->conn == NULL || !slot->sec_ok || !bt_hogp_ready_check(&slot->hogp)) {
		return;
	}

	slot->gamepad_rep = NULL;
	slot->rumble_rep = NULL;
	LOG_INF("P%u subscribing to all HID input reports", slot->port + 1U);

	while ((rep = bt_hogp_rep_next(&slot->hogp, rep)) != NULL) {
		uint8_t type = bt_hogp_rep_type(rep);
		uint8_t id = bt_hogp_rep_id(rep);

		if (type == BT_HIDS_REPORT_TYPE_OUTPUT && id == 0x03U) {
			slot->rumble_rep = rep;
		} else if (type == BT_HIDS_REPORT_TYPE_INPUT) {
			int err = bt_hogp_rep_subscribe(&slot->hogp, rep, hogp_notify_cb);
			if (err) {
				LOG_WRN("P%u subscribe 0x%02x failed (%d)",
					slot->port + 1U, id, err);
				if (id == 0x01U) {
					bt_conn_disconnect(slot->conn,
							   BT_HCI_ERR_REMOTE_USER_TERM_CONN);
					return;
				}
			} else if (id == 0x01U ||
				   (slot->gamepad_rep == NULL &&
				    IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD))) {
				slot->gamepad_rep = rep;
			}
		}
	}

	if (slot->gamepad_rep != NULL) {
		k_work_cancel_delayable(&slot->setup_timeout_work);
		(void)bt_hogp_exit_suspend(&slot->hogp);

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
		update_link_rssi(slot);
#endif
		bridge_state_port_set_ble(slot->port, BRIDGE_BLE_CONNECTED, "Streaming XInput");
		usb_xinput_set_port_connected(slot->port, true);
		evaluate_usb_mode();

		(void)bt_hogp_rep_read(&slot->hogp, slot->gamepad_rep, hogp_read_probe_cb);
		k_work_reschedule(&slot->bas_delay_work, K_MSEC(250));

		schedule_rescan(300);
		start_host_check(slot);
	} else {
		LOG_WRN("P%u no gamepad HID; disconnecting", slot->port + 1U);
		bridge_state_set_event("No gamepad HID");
		bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void hids_subscribe_work_fn(struct k_work *work)
{
	struct ble_slot *slot = CONTAINER_OF(work, struct ble_slot, hids_subscribe_work);
	finish_hids_subscribe(slot);
}

static void hogp_map_cb(struct bt_hogp *hogp, uint8_t err,
			const uint8_t *data, size_t size, size_t offset)
{
	struct ble_slot *slot = CONTAINER_OF(hogp, struct ble_slot, hogp);

	if (slot->conn == NULL) {
		return;
	}

	if (err) {
		LOG_WRN("P%u Report Map err=0x%02x; subscribing anyway", slot->port + 1U, err);
		k_work_submit(&slot->hids_subscribe_work);
		return;
	}

	if (data != NULL && size > 0U) {
		if (bt_hogp_map_read(hogp, hogp_map_cb, offset + size, K_NO_WAIT) == 0) {
			return;
		}
	} else {
		LOG_INF("P%u Report Map read complete (%zu bytes)", slot->port + 1U, offset);
	}

	k_work_submit(&slot->hids_subscribe_work);
}

static void hids_ready_work_fn(struct k_work *work)
{
	struct ble_slot *slot = CONTAINER_OF(work, struct ble_slot, hids_ready_work);

	if (slot->conn == NULL || !slot->sec_ok || !bt_hogp_ready_check(&slot->hogp)) {
		return;
	}

	int err = bt_hogp_map_read(&slot->hogp, hogp_map_cb, 0, K_MSEC(500));
	if (err) {
		finish_hids_subscribe(slot);
	}
}

static void hogp_ready_cb(struct bt_hogp *hogp)
{
	struct ble_slot *slot = CONTAINER_OF(hogp, struct ble_slot, hogp);
	k_work_submit(&slot->hids_ready_work);
}

static void hogp_prep_fail_cb(struct bt_hogp *hogp, int err)
{
	struct ble_slot *slot = CONTAINER_OF(hogp, struct ble_slot, hogp);
	LOG_ERR("P%u HOGP prep failed (%d); disconnecting", slot->port + 1U, err);
	if (slot->conn != NULL) {
		bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void hogp_pm_update_cb(struct bt_hogp *hogp)
{
	ARG_UNUSED(hogp);
}

static const struct bt_hogp_init_params hogp_init_params = {
	.ready_cb = hogp_ready_cb,
	.prep_error_cb = hogp_prep_fail_cb,
	.pm_update_cb = hogp_pm_update_cb,
};

/* ---------- Serialized GATT Discovery Manager (DIS -> HIDS -> BAS) ---------- */

static void hids_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	struct ble_slot *slot = context;
	int err;

	patch_broken_uuids(dm);
	err = bt_hogp_handles_assign(dm, &slot->hogp);
	bt_gatt_dm_data_release(dm);

	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;

	if (err && slot->conn != NULL) {
		LOG_ERR("P%u bt_hogp_handles_assign failed (%d)", slot->port + 1U, err);
		bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	k_work_submit(&g_dm_pump_work);
}

static void hids_dm_not_found(struct bt_conn *conn, void *context)
{
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	k_work_submit(&g_dm_pump_work);
}

static void hids_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(err);
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	k_work_submit(&g_dm_pump_work);
}

static const struct bt_gatt_dm_cb hids_dm_cb = {
	.completed = hids_dm_completed,
	.service_not_found = hids_dm_not_found,
	.error_found = hids_dm_error,
};

static uint8_t on_pnp_id_read(struct bt_conn *conn, uint8_t err,
			      struct bt_gatt_read_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(params);
	struct ble_slot *slot = slot_by_conn(conn);

	if (slot != NULL && err == 0 && data != NULL && length >= 7U) {
		const uint8_t *p = data;
		slot->vid = sys_get_le16(&p[1]);
		slot->pid = sys_get_le16(&p[3]);
		LOG_INF("P%u DIS PnP ID: %04x:%04x (%s)",
			slot->port + 1U, slot->vid, slot->pid, xbox_name_for_pid(slot->pid));
		bridge_state_port_set_peer(slot->port, xbox_name_for_pid(slot->pid),
					   NULL, slot->vid, slot->pid);
	}

	if (g_dis_dm != NULL) {
		bt_gatt_dm_data_release(g_dis_dm);
		g_dis_dm = NULL;
	}
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	if (slot != NULL && slot->conn != NULL) {
		slot->dm_stage = DM_STAGE_HIDS_QUEUED;
	}
	k_work_submit(&g_dm_pump_work);
	return BT_GATT_ITER_STOP;
}

static void dis_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	struct ble_slot *slot = context;
	struct bt_conn *conn = bt_gatt_dm_conn_get(dm);

	patch_broken_uuids(dm);
	const struct bt_gatt_dm_attr *chrc =
		bt_gatt_dm_char_by_uuid(dm, BT_UUID_DIS_PNP_ID);
	const struct bt_gatt_dm_attr *val =
		chrc ? bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_DIS_PNP_ID) : NULL;

	if (val != NULL && slot->conn == conn) {
		g_dis_dm = dm;
		g_pnp_read_params.func = on_pnp_id_read;
		g_pnp_read_params.handle_count = 1;
		g_pnp_read_params.single.handle = val->handle;
		g_pnp_read_params.single.offset = 0;
		if (bt_gatt_read(conn, &g_pnp_read_params) == 0) {
			return;
		}
		g_dis_dm = NULL;
	}

	bt_gatt_dm_data_release(dm);
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = (slot->conn != NULL) ? DM_STAGE_HIDS_QUEUED : DM_STAGE_NONE;
	k_work_submit(&g_dm_pump_work);
}

static void dis_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(conn);
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = (slot->conn != NULL) ? DM_STAGE_HIDS_QUEUED : DM_STAGE_NONE;
	k_work_submit(&g_dm_pump_work);
}

static void dis_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(err);
	struct ble_slot *slot = context;
	if (g_dm_owner == slot) {
		g_dm_owner = NULL;
	}
	slot->dm_stage = (slot->conn != NULL) ? DM_STAGE_HIDS_QUEUED : DM_STAGE_NONE;
	k_work_submit(&g_dm_pump_work);
}

static const struct bt_gatt_dm_cb dis_dm_cb = {
	.completed = dis_dm_completed,
	.service_not_found = dis_dm_not_found,
	.error_found = dis_dm_error,
};

static void dm_pump(void)
{
	if (g_dm_owner != NULL) {
		return;
	}

	/* Priority: HIDS > DIS > BAS so gamepad input always starts fastest */
	const enum dm_stage order[3] = {
		DM_STAGE_HIDS_QUEUED,
		DM_STAGE_DIS_QUEUED,
		DM_STAGE_BAS_QUEUED,
	};

	for (int k = 0; k < 3; k++) {
		for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
			struct ble_slot *s = &g_slots[i];
			if (s->conn == NULL || !s->sec_ok || s->dm_stage != order[k]) {
				continue;
			}

			int err = 0;
			g_dm_owner = s;

			if (order[k] == DM_STAGE_DIS_QUEUED) {
				s->dm_stage = DM_STAGE_DIS_ACTIVE;
				bridge_state_port_set_ble(s->port, BRIDGE_BLE_DISCOVERING,
							  "Identifying pad");
				err = bt_gatt_dm_start(s->conn, BT_UUID_DIS, &dis_dm_cb, s);
				if (err) {
					g_dm_owner = NULL;
					s->dm_stage = DM_STAGE_HIDS_QUEUED;
					k_work_submit(&g_dm_pump_work);
				}
				return;
			} else if (order[k] == DM_STAGE_HIDS_QUEUED) {
				s->dm_stage = DM_STAGE_HIDS_ACTIVE;
				bridge_state_port_set_ble(s->port, BRIDGE_BLE_DISCOVERING,
							  "Discovering HID");
				err = bt_gatt_dm_start(s->conn, BT_UUID_HIDS, &hids_dm_cb, s);
				if (err) {
					g_dm_owner = NULL;
					s->dm_stage = DM_STAGE_NONE;
					bt_conn_disconnect(s->conn,
							   BT_HCI_ERR_REMOTE_USER_TERM_CONN);
					k_work_submit(&g_dm_pump_work);
				}
				return;
			} else {
				s->dm_stage = DM_STAGE_BAS_ACTIVE;
				err = bt_gatt_dm_start(s->conn, BT_UUID_BAS, &bas_dm_cb, s);
				if (err) {
					g_dm_owner = NULL;
					s->dm_stage = DM_STAGE_NONE;
					k_work_submit(&g_dm_pump_work);
				}
				return;
			}
		}
	}
}

static void dm_pump_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	dm_pump();
}

static void dis_delay_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ble_slot *slot = CONTAINER_OF(dwork, struct ble_slot, dis_delay_work);

	if (slot->conn == NULL || !slot->sec_ok) {
		return;
	}
	slot->dm_stage = DM_STAGE_DIS_QUEUED;
	k_work_submit(&g_dm_pump_work);
}

/* ---------- BLE Scanning & Connection Initiation ---------- */

static void rescan_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	ble_central_start_scan();
}

static void schedule_rescan(uint32_t delay_ms)
{
	k_work_reschedule(&g_rescan_work, K_MSEC(delay_ms));
}

static void conn_create_timeout_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_connecting_conn == NULL) {
		return;
	}
	struct bt_conn_info info;
	if (bt_conn_get_info(g_connecting_conn, &info) == 0 &&
	    info.state == BT_CONN_STATE_CONNECTING) {
		LOG_WRN("BLE connection attempt timed out; cancelling");
		bridge_state_set_event("Conn timeout");
		(void)bt_conn_disconnect(g_connecting_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static int stop_scan(void)
{
	if (!g_scanning) {
		return 0;
	}
	int err = bt_scan_stop();
	if (err && err != -EALREADY) {
		LOG_ERR("bt_scan_stop failed (%d)", err);
		return err;
	}
	g_scanning = false;
	return 0;
}

#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
struct accept_list {
	uint8_t count;
	int err;
};

static void add_available_bond(const struct bt_bond_info *info, void *user_data)
{
	struct accept_list *list = user_data;

	/* The scanner handles inactive-host retries, including the Pair override. */
	if (list->err || slot_by_addr(&info->addr) || retry_for_peer(&info->addr, false)) {
		return;
	}
	list->err = bt_le_filter_accept_list_add(&info->addr);
	if (!list->err) {
		list->count++;
	}
}

static void arm_bonded_peers(void)
{
	if (atomic_get(&g_auto_active) || active_slot_count() >= BRIDGE_MAX_PORTS) {
		return;
	}

	struct accept_list list = { .err = bt_le_filter_accept_list_clear() };
	if (!list.err) {
		bt_foreach_bond(BT_ID_DEFAULT, add_available_bond, &list);
	}
	if (list.err) {
		LOG_ERR("Cannot build accept list (%d); using scan callbacks", list.err);
		return;
	}
	if (!list.count) {
		return;
	}

	/* Keep the initiator window distinct from the scanner (Nordic DRGN-30633). */
	atomic_set(&g_auto_active, 1);
	int err = bt_conn_le_create_auto(BT_CONN_LE_CREATE_CONN, &conn_param);
	if (err) {
		atomic_clear(&g_auto_active);
		LOG_ERR("Auto-connect failed (%d); using scan callbacks", err);
		return;
	}
	LOG_INF("Auto-connect armed for %u bonded peer(s)", list.count);
}

static int stop_auto_connect(void)
{
	if (!atomic_get(&g_auto_active)) {
		return 0;
	}
	int err = bt_conn_create_auto_stop();
	if (err) {
		LOG_WRN("Cannot stop auto-connect (%d)", err);
		return err;
	}
	atomic_clear(&g_auto_active);
	return 0;
}
#endif

static void connect_to_peer(const bt_addr_le_t *addr, const char *name, int8_t rssi)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	struct bt_conn *conn = NULL;
	int err;

#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	if (stop_auto_connect()) {
		return;
	}
#endif
	if (stop_scan()) {
		schedule_rescan(500);
		return;
	}

	bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
	LOG_INF("Connecting to %s (%s) RSSI=%d",
		(name && name[0]) ? name : "Xbox BLE", addr_str, rssi);

	/* SDC gives a non-continuous initiator priority over established links.
	 * Leave room for three 1.5 ms events in each 7.5 ms interval.
	 */
	static const struct bt_conn_le_create_param multilink_create =
		BT_CONN_LE_CREATE_PARAM_INIT(BT_CONN_LE_OPT_NONE, MULTILINK_INTERVAL,
					     MULTILINK_WINDOW);
	const struct bt_conn_le_create_param *create_param = BT_CONN_LE_CREATE_CONN;
	if (IS_ENABLED(CONFIG_BRIDGE_MULTILINK_TIMING_TEST) && active_slot_count() > 0U) {
		create_param = &multilink_create;
	}

	err = bt_conn_le_create(addr, create_param, &conn_param, &conn);
	if (err) {
		LOG_ERR("bt_conn_le_create failed (%d)", err);
		schedule_rescan(500);
		return;
	}

	struct ble_slot *slot = alloc_slot(conn);
	if (slot == NULL) {
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
		schedule_rescan(500);
		return;
	}

	g_connecting_conn = conn;
	bridge_state_port_set_peer(slot->port, (name && name[0]) ? name : "Xbox BLE",
				   addr_str, XBOX_VID, 0);
	bridge_state_port_set_rssi(slot->port, rssi);
	bridge_state_port_set_ble(slot->port, BRIDGE_BLE_CONNECTING, "Connecting...");
	k_work_reschedule(&g_conn_create_timeout_work, K_SECONDS(5));
}

static void scan_peer(struct bt_scan_device_info *device_info, bool connectable, bool hids)
{
	const struct bt_le_scan_recv_info *info = device_info->recv_info;
	const bt_addr_le_t *addr = info->addr;

	if (!connectable || g_connecting_conn != NULL) {
		return;
	}

	struct ble_slot *slot = slot_by_addr(addr);
	if (slot != NULL) {
		if ((info->adv_type == BT_GAP_ADV_TYPE_ADV_IND ||
		     info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) &&
		    !atomic_get(&slot->input_seen) &&
		    host_check_adv(&slot->host_check, k_uptime_get_32())) {
			LOG_WRN("P%u still advertising without input; keeping bond",
				slot->port + 1U);
			slot->host_check.watching = false;
			slot->inactive_host = true;
			int err = bt_conn_disconnect(slot->conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
			if (err) {
				LOG_ERR("P%u disconnect failed (%d)", slot->port + 1U, err);
			}
		}
		return;
	}

	if (active_slot_count() >= BRIDGE_MAX_PORTS) {
		return;
	}

	if (bt_le_bond_exists(BT_ID_DEFAULT, addr)) {
		struct reconnect_retry *retry = retry_for_peer(addr, false);
#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
		if (atomic_get(&g_auto_active) && retry == NULL) {
			return;
		}
#endif
		if (retry == NULL || reconnect_allowed(retry, k_uptime_get_32(), hids)) {
			LOG_INF("Bonded reconnect: adv=0x%02x HIDS=%d active=%u",
				info->adv_type, hids, active_slot_count());
			connect_to_peer(addr, "Xbox BLE", info->rssi);
		}
		return;
	}

	if (!hids || info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
		return;
	}

	struct adv_parsed parsed = {0};
	if (device_info->adv_data != NULL) {
		struct net_buf_simple copy = *device_info->adv_data;
		bt_data_parse(&copy, parse_adv_cb, &parsed);
	}

	bool looks_like_xbox =
		str_contains_ci(parsed.name, "xbox") ||
		str_contains_ci(parsed.name, "nano") ||
		parsed.has_ms_mfg ||
		(parsed.has_appearance && parsed.appearance == BLE_APPEARANCE_GAMEPAD);

	if (looks_like_xbox || IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD)) {
		connect_to_peer(addr, parsed.name, info->rssi);
	}
}

static void scan_filter_match(struct bt_scan_device_info *device_info,
			      struct bt_scan_filter_match *filter_match,
			      bool connectable)
{
	ARG_UNUSED(filter_match);
	scan_peer(device_info, connectable, true);
}

static void scan_filter_no_match(struct bt_scan_device_info *device_info,
				 bool connectable)
{
	scan_peer(device_info, connectable, false);
}

BT_SCAN_CB_INIT(scan_cb, scan_filter_match, scan_filter_no_match, NULL, NULL);

/* ---------- BLE Connection & Security Callbacks ---------- */

static void connected_cb(struct bt_conn *conn, uint8_t conn_err)
{
	struct ble_slot *slot = slot_by_conn(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr_str, sizeof(addr_str));

#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	/* Zephyr's automatic procedure ends on one connection and gives us
	 * a borrowed reference, unlike bt_conn_le_create().
	 */
	if (slot == NULL && atomic_cas(&g_auto_active, 1, 0)) {
		(void)stop_scan();
		const bt_addr_le_t *dst = bt_conn_get_dst(conn);
		if (!conn_err && bt_le_bond_exists(BT_ID_DEFAULT, dst) && !slot_by_addr(dst)) {
			slot = alloc_slot(conn);
			if (slot != NULL) {
				bt_conn_ref(conn);
				bridge_state_port_set_peer(slot->port, "Xbox BLE", addr_str,
							   XBOX_VID, 0);
				LOG_INF("P%u bonded auto-connect", slot->port + 1U);
			}
		}
	}
#endif

	if (g_connecting_conn == conn) {
		g_connecting_conn = NULL;
		k_work_cancel_delayable(&g_conn_create_timeout_work);
	}

	if (conn_err) {
		LOG_ERR("Connection failed to %s (0x%02x)", addr_str, conn_err);
		bridge_state_set_event("Connect failed");
		if (slot != NULL) {
			uint8_t port = slot->port;
			bt_conn_unref(slot->conn);
			slot->conn = NULL;
			bridge_state_port_clear(port);
		}
		schedule_rescan(500);
		return;
	}

	if (slot == NULL) {
		LOG_WRN("Unexpected connection; disconnecting");
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		schedule_rescan(500);
		return;
	}

	LOG_INF("P%u BLE connected: %s", slot->port + 1U, addr_str);
#if defined(CONFIG_LOG)
	struct bt_conn_info info;
	if (bt_conn_get_info(conn, &info) == 0) {
		LOG_INF("P%u interval=%u us latency=%u", slot->port + 1U,
			info.le.interval_us, info.le.latency);
	}
#endif
	bridge_state_port_set_ble(slot->port, BRIDGE_BLE_CONNECTING, "Securing BLE...");

	k_work_reschedule(&slot->setup_timeout_work, K_SECONDS(8));

	int err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		LOG_ERR("P%u bt_conn_set_security failed (%d)", slot->port + 1U, err);
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	struct ble_slot *slot = slot_by_conn(conn);
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	if (g_connecting_conn == conn) {
		g_connecting_conn = NULL;
		k_work_cancel_delayable(&g_conn_create_timeout_work);
	}

	if (slot == NULL) {
		return;
	}

	uint8_t port = slot->port;
	LOG_INF("P%u BLE disconnected from %s (reason 0x%02x, sec_ok=%d)",
		port + 1U, addr_str, reason, slot->sec_ok);

	k_work_cancel(&slot->hids_ready_work);
	k_work_cancel(&slot->hids_subscribe_work);
	k_work_cancel_delayable(&slot->dis_delay_work);
	k_work_cancel_delayable(&slot->bas_delay_work);
	k_work_cancel_delayable(&slot->rumble_work);
	k_work_cancel_delayable(&slot->setup_timeout_work);

	if (g_dm_owner == slot) {
		if (g_dis_dm != NULL) {
			bt_gatt_dm_data_release(g_dis_dm);
			g_dis_dm = NULL;
		}
		g_dm_owner = NULL;
	}
	slot->dm_stage = DM_STAGE_NONE;

	if (bt_le_bond_exists(BT_ID_DEFAULT, dst)) {
		if (!slot->sec_ok && (slot->key_missing || reason == BT_HCI_ERR_PIN_OR_KEY_MISSING)) {
			LOG_WRN("P%u peer lost key; removing its stale bond", port + 1U);
			int err = bt_unpair(BT_ID_DEFAULT, dst);
			if (err) {
				LOG_ERR("P%u bt_unpair failed (%d)", port + 1U, err);
			}
		} else if (slot->inactive_host) {
			struct reconnect_retry *retry = retry_for_peer(dst, true);
			if (retry != NULL) {
				reconnect_failed(retry, k_uptime_get_32());
				LOG_WRN("P%u %s", port + 1U, retry->failures == 1U ?
					"retrying with bond" : "waiting for Pair or advertising gap");
			}
		} else if (slot->gamepad_rep != NULL) {
			clear_retry(dst);
		}
	}

	/* Clear USB port state and announce controller departure */
	uint8_t neutral[XINPUT_REPORT_SIZE];
	nano_hid_neutral_xinput(neutral);
	usb_xinput_send_report(port, neutral);
	usb_xinput_set_port_connected(port, false);

	if (bt_hogp_assign_check(&slot->hogp)) {
		bt_hogp_release(&slot->hogp);
	}

	bt_conn_unref(slot->conn);
	slot->conn = NULL;
	slot->gamepad_rep = NULL;
	slot->rumble_rep = NULL;
	slot->sec_ok = false;
	slot->discovery_started = false;
	atomic_clear(&slot->input_seen);
	slot->last_report_len = 0U;

	bridge_state_port_clear(port);
	evaluate_usb_mode();
	k_work_submit(&g_dm_pump_work);
#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	/* The departing peer wasn't on the list when it was armed. */
	(void)stop_auto_connect();
	if (reason == BT_HCI_ERR_CONN_FAIL_TO_ESTAB) {
		/* No packet was acknowledged. The peer may still be advertising,
		 * but Zephyr owns the last reference until this callback returns.
		 */
		atomic_set(&g_rearm_on_recycle, 1);
		return;
	}
#endif
	schedule_rescan(400);
}

#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
static void recycled_cb(void)
{
	if (atomic_clear(&g_rearm_on_recycle)) {
		LOG_INF("Rearming after failed link establishment");
		schedule_rescan(0);
	}
}
#endif

static void security_changed_cb(struct bt_conn *conn, bt_security_t level,
				enum bt_security_err err)
{
	struct ble_slot *slot = slot_by_conn(conn);
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	if (slot == NULL) {
		return;
	}

	if (err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L2) {
		k_work_cancel_delayable(&slot->setup_timeout_work);
		LOG_ERR("P%u security failed for %s: level=%u err=%d",
			slot->port + 1U, addr_str, level, err);

		slot->key_missing = (err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING);
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	LOG_INF("P%u security established: %s level=%u", slot->port + 1U, addr_str, level);
	slot->sec_ok = true;
	get_bond_count();

	if (!slot->discovery_started) {
		slot->discovery_started = true;
		k_work_reschedule(&slot->setup_timeout_work, K_SECONDS(10));
		k_work_reschedule(&slot->dis_delay_work, K_MSEC(120));
	}
}

static bool le_param_req_cb(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	struct ble_slot *slot = slot_by_conn(conn);
	if (slot == NULL) {
		return true;
	}

	LOG_INF("P%u LE param req: int=%u..%u lat=%u to=%u",
		slot->port + 1U, param->interval_min, param->interval_max,
		param->latency, param->timeout);

	slot->host_check.high_latency = param->latency >= 50U;
	start_host_check(slot);
	return true;
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	.recycled = recycled_cb,
#endif
	.security_changed = security_changed_cb,
	.le_param_req = le_param_req_cb,
};

static void auth_cancel(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	bridge_state_set_event("Pair cancelled");
}

static void auth_pairing_confirm(struct bt_conn *conn)
{
	bt_conn_auth_pairing_confirm(conn);
}

static struct bt_conn_auth_cb auth_callbacks = {
	.cancel = auth_cancel,
	.pairing_confirm = auth_pairing_confirm,
};

static void pairing_complete_cb(struct bt_conn *conn, bool bonded)
{
	struct ble_slot *slot = slot_by_conn(conn);
	LOG_INF("P%u pairing complete (bonded=%d)",
		slot ? (slot->port + 1U) : 0U, bonded);
	get_bond_count();
	bridge_state_set_event(bonded ? "Bonded!" : "Paired");
}

static void pairing_failed_cb(struct bt_conn *conn, enum bt_security_err reason)
{
	ARG_UNUSED(conn);
	LOG_ERR("Pairing failed (%d)", reason);
	bridge_state_set_event("Pair failed");
}

static void bond_deleted_cb(uint8_t id, const bt_addr_le_t *peer)
{
	ARG_UNUSED(id);
	clear_retry(peer);
	get_bond_count();
}

static struct bt_conn_auth_info_cb auth_info_callbacks = {
	.pairing_complete = pairing_complete_cb,
	.pairing_failed = pairing_failed_cb,
	.bond_deleted = bond_deleted_cb,
};

/* ---------- Public API ---------- */

void ble_central_start_scan(void)
{
	if (g_connecting_conn != NULL) {
		return;
	}

	/* At capacity only scan long enough to check a possible inactive host. */
	if (active_slot_count() >= BRIDGE_MAX_PORTS) {
		uint32_t now = k_uptime_get_32();
		uint32_t remaining = 0;
		for (size_t i = 0; i < ARRAY_SIZE(g_slots); i++) {
			const struct host_check *check = &g_slots[i].host_check;
			if (host_check_active(check, now)) {
				remaining = MAX(remaining, HOST_CHECK_MS - (now - check->started_ms));
			}
		}
		if (!remaining) {
			(void)stop_scan();
			return;
		}
		schedule_rescan(remaining);
	}
#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	arm_bonded_peers();
#endif
	if (g_scanning) {
		return;
	}

	int err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);
	if (err == 0) {
		g_scanning = true;
		LOG_INF("BLE scanning started (active=%u/4)", active_slot_count());
		if (active_slot_count() == 0U) {
			bool wait_bonded = get_bond_count() > 0;
			bridge_state_set_scanning(wait_bonded ? "Wait bonded/pair"
							      : "Hold Pair on pad");
		}
	} else if (err == -EALREADY) {
		g_scanning = true;
	} else {
		LOG_ERR("bt_scan_start failed (%d)", err);
		schedule_rescan(500);
	}
}

void ble_central_disconnect_all(void)
{
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		if (g_slots[i].conn != NULL) {
			bt_conn_disconnect(g_slots[i].conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
	}
}

int ble_central_probe_port(uint8_t port)
{
	struct ble_slot *slot = slot_by_port(port);
	if (slot == NULL || slot->conn == NULL || slot->gamepad_rep == NULL ||
	    !bt_hogp_ready_check(&slot->hogp)) {
		return -ENOTCONN;
	}
	return bt_hogp_rep_read(&slot->hogp, slot->gamepad_rep, hogp_read_probe_cb);
}

void ble_central_set_port_rumble(uint8_t port, uint8_t big_motor, uint8_t small_motor)
{
	struct ble_slot *slot = slot_by_port(port);
	if (slot == NULL && usb_xinput_get_mode() == BRIDGE_USB_MODE_1P_WIRED) {
		/* In 1P mode, route rumble to whichever single slot is connected */
		for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
			if (g_slots[i].conn != NULL) {
				slot = &g_slots[i];
				break;
			}
		}
	}
	if (slot == NULL || slot->conn == NULL || slot->rumble_rep == NULL ||
	    slot->pid == XBOX_NANO_PID_BLE) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&slot->rumble_lock);
	slot->rumble_big = big_motor;
	slot->rumble_small = small_motor;
	slot->rumble_dirty = true;
	k_spin_unlock(&slot->rumble_lock, key);

	if (!k_work_delayable_is_pending(&slot->rumble_work)) {
		k_work_schedule(&slot->rumble_work, K_MSEC(50));
	}
}

void ble_central_clear_bonds(void)
{
	LOG_INF("Clearing all BLE bonds");
#if defined(CONFIG_BRIDGE_BONDED_AUTO_CONNECT)
	if (stop_auto_connect()) {
		bridge_state_set_event("Clear failed");
		return;
	}
#endif
	bridge_state_set_toast("BONDS CLEARED", 2000);
	bridge_state_set_event("Clearing bonds");
	(void)stop_scan();
	ble_central_disconnect_all();
	bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
	get_bond_count();
	schedule_rescan(500);
}

int ble_central_init(void)
{
	int err;

	k_work_init(&g_dm_pump_work, dm_pump_work_fn);
	k_work_init_delayable(&g_rescan_work, rescan_work_fn);
	k_work_init_delayable(&g_conn_create_timeout_work, conn_create_timeout_work_fn);

	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		struct ble_slot *s = &g_slots[i];
		memset(s, 0, sizeof(*s));
		s->idx = i;
		s->port = i;
		bt_hogp_init(&s->hogp, &hogp_init_params);
		bt_bas_client_init(&s->bas);
		k_work_init(&s->hids_ready_work, hids_ready_work_fn);
		k_work_init(&s->hids_subscribe_work, hids_subscribe_work_fn);
		k_work_init_delayable(&s->dis_delay_work, dis_delay_work_fn);
		k_work_init_delayable(&s->bas_delay_work, bas_delay_work_fn);
		k_work_init_delayable(&s->rumble_work, rumble_work_fn);
		k_work_init_delayable(&s->setup_timeout_work, setup_timeout_work_fn);
	}

	err = bt_conn_auth_cb_register(&auth_callbacks);
	if (err) {
		return err;
	}
	err = bt_conn_auth_info_cb_register(&auth_info_callbacks);
	if (err) {
		return err;
	}

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable failed (%d)", err);
		return err;
	}

	if (IS_ENABLED(CONFIG_SETTINGS)) {
		err = settings_load();
		if (err) {
			LOG_ERR("Failed to load BLE settings (%d)", err);
			return err;
		}
	}

	get_bond_count();

	struct bt_scan_init_param scan_init = {
		.connect_if_match = false,
		.scan_param = &scan_param,
		.conn_param = BT_LE_CONN_PARAM_DEFAULT,
	};

	bt_scan_init(&scan_init);
	bt_scan_cb_register(&scan_cb);

	err = bt_scan_filter_add(BT_SCAN_FILTER_TYPE_UUID, BT_UUID_HIDS);
	if (err) {
		return err;
	}

	err = bt_scan_filter_enable(BT_SCAN_UUID_FILTER, false);
	if (err) {
		return err;
	}

	ble_central_start_scan();
	return 0;
}
