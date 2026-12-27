#include "ble_central.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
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
#include "usb_xinput.h"

LOG_MODULE_REGISTER(ble_central, LOG_LEVEL_INF);

#define BLE_APPEARANCE_GAMEPAD 0x03C4U
#define NOTIFY_GRACE_MS 500U
#define ZOMBIE_ADV_SUSTAIN_MS 600
#define RETRY_QUIET_MS 4000
#define INPUT_CHECK_WINDOWS 2U

static struct bt_conn *g_conn;
static struct bt_hogp g_hogp;
static struct bt_hogp_rep_info *g_gamepad_rep;
static struct bt_hogp_rep_info *g_rumble_rep;
static struct bt_bas_client g_bas;
static bool g_bas_ready;
static bool g_discovering_bas;
static bool g_sec_ok;
static bool g_discovery_started;
static bool g_zombie_scan_active;
static uint8_t g_input_checks;
static int64_t g_zombie_first_adv_ms;
static atomic_t g_input_seen;
static bt_addr_le_t g_retry_peer;
static int64_t g_retry_after_ms;
static bt_addr_le_t g_sec_fail_peer;
static uint8_t g_sec_fail_streak;

static uint16_t g_peer_vid;
static uint16_t g_peer_pid;
static bool g_has_separate_guide;
static bool g_guide_pressed;
static uint8_t g_last_report_raw[64];
static size_t g_last_report_len;

static struct k_spinlock g_rumble_lock;
static uint8_t g_rumble_big;
static uint8_t g_rumble_small;
static bool g_rumble_dirty;

static struct bt_gatt_dm *g_dis_dm;
static struct bt_gatt_read_params g_pnp_read_params;

static struct k_work g_hids_ready_work;
static struct k_work g_hids_subscribe_work;
static struct k_work g_hids_discover_work;
static struct k_work_delayable g_dis_discover_work;
static struct k_work_delayable g_rumble_work;
static struct k_work_delayable g_zombie_recover_work;
static struct k_work_delayable g_bas_discover_work;
static struct k_work_delayable g_rescan_work;
static struct k_work_delayable g_conn_create_timeout_work;
static struct k_work_delayable g_setup_timeout_work;
static struct k_work_delayable g_bonded_conn_work;
static struct k_work_delayable g_zombie_scan_start_work;
static struct k_work_delayable g_zombie_scan_stop_work;

static bt_addr_le_t g_pending_bonded_addr;
static int8_t g_pending_bonded_rssi;
static bool g_pending_bonded_valid;

/* Case-insensitive substring check */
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

struct bond_check_ctx {
	const bt_addr_le_t *target;
	bool found;
	int count;
};

static void count_bonds_cb(const struct bt_bond_info *info, void *user_data)
{
	struct bond_check_ctx *ctx = user_data;
	ctx->count++;
	if (ctx->target != NULL && bt_addr_le_cmp(&info->addr, ctx->target) == 0) {
		ctx->found = true;
	}
}

static int get_bond_count(void)
{
	struct bond_check_ctx ctx = { .target = NULL, .found = false, .count = 0 };
	bt_foreach_bond(BT_ID_DEFAULT, count_bonds_cb, &ctx);
	bridge_state_set_paired_exists(ctx.count > 0);
	return ctx.count;
}

static bool is_addr_bonded(const bt_addr_le_t *addr)
{
	struct bond_check_ctx ctx = { .target = addr, .found = false, .count = 0 };
	bt_foreach_bond(BT_ID_DEFAULT, count_bonds_cb, &ctx);
	return ctx.found;
}

struct adv_parsed {
	char name[32];
	uint16_t appearance;
	uint8_t flags;
	bool has_flags;
	bool has_appearance;
	bool has_ms_mfg;
};

static bool parse_adv_cb(struct bt_data *data, void *user_data)
{
	struct adv_parsed *out = user_data;

	switch (data->type) {
	case BT_DATA_FLAGS:
		if (data->data_len >= 1) {
			out->flags = data->data[0];
			out->has_flags = true;
		}
		break;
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
		if (data->data_len >= 2 && sys_get_le16(data->data) == XBOX_NANO_VID) {
			out->has_ms_mfg = true;
		}
		break;
	default:
		break;
	}
	return true;
}

static void send_neutral_usb_report(void)
{
	uint8_t neutral[XINPUT_REPORT_SIZE];
	nano_hid_neutral_xinput(neutral);
	bridge_state_clear_input();
	usb_xinput_send_report(neutral);
}

static void rescan_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	ble_central_start_scan();
}

static void schedule_rescan(uint32_t delay_ms)
{
	k_work_reschedule(&g_rescan_work, K_MSEC(delay_ms));
}

static void unpair_and_disconnect_current(const char *reason_event)
{
	if (g_conn == NULL) {
		return;
	}

	const bt_addr_le_t *dst = bt_conn_get_dst(g_conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	LOG_WRN("Clearing bond & reconnecting for %s (%s)", addr_str,
		reason_event ? reason_event : "recovery");
	if (reason_event != NULL) {
		bridge_state_set_event(reason_event);
	}

	bt_unpair(BT_ID_DEFAULT, dst);
	get_bond_count();
	bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void conn_create_timeout_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn == NULL) {
		return;
	}
	struct bt_conn_info info;
	if (bt_conn_get_info(g_conn, &info) == 0 &&
	    info.state == BT_CONN_STATE_CONNECTING) {
		LOG_WRN("BLE connection attempt timed out; cancelling to resume scan");
		bridge_state_set_event("Conn timeout");
		(void)bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void setup_timeout_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn == NULL) {
		return;
	}
	LOG_WRN("BLE setup timed out (sec_ok=%d); retrying with bond intact", g_sec_ok);
	bridge_state_set_event("Setup retry");
	bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void stop_input_checks(void)
{
	k_work_cancel_delayable(&g_zombie_recover_work);
	k_work_cancel_delayable(&g_zombie_scan_start_work);
	k_work_cancel_delayable(&g_zombie_scan_stop_work);
	g_zombie_first_adv_ms = 0;
	if (g_zombie_scan_active) {
		g_zombie_scan_active = false;
		(void)bt_le_scan_stop();
	}
}

static void clear_retry(void)
{
	bt_addr_le_copy(&g_retry_peer, BT_ADDR_LE_ANY);
	g_retry_after_ms = 0;
}

static void zombie_recover_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	struct bt_conn_info info;
	if (g_conn == NULL || !g_sec_ok || atomic_get(&g_input_seen) ||
	    bt_conn_get_info(g_conn, &info) || info.state != BT_CONN_STATE_CONNECTED) {
		return;
	}

	/* Confirmed inactive-host zombie (latency >= 50 + sustained ADV_IND + rx == 0):
	 * drop the stale bond and disconnect so one Pair press re-pairs cleanly.
	 */
	const bt_addr_le_t *dst = bt_conn_get_dst(g_conn);
	bt_addr_le_copy(&g_retry_peer, dst);
	g_retry_after_ms = k_uptime_get() + RETRY_QUIET_MS;
	unpair_and_disconnect_current("Hold Pair on pad");
}

static void zombie_scan_cb(const bt_addr_le_t *addr, int8_t rssi,
			   uint8_t type, struct net_buf_simple *ad)
{
	ARG_UNUSED(rssi);
	ARG_UNUSED(ad);

	if (!g_zombie_scan_active || g_conn == NULL || atomic_get(&g_input_seen)) {
		return;
	}

	if ((type == BT_GAP_ADV_TYPE_ADV_IND || type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) &&
	    bt_addr_le_eq(addr, bt_conn_get_dst(g_conn))) {
		int64_t now = k_uptime_get();
		if (g_zombie_first_adv_ms == 0) {
			/* Require sustained advertising (ignore a single trailing advert) */
			g_zombie_first_adv_ms = now;
			return;
		}
		if ((now - g_zombie_first_adv_ms) >= ZOMBIE_ADV_SUSTAIN_MS) {
			if (k_work_schedule(&g_zombie_recover_work, K_MSEC(NOTIFY_GRACE_MS)) > 0) {
				LOG_WRN("Connected peer still sending sustained connectable advertisements");
			}
		}
	}
}

static void zombie_scan_stop_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_zombie_scan_active) {
		g_zombie_scan_active = false;
		(void)bt_le_scan_stop();
		LOG_INF("Passive zombie check finished (no sustained adverts)");
	}
}

static void start_passive_zombie_check(uint32_t duration_ms)
{
	if (g_conn == NULL || !g_sec_ok || !g_gamepad_rep ||
	    atomic_get(&g_input_seen) || g_zombie_scan_active) {
		return;
	}

	static const struct bt_le_scan_param passive_param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
	};

	g_input_checks++;
	g_zombie_first_adv_ms = 0;
	int err = bt_le_scan_start(&passive_param, zombie_scan_cb);
	if (err == 0) {
		g_zombie_scan_active = true;
		LOG_INF("Running %ums passive zombie check while connected", duration_ms);
		k_work_reschedule(&g_zombie_scan_stop_work, K_MSEC(duration_ms));
	} else {
		LOG_WRN("Could not start passive zombie check (%d)", err);
		k_work_reschedule(&g_zombie_scan_stop_work, K_NO_WAIT);
	}
}

static void zombie_scan_start_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	start_passive_zombie_check(4000U);
}

/* ---------- Battery Service Client ---------- */

static void bas_notify_cb(struct bt_bas_client *bas, uint8_t battery_level)
{
	ARG_UNUSED(bas);
	if (battery_level <= BT_BAS_VAL_MAX) {
		LOG_INF("Controller battery: %u%%", battery_level);
		bridge_state_set_battery(battery_level);
	}
}

static void bas_read_cb(struct bt_bas_client *bas, uint8_t battery_level, int err)
{
	ARG_UNUSED(bas);
	if (err == 0 && battery_level <= BT_BAS_VAL_MAX) {
		LOG_INF("Controller battery (initial): %u%%", battery_level);
		bridge_state_set_battery(battery_level);
	}
}

static void patch_broken_uuids(struct bt_gatt_dm *dm);

static void bas_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	ARG_UNUSED(context);
	int err;

	g_discovering_bas = false;
	patch_broken_uuids(dm);
	err = bt_bas_handles_assign(dm, &g_bas);
	bt_gatt_dm_data_release(dm);

	if (err) {
		LOG_WRN("BAS handles assign failed (%d)", err);
		return;
	}

	g_bas_ready = true;
	(void)bt_bas_read_battery_level(&g_bas, bas_read_cb);
	err = bt_bas_subscribe_battery_level(&g_bas, bas_notify_cb);
	if (err && err != -ENOTSUP) {
		LOG_WRN("BAS subscribe failed (%d)", err);
	}
}

static void bas_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(context);
	g_discovering_bas = false;
	LOG_INF("Battery Service not exposed by peer");
}

static void bas_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(context);
	g_discovering_bas = false;
	LOG_WRN("Battery Service discovery failed (%d)", err);
}

static const struct bt_gatt_dm_cb bas_dm_cb = {
	.completed = bas_dm_completed,
	.service_not_found = bas_dm_not_found,
	.error_found = bas_dm_error,
};

static void bas_discover_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn == NULL || g_discovering_bas) {
		return;
	}
	g_discovering_bas = true;
	int err = bt_gatt_dm_start(g_conn, BT_UUID_BAS, &bas_dm_cb, NULL);
	if (err) {
		g_discovering_bas = false;
		LOG_WRN("Could not start BAS discovery (%d)", err);
	}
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

/*
 * Workaround for Xbox Wireless / Adaptive BLE controllers that send malformed
 * 128-bit UUIDs like 00002a4a-0000-0000-0000-000000000000 in GATT Find Info
 * responses instead of standard 16-bit UUIDs.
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

static void rumble_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	k_spinlock_key_t key;
	uint8_t big, small;
	bool dirty;

	if (g_conn == NULL || g_rumble_rep == NULL ||
	    !bt_hogp_ready_check(&g_hogp) || g_peer_pid == XBOX_NANO_PID_BLE) {
		return;
	}

	key = k_spin_lock(&g_rumble_lock);
	dirty = g_rumble_dirty;
	big = g_rumble_big;
	small = g_rumble_small;
	g_rumble_dirty = false;
	k_spin_unlock(&g_rumble_lock, key);

	if (!dirty) {
		return;
	}

	/* Standard Xbox BLE Output Report 0x03 (8 bytes without report ID) */
	uint8_t payload[8] = {
		0x0F, /* enable mask */
		0x00, /* left trigger motor (0..100) */
		0x00, /* right trigger motor (0..100) */
		(uint8_t)(((uint16_t)big * 100U) / 255U),
		(uint8_t)(((uint16_t)small * 100U) / 255U),
		0xFF, /* duration */
		0x00, /* delay */
		0xEB, /* loop count */
	};

	int err = bt_hogp_rep_write_wo_rsp(&g_hogp, g_rumble_rep,
					   payload, sizeof(payload), NULL);
	if (err) {
		LOG_DBG("BLE rumble write failed (%d)", err);
	}
}

/* ---------- HOGP (HID over GATT) Client ---------- */

static uint8_t hogp_notify_cb(struct bt_hogp *hogp,
			      struct bt_hogp_rep_info *rep,
			      uint8_t err,
			      const uint8_t *data)
{
	if (err != 0 || data == NULL) {
		/* Zephyr also removes the subscription on a failed CCC write. */
		struct bt_conn_info info;
		if (g_conn != NULL && bt_hogp_conn(hogp) == g_conn &&
		    bt_hogp_rep_id(rep) == 0x01U &&
		    !bt_conn_get_info(g_conn, &info) && info.state == BT_CONN_STATE_CONNECTED) {
			LOG_WRN("Gamepad notification subscription lost (err=%u)", err);
			atomic_clear(&g_input_seen);
			k_work_reschedule(&g_zombie_recover_work, K_NO_WAIT);
		}
		return BT_GATT_ITER_STOP;
	}

	uint8_t rep_id = bt_hogp_rep_id(rep);
	uint8_t size = bt_hogp_rep_size(rep);

	if (rep_id == 0x01U) {
		uint8_t xinput[XINPUT_REPORT_SIZE];
		struct bridge_controller_state st;

		if (xbox_ble_hid_to_xinput(data, size, g_peer_pid,
					   g_has_separate_guide, g_guide_pressed,
					   xinput, &st)) {
			size_t copy_len = MIN((size_t)size, sizeof(g_last_report_raw));
			memcpy(g_last_report_raw, data, copy_len);
			g_last_report_len = copy_len;

			if (atomic_cas(&g_input_seen, 0, 1)) {
				k_work_cancel_delayable(&g_setup_timeout_work);
				stop_input_checks();
				clear_retry();
				bridge_state_set_ble(BRIDGE_BLE_CONNECTED, "Streaming XInput");
				LOG_INF("First valid gamepad notification (size=%u pid=0x%04x)",
					size, g_peer_pid);
			}
			bridge_state_update_input(&st);
			usb_xinput_send_report(xinput);
		} else {
			LOG_WRN("Unexpected report 0x01 size: %u", size);
		}
	} else if (rep_id == 0x02U && size >= 1U) {
		/* Older Xbox One S 3.x/4.x firmware reports Guide separately on 0x02 */
		g_has_separate_guide = true;
		g_guide_pressed = (data[0] & 0x01U) != 0U;

		if (g_last_report_len >= 15U) {
			uint8_t xinput[XINPUT_REPORT_SIZE];
			struct bridge_controller_state st;

			if (xbox_ble_hid_to_xinput(g_last_report_raw, g_last_report_len,
						   g_peer_pid, true, g_guide_pressed,
						   xinput, &st)) {
				bridge_state_update_input(&st);
				usb_xinput_send_report(xinput);
			}
		}
	} else {
		LOG_DBG("Ignored HID report id=0x%02x size=%u", rep_id, size);
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t hogp_read_probe_cb(struct bt_hogp *hogp,
				  struct bt_hogp_rep_info *rep,
				  uint8_t err,
				  const uint8_t *data)
{
	if (g_conn == NULL || bt_hogp_conn(hogp) != g_conn || rep != g_gamepad_rep) {
		return BT_GATT_ITER_STOP;
	}

	k_work_cancel_delayable(&g_setup_timeout_work);
	if (!err && data) {
		LOG_HEXDUMP_INF(data, bt_hogp_rep_size(rep), "HID probe read");
	} else {
		LOG_WRN("HID probe unavailable (ATT 0x%02x)", err);
	}

	if (err == BT_ATT_ERR_AUTHENTICATION ||
	    err == BT_ATT_ERR_INSUFFICIENT_ENCRYPTION ||
	    err == BT_ATT_ERR_ENCRYPTION_KEY_SIZE) {
		LOG_WRN("HID read rejected with ATT auth err 0x%02x; re-pairing", err);
		unpair_and_disconnect_current("Auth err, re-pair");
	}
	return BT_GATT_ITER_STOP;
}

static void finish_hids_subscribe(void)
{
	struct bt_hogp_rep_info *rep = NULL;

	if (g_conn == NULL || !g_sec_ok || !bt_hogp_ready_check(&g_hogp)) {
		return;
	}

	g_gamepad_rep = NULL;
	g_rumble_rep = NULL;
	LOG_INF("Subscribing to all HID input reports");

	while ((rep = bt_hogp_rep_next(&g_hogp, rep)) != NULL) {
		uint8_t type = bt_hogp_rep_type(rep);
		uint8_t id = bt_hogp_rep_id(rep);
		uint8_t sz = bt_hogp_rep_size(rep);

		LOG_INF("  HID report id=0x%02x type=%u size=%u", id, type, sz);

		if (type == BT_HIDS_REPORT_TYPE_OUTPUT && id == 0x03U) {
			g_rumble_rep = rep;
			LOG_INF("Found rumble output report 0x03");
		} else if (type == BT_HIDS_REPORT_TYPE_INPUT) {
			int err = bt_hogp_rep_subscribe(&g_hogp, rep, hogp_notify_cb);
			if (err) {
				LOG_WRN("Subscribe to report 0x%02x failed (%d)", id, err);
				if (id == 0x01U) {
					k_work_reschedule(&g_zombie_recover_work, K_NO_WAIT);
					return;
				}
			} else {
				LOG_INF("Requested notifications for report 0x%02x", id);
				if (id == 0x01U ||
				    (g_gamepad_rep == NULL &&
				     IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD))) {
					g_gamepad_rep = rep;
				}
			}
		}
	}

	if (g_gamepad_rep != NULL) {
		/* Setup (security + DIS + HIDS + Report Map + subscribe) is complete! */
		k_work_cancel_delayable(&g_setup_timeout_work);

		int err = bt_hogp_exit_suspend(&g_hogp);
		if (err) {
			LOG_WRN("HID exit suspend failed (%d)", err);
		}
		bridge_state_set_ble(BRIDGE_BLE_CONNECTED, "Streaming XInput");

		err = bt_hogp_rep_read(&g_hogp, g_gamepad_rep, hogp_read_probe_cb);
		if (err) {
			LOG_WRN("Initial HID probe failed (%d)", err);
		}
		k_work_reschedule(&g_bas_discover_work, K_MSEC(250));
	} else {
		unpair_and_disconnect_current("No gamepad HID");
	}
}

static void hids_subscribe_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	finish_hids_subscribe();
}

static void hogp_map_cb(struct bt_hogp *hogp, uint8_t err,
			const uint8_t *data, size_t size, size_t offset)
{
	if (g_conn == NULL || bt_hogp_conn(hogp) != g_conn) {
		return;
	}

	if (err) {
		LOG_WRN("HID Report Map read err=0x%02x at offset=%zu; subscribing anyway",
			err, offset);
		k_work_submit(&g_hids_subscribe_work);
		return;
	}

	if (data != NULL && size > 0U) {
		int next_err = bt_hogp_map_read(hogp, hogp_map_cb, offset + size, K_NO_WAIT);
		if (next_err == 0) {
			return;
		}
		LOG_WRN("HID Report Map next chunk failed (%d)", next_err);
	} else {
		LOG_INF("HID Report Map read complete (%zu bytes)", offset);
	}

	k_work_submit(&g_hids_subscribe_work);
}

static void hids_on_ready_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	if (g_conn == NULL || !g_sec_ok || !bt_hogp_ready_check(&g_hogp)) {
		return;
	}

	/* Reading the HID Report Map (0x2A4B) before subscribing to input CCCDs
	 * is required by Xbox Series X|S / One S BLE controllers to exit
	 * advertising mode and start streaming Report 0x01 notifications.
	 */
	LOG_INF("HOGP ready; reading HID Report Map before subscribing");
	int err = bt_hogp_map_read(&g_hogp, hogp_map_cb, 0, K_MSEC(500));
	if (err) {
		LOG_WRN("bt_hogp_map_read start failed (%d); subscribing directly", err);
		finish_hids_subscribe();
	}
}

static void hogp_ready_cb(struct bt_hogp *hogp)
{
	ARG_UNUSED(hogp);
	k_work_submit(&g_hids_ready_work);
}

static void hogp_prep_fail_cb(struct bt_hogp *hogp, int err)
{
	ARG_UNUSED(hogp);
	LOG_ERR("HOGP preparation failed (err %d); disconnecting", err);
	bridge_state_set_event("HOGP prep err");
	if (g_conn != NULL) {
		bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void hogp_pm_update_cb(struct bt_hogp *hogp)
{
	LOG_INF("HID protocol mode: %s",
		bt_hogp_pm_get(hogp) == BT_HIDS_PM_BOOT ? "BOOT" : "REPORT");
}

static const struct bt_hogp_init_params hogp_init_params = {
	.ready_cb = hogp_ready_cb,
	.prep_error_cb = hogp_prep_fail_cb,
	.pm_update_cb = hogp_pm_update_cb,
};

static void hids_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	ARG_UNUSED(context);
	int err;

	LOG_INF("HIDS GATT discovery completed");
	patch_broken_uuids(dm);
	err = bt_hogp_handles_assign(dm, &g_hogp);
	bt_gatt_dm_data_release(dm);

	if (err) {
		LOG_ERR("bt_hogp_handles_assign failed (%d); disconnecting", err);
		bridge_state_set_event("HIDS assign err");
		if (g_conn != NULL) {
			bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
	}
}

static void hids_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(context);
	LOG_WRN("HIDS service not found on peer; disconnecting");
	bridge_state_set_event("No HIDS svc");
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void hids_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(context);
	LOG_ERR("HIDS discovery error (%d); disconnecting", err);
	bridge_state_set_event("GATT disc err");
	bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static const struct bt_gatt_dm_cb hids_dm_cb = {
	.completed = hids_dm_completed,
	.service_not_found = hids_dm_not_found,
	.error_found = hids_dm_error,
};

static void start_hids_discovery(struct bt_conn *conn)
{
	bridge_state_set_ble(BRIDGE_BLE_DISCOVERING, "Discovering HID");
	int err = bt_gatt_dm_start(conn, BT_UUID_HIDS, &hids_dm_cb, NULL);
	if (err) {
		LOG_ERR("Failed to start HIDS discovery (%d); disconnecting", err);
		bridge_state_set_event("Disc start err");
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void hids_discover_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn != NULL && g_sec_ok) {
		start_hids_discovery(g_conn);
	}
}

/* ---------- Device Information Service (PnP ID) Discovery ---------- */

static uint8_t on_pnp_id_read(struct bt_conn *conn, uint8_t err,
			      struct bt_gatt_read_params *params,
			      const void *data, uint16_t length)
{
	ARG_UNUSED(params);

	if (err == 0 && data != NULL && length >= 7U) {
		const uint8_t *p = data;
		g_peer_vid = sys_get_le16(&p[1]);
		g_peer_pid = sys_get_le16(&p[3]);
		LOG_INF("DIS PnP ID: VID=0x%04x PID=0x%04x (%s)",
			g_peer_vid, g_peer_pid, xbox_name_for_pid(g_peer_pid));
		bridge_state_set_peer(xbox_name_for_pid(g_peer_pid), NULL,
				      g_peer_vid, g_peer_pid);
	} else {
		LOG_WRN("DIS PnP ID read err=%u len=%u; continuing", err, length);
	}

	if (g_dis_dm != NULL) {
		bt_gatt_dm_data_release(g_dis_dm);
		g_dis_dm = NULL;
	}

	if (g_conn == conn) {
		k_work_submit(&g_hids_discover_work);
	}
	return BT_GATT_ITER_STOP;
}

static void dis_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	ARG_UNUSED(context);
	struct bt_conn *conn = bt_gatt_dm_conn_get(dm);

	patch_broken_uuids(dm);
	const struct bt_gatt_dm_attr *chrc =
		bt_gatt_dm_char_by_uuid(dm, BT_UUID_DIS_PNP_ID);
	const struct bt_gatt_dm_attr *val =
		chrc ? bt_gatt_dm_desc_by_uuid(dm, chrc, BT_UUID_DIS_PNP_ID) : NULL;

	if (val != NULL) {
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
	if (g_conn == conn) {
		k_work_submit(&g_hids_discover_work);
	}
}

static void dis_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(context);
	LOG_INF("DIS service not found; proceeding to HIDS discovery");
	if (g_conn == conn) {
		k_work_submit(&g_hids_discover_work);
	}
}

static void dis_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(context);
	LOG_WRN("DIS discovery error (%d); proceeding to HIDS discovery", err);
	if (g_conn == conn) {
		k_work_submit(&g_hids_discover_work);
	}
}

static const struct bt_gatt_dm_cb dis_dm_cb = {
	.completed = dis_dm_completed,
	.service_not_found = dis_dm_not_found,
	.error_found = dis_dm_error,
};

static void start_dis_discovery(struct bt_conn *conn)
{
	g_peer_vid = XBOX_VID;
	g_peer_pid = 0;
	bridge_state_set_ble(BRIDGE_BLE_DISCOVERING, "Identifying pad");
	int err = bt_gatt_dm_start(conn, BT_UUID_DIS, &dis_dm_cb, NULL);
	if (err) {
		LOG_WRN("DIS discovery start failed (%d); jumping to HIDS", err);
		k_work_submit(&g_hids_discover_work);
	}
}

static void dis_discover_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn != NULL && g_sec_ok) {
		start_dis_discovery(g_conn);
	}
}

/* ---------- BLE Scanning ---------- */

static void connect_to_peer(const bt_addr_le_t *addr, const char *name, int8_t rssi)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	struct bt_conn *conn = NULL;
	int err;

	if (g_conn != NULL) {
		return;
	}

	g_pending_bonded_valid = false;
	k_work_cancel_delayable(&g_bonded_conn_work);

	bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
	LOG_INF("Connecting to %s (%s) RSSI=%d",
		(name && name[0]) ? name : "controller", addr_str, rssi);

	bt_scan_stop();
	bridge_state_set_peer((name && name[0]) ? name : "Xbox BLE", addr_str,
			      XBOX_VID, 0);
	bridge_state_set_rssi(rssi);
	bridge_state_set_ble(BRIDGE_BLE_CONNECTING, "Connecting...");

	static const struct bt_le_conn_param conn_param =
		BT_LE_CONN_PARAM_INIT(6, 12, 0, 400);

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, &conn_param, &conn);
	if (err) {
		LOG_ERR("bt_conn_le_create failed (%d)", err);
		bridge_state_set_ble(BRIDGE_BLE_SCANNING, "Conn failed");
		schedule_rescan(500);
		return;
	}

	g_conn = conn; /* Takes ownership of initial reference */
	k_work_reschedule(&g_conn_create_timeout_work, K_SECONDS(5));
}

static void scan_filter_match(struct bt_scan_device_info *device_info,
			      struct bt_scan_filter_match *filter_match,
			      bool connectable)
{
	ARG_UNUSED(filter_match);

	if (!connectable || g_conn != NULL) {
		return;
	}

	const bt_addr_le_t *addr = device_info->recv_info->addr;
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));

	struct adv_parsed parsed;
	memset(&parsed, 0, sizeof(parsed));
	if (device_info->adv_data != NULL) {
		struct net_buf_simple copy = *device_info->adv_data;
		bt_data_parse(&copy, parse_adv_cb, &parsed);
	}

	bool bonded = is_addr_bonded(addr);
	bool looks_like_xbox =
		str_contains_ci(parsed.name, "xbox") ||
		str_contains_ci(parsed.name, "nano") ||
		parsed.has_ms_mfg ||
		(parsed.has_appearance && parsed.appearance == BLE_APPEARANCE_GAMEPAD);

	LOG_INF("HIDS adv: addr=%s type=%u flags=0x%02x name='%s' app=0x%04x ms=%d bonded=%d rssi=%d",
		addr_str, device_info->recv_info->adv_type, parsed.flags,
		parsed.name, parsed.appearance,
		parsed.has_ms_mfg, bonded, device_info->recv_info->rssi);

	if (bonded || looks_like_xbox || IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD)) {
		/* Only preemptively clear a bond on SCAN_RSP (type=4), which is
		 * Xbox Nano's Pairing Mode; Xbox Series X|S includes HIDS UUID
		 * in normal ADV_IND (type=0) reconnect packets as well!
		 */
		if (bonded && device_info->recv_info->adv_type == BT_GAP_ADV_TYPE_SCAN_RSP) {
			LOG_WRN("Bonded peer %s is in Pairing Mode (SCAN_RSP HIDS); clearing stale bond",
				addr_str);
			bt_unpair(BT_ID_DEFAULT, addr);
			get_bond_count();
		}
		if (bt_addr_le_eq(addr, &g_retry_peer)) {
			clear_retry();
		}
		connect_to_peer(addr, parsed.name, device_info->recv_info->rssi);
	}
}

static void bonded_conn_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn != NULL || !g_pending_bonded_valid) {
		return;
	}

	bt_addr_le_t addr = g_pending_bonded_addr;
	int8_t rssi = g_pending_bonded_rssi;
	g_pending_bonded_valid = false;

	if (!is_addr_bonded(&addr)) {
		return;
	}

	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(&addr, addr_str, sizeof(addr_str));
	LOG_INF("No Pairing-Mode HIDS scan rsp; reconnecting bonded peer %s", addr_str);
	connect_to_peer(&addr, "Xbox Nano", rssi);
}

static void scan_filter_no_match(struct bt_scan_device_info *device_info,
				 bool connectable)
{
	if (!connectable || g_conn != NULL) {
		return;
	}

	/*
	 * Defer bonded ADV_IND reconnect by 150 ms so an active-scan SCAN_RSP
	 * containing BT_UUID_HIDS (which arrives ~1 ms later when the user is
	 * holding Pair on the Xbox Nano) can hit scan_filter_match() first,
	 * clear the old bond, and trigger a clean fresh SMP pairing.
	 */
	const bt_addr_le_t *addr = device_info->recv_info->addr;
	/* After one failed retry, ignore this advertising burst, not Pair mode. */
	if (bt_addr_le_eq(addr, &g_retry_peer) && g_retry_after_ms != 0) {
		int64_t now = k_uptime_get();
		if (now < g_retry_after_ms) {
			g_retry_after_ms = now + RETRY_QUIET_MS;
			return;
		}
		clear_retry();
	}
	if (is_addr_bonded(addr)) {
		/* Directed advertising (used by Xbox Series X|S on wake-up)
		 * never has a SCAN_RSP and only lasts ~1.28 s: connect immediately.
		 */
		if (device_info->recv_info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND) {
			char addr_str[BT_ADDR_LE_STR_LEN];
			bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
			LOG_INF("Immediate reconnect to bonded peer %s (ADV_DIRECT_IND)", addr_str);
			connect_to_peer(addr, "Xbox BLE", device_info->recv_info->rssi);
		} else if (!g_pending_bonded_valid) {
			bt_addr_le_copy(&g_pending_bonded_addr, addr);
			g_pending_bonded_rssi = device_info->recv_info->rssi;
			g_pending_bonded_valid = true;
			k_work_reschedule(&g_bonded_conn_work, K_MSEC(150));
		}
	}
}

static void scan_connecting_error(struct bt_scan_device_info *device_info)
{
	ARG_UNUSED(device_info);
	LOG_ERR("Scan connecting error");
	schedule_rescan(500);
}

BT_SCAN_CB_INIT(scan_cb, scan_filter_match, scan_filter_no_match,
		scan_connecting_error, NULL);

/* ---------- BLE Connection & Security Callbacks ---------- */

static void connected_cb(struct bt_conn *conn, uint8_t conn_err)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr_str, sizeof(addr_str));

	k_work_cancel_delayable(&g_conn_create_timeout_work);

	if (conn_err) {
		LOG_ERR("Connection failed to %s (0x%02x)", addr_str, conn_err);
		if (g_conn == conn) {
			bt_conn_unref(g_conn);
			g_conn = NULL;
		}
		bridge_state_set_ble(BRIDGE_BLE_SCANNING, "Conn err");
		schedule_rescan(500);
		return;
	}

	LOG_INF("BLE connected: %s", addr_str);
	g_input_checks = 0;
	g_sec_ok = false;
	g_discovery_started = false;
	atomic_clear(&g_input_seen);
	bridge_state_set_ble(BRIDGE_BLE_CONNECTING, "Securing BLE...");

	k_work_reschedule(&g_setup_timeout_work, K_SECONDS(8));

	int err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		LOG_ERR("bt_conn_set_security failed (%d); retrying with bond intact", err);
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	LOG_INF("BLE disconnected from %s (reason 0x%02x, sec_ok=%d)",
		addr_str, reason, g_sec_ok);

	stop_input_checks();
	k_work_cancel(&g_hids_ready_work);
	k_work_cancel(&g_hids_subscribe_work);
	k_work_cancel(&g_hids_discover_work);
	k_work_cancel_delayable(&g_dis_discover_work);
	k_work_cancel_delayable(&g_rumble_work);
	k_work_cancel_delayable(&g_conn_create_timeout_work);
	k_work_cancel_delayable(&g_setup_timeout_work);
	k_work_cancel_delayable(&g_bas_discover_work);
	k_work_cancel_delayable(&g_bonded_conn_work);
	g_pending_bonded_valid = false;

	if (g_dis_dm != NULL) {
		bt_gatt_dm_data_release(g_dis_dm);
		g_dis_dm = NULL;
	}

	if (!g_sec_ok && (reason == BT_HCI_ERR_AUTH_FAIL ||
			  reason == BT_HCI_ERR_PIN_OR_KEY_MISSING ||
			  reason == BT_HCI_ERR_TERM_DUE_TO_MIC_FAIL) && is_addr_bonded(dst)) {
		LOG_WRN("Peer authentication failed (0x%02x); unpairing", reason);
		bt_unpair(BT_ID_DEFAULT, dst);
		get_bond_count();
	}

	send_neutral_usb_report();
	g_bas_ready = false;
	g_discovering_bas = false;
	g_sec_ok = false;
	g_discovery_started = false;
	atomic_clear(&g_input_seen);
	g_gamepad_rep = NULL;
	g_rumble_rep = NULL;
	g_peer_vid = 0;
	g_peer_pid = 0;
	g_has_separate_guide = false;
	g_guide_pressed = false;
	g_last_report_len = 0;

	if (bt_hogp_assign_check(&g_hogp)) {
		bt_hogp_release(&g_hogp);
	}

	if (g_conn == conn) {
		bt_conn_unref(g_conn);
		g_conn = NULL;
	}

	bridge_state_set_ble(BRIDGE_BLE_SCANNING, "Disconnected");
	schedule_rescan(400);
}

static void security_changed_cb(struct bt_conn *conn, bt_security_t level,
				enum bt_security_err err)
{
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	if (err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L2) {
		k_work_cancel_delayable(&g_setup_timeout_work);
		LOG_ERR("Security failed for %s: level=%u err=%d", addr_str, level, err);

		bool bonded = is_addr_bonded(dst);
		if (bonded) {
			if (bt_addr_le_eq(dst, &g_sec_fail_peer)) {
				g_sec_fail_streak++;
			} else {
				bt_addr_le_copy(&g_sec_fail_peer, dst);
				g_sec_fail_streak = 1U;
			}
		}

		if (err == BT_SECURITY_ERR_AUTH_FAIL ||
		    err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING ||
		    err == BT_SECURITY_ERR_KEY_REJECTED ||
		    (bonded && g_sec_fail_streak >= 2U)) {
			g_sec_fail_streak = 0U;
			unpair_and_disconnect_current("Stale bond, retry");
		} else {
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		}
		return;
	}

	LOG_INF("Security established: %s level=%u", addr_str, level);
	g_sec_ok = true;
	g_sec_fail_streak = 0U;
	get_bond_count();
	if (!g_discovery_started) {
		g_discovery_started = true;
		/* Give SMP key distribution & auto-MTU 120 ms to settle on fresh pairs,
		 * then start DIS -> HIDS discovery cleanly from the system workqueue.
		 */
		k_work_reschedule(&g_setup_timeout_work, K_SECONDS(8));
		k_work_reschedule(&g_dis_discover_work, K_MSEC(120));
	}
}

static bool le_param_req_cb(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	ARG_UNUSED(conn);
	LOG_INF("LE param req: int_min=%u int_max=%u latency=%u timeout=%u",
		param->interval_min, param->interval_max,
		param->latency, param->timeout);

	/* Healthy Xbox Nano/Series controllers request latency=0 (active HID).
	 * Inactive-host zombie Xbox Nanos request latency=100 while continuing
	 * to broadcast ADV_IND with zero HID notifications.
	 */
	if (param->latency == 0U) {
		stop_input_checks();
		clear_retry();
	} else if (param->latency >= 50U && !atomic_get(&g_input_seen) &&
		   g_input_checks < INPUT_CHECK_WINDOWS) {
		k_work_reschedule(&g_zombie_scan_start_work, K_MSEC(100));
	}
	return true;
}

static void le_param_updated_cb(struct bt_conn *conn, uint16_t interval,
				uint16_t latency, uint16_t timeout)
{
	ARG_UNUSED(conn);
	LOG_INF("LE param updated: interval=%u latency=%u timeout=%u",
		interval, latency, timeout);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
	.security_changed = security_changed_cb,
	.le_param_req = le_param_req_cb,
	.le_param_updated = le_param_updated_cb,
};

static void auth_cancel(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	LOG_WRN("BLE pairing cancelled");
	bridge_state_set_event("Pair cancelled");
}

static void auth_pairing_confirm(struct bt_conn *conn)
{
	LOG_INF("Auto-confirming BLE pairing");
	bt_conn_auth_pairing_confirm(conn);
}

static struct bt_conn_auth_cb auth_callbacks = {
	.cancel = auth_cancel,
	.pairing_confirm = auth_pairing_confirm,
};

static void pairing_complete_cb(struct bt_conn *conn, bool bonded)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr_str, sizeof(addr_str));
	LOG_INF("Pairing complete with %s (bonded=%d)", addr_str, bonded);
	get_bond_count();
	bridge_state_set_event(bonded ? "Bonded!" : "Paired");
}

static void pairing_failed_cb(struct bt_conn *conn, enum bt_security_err reason)
{
	ARG_UNUSED(conn);
	LOG_ERR("Pairing failed (reason %d)", reason);
	bridge_state_set_event("Pair failed");
}

static void bond_deleted_cb(uint8_t id, const bt_addr_le_t *peer)
{
	ARG_UNUSED(id);
	ARG_UNUSED(peer);
	LOG_INF("Bond deleted");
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
	if (g_conn != NULL) {
		return;
	}

	int err = bt_scan_start(BT_SCAN_TYPE_SCAN_ACTIVE);
	if (err == 0) {
		LOG_INF("BLE scanning started (hold Pair on Xbox Nano)");
		bool wait_bonded = get_bond_count() > 0 && k_uptime_get() >= g_retry_after_ms;
		bridge_state_set_ble(BRIDGE_BLE_SCANNING,
				     wait_bonded ? "Wait bonded/pair" : "Hold Pair on Nano");
	} else if (err != -EALREADY) {
		LOG_ERR("bt_scan_start failed (%d)", err);
		bridge_state_set_event("Scan err");
	}
}

void ble_central_disconnect(void)
{
	if (g_conn != NULL) {
		bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

int ble_central_probe_report(void)
{
	if (g_conn == NULL || g_gamepad_rep == NULL || !bt_hogp_ready_check(&g_hogp)) {
		return -ENOTCONN;
	}
	return bt_hogp_rep_read(&g_hogp, g_gamepad_rep, hogp_read_probe_cb);
}

void ble_central_set_rumble(uint8_t big_motor, uint8_t small_motor)
{
	if (g_conn == NULL || g_rumble_rep == NULL || g_peer_pid == XBOX_NANO_PID_BLE) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&g_rumble_lock);
	g_rumble_big = big_motor;
	g_rumble_small = small_motor;
	g_rumble_dirty = true;
	k_spin_unlock(&g_rumble_lock, key);

	/* Rate-limit BLE rumble writes to ~20 Hz (50 ms) */
	if (!k_work_delayable_is_pending(&g_rumble_work)) {
		k_work_schedule(&g_rumble_work, K_MSEC(50));
	}
}

void ble_central_clear_bonds(void)
{
	LOG_INF("Clearing all BLE bonds");
	clear_retry();
	bridge_state_set_event("Clearing bonds");
	bt_scan_stop();
	if (g_conn != NULL) {
		bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
	bt_unpair(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
	get_bond_count();
	schedule_rescan(500);
}

int ble_central_init(void)
{
	int err;

	k_work_init(&g_hids_ready_work, hids_on_ready_work_fn);
	k_work_init(&g_hids_subscribe_work, hids_subscribe_work_fn);
	k_work_init(&g_hids_discover_work, hids_discover_work_fn);
	k_work_init_delayable(&g_dis_discover_work, dis_discover_work_fn);
	k_work_init_delayable(&g_rumble_work, rumble_work_fn);
	k_work_init_delayable(&g_zombie_recover_work, zombie_recover_work_fn);
	k_work_init_delayable(&g_bas_discover_work, bas_discover_work_fn);
	k_work_init_delayable(&g_rescan_work, rescan_work_fn);
	k_work_init_delayable(&g_conn_create_timeout_work, conn_create_timeout_work_fn);
	k_work_init_delayable(&g_setup_timeout_work, setup_timeout_work_fn);
	k_work_init_delayable(&g_bonded_conn_work, bonded_conn_work_fn);
	k_work_init_delayable(&g_zombie_scan_start_work, zombie_scan_start_work_fn);
	k_work_init_delayable(&g_zombie_scan_stop_work, zombie_scan_stop_work_fn);

	bt_hogp_init(&g_hogp, &hogp_init_params);
	bt_bas_client_init(&g_bas);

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
		settings_load();
	}

	get_bond_count();

	static const struct bt_le_scan_param scan_param = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = 0x0030, /* 30 ms */
		.window = 0x0028,   /* 25 ms (~83% duty cycle for fast wake-up) */
	};

	struct bt_scan_init_param scan_init = {
		.connect_if_match = false,
		.scan_param = &scan_param,
		.conn_param = BT_LE_CONN_PARAM_DEFAULT,
	};

	bt_scan_init(&scan_init);
	bt_scan_cb_register(&scan_cb);

	err = bt_scan_filter_add(BT_SCAN_FILTER_TYPE_UUID, BT_UUID_HIDS);
	if (err) {
		LOG_ERR("bt_scan_filter_add failed (%d)", err);
		return err;
	}

	err = bt_scan_filter_enable(BT_SCAN_UUID_FILTER, false);
	if (err) {
		LOG_ERR("bt_scan_filter_enable failed (%d)", err);
		return err;
	}

	ble_central_start_scan();
	return 0;
}
