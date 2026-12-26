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

static struct bt_conn *g_conn;
static struct bt_hogp g_hogp;
static struct bt_hogp_rep_info *g_gamepad_rep;
static struct bt_bas_client g_bas;
static bool g_bas_ready;
static bool g_discovering_bas;
static bool g_sec_ok;
static bool g_discovery_started;
static bool g_zombie_scan_active;
static uint8_t g_presec_fail_streak;
static uint32_t g_notify_count;

static struct k_work g_hids_ready_work;
static struct k_work g_zombie_recover_work;
static struct k_work_delayable g_bas_discover_work;
static struct k_work_delayable g_rescan_work;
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

static void setup_timeout_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_conn == NULL) {
		return;
	}
	if (!g_sec_ok) {
		unpair_and_disconnect_current("Sec timeout, retry");
	} else {
		LOG_WRN("GATT/HOGP setup timed out; disconnecting to retry");
		bridge_state_set_event("Setup retry");
		bt_conn_disconnect(g_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void stop_zombie_scan(void)
{
	k_work_cancel_delayable(&g_zombie_scan_start_work);
	k_work_cancel_delayable(&g_zombie_scan_stop_work);
	if (g_zombie_scan_active) {
		g_zombie_scan_active = false;
		(void)bt_le_scan_stop();
	}
}

static void zombie_recover_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	stop_zombie_scan();
	if (g_conn != NULL && g_notify_count == 0U) {
		/*
		 * Connected Xbox Nano is still broadcasting connectable ADV_IND
		 * from its own address—meaning its HID layer never started
		 * because this dongle is not its active IdKey host.
		 * Drop the zombie link & stale bond so the user can simply
		 * hold Pair on the controller without unplugging the dongle.
		 */
		unpair_and_disconnect_current("Hold Pair on Nano");
	}
}

static void zombie_scan_cb(const bt_addr_le_t *addr, int8_t rssi,
			   uint8_t type, struct net_buf_simple *ad)
{
	ARG_UNUSED(rssi);
	ARG_UNUSED(ad);

	if (!g_zombie_scan_active || g_conn == NULL || g_notify_count > 0U) {
		return;
	}

	/* A healthy connected Xbox Nano emits zero adverts of any type.
	 * Hearing our own connected peer still advertising confirms zombie state.
	 */
	if (bt_addr_le_cmp(addr, bt_conn_get_dst(g_conn)) == 0) {
		char addr_str[BT_ADDR_LE_STR_LEN];
		bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
		LOG_WRN("Connected peer %s is still advertising (type=%u); confirmed zombie state!",
			addr_str, type);
		k_work_submit(&g_zombie_recover_work);
	}
}

static void zombie_scan_stop_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	if (g_zombie_scan_active) {
		g_zombie_scan_active = false;
		(void)bt_le_scan_stop();
		LOG_INF("Zombie check passed (connected peer is not advertising)");
	}
}

static void start_passive_zombie_check(uint32_t duration_ms)
{
	if (g_conn == NULL || !g_sec_ok || g_notify_count > 0U || g_zombie_scan_active) {
		return;
	}

	static const struct bt_le_scan_param passive_param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
	};

	int err = bt_le_scan_start(&passive_param, zombie_scan_cb);
	if (err == 0) {
		g_zombie_scan_active = true;
		LOG_INF("Running %ums passive zombie check while connected", duration_ms);
		k_work_reschedule(&g_zombie_scan_stop_work, K_MSEC(duration_ms));
	} else {
		LOG_WRN("Could not start passive zombie check (%d)", err);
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

static void bas_dm_completed(struct bt_gatt_dm *dm, void *context)
{
	ARG_UNUSED(context);
	int err;

	g_discovering_bas = false;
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

/* ---------- HOGP (HID over GATT) Client ---------- */

static uint8_t hogp_notify_cb(struct bt_hogp *hogp,
			      struct bt_hogp_rep_info *rep,
			      uint8_t err,
			      const uint8_t *data)
{
	ARG_UNUSED(hogp);

	if (err != 0 || data == NULL) {
		return BT_GATT_ITER_STOP;
	}

	uint8_t rep_id = bt_hogp_rep_id(rep);
	uint8_t size = bt_hogp_rep_size(rep);

	if (rep_id == 0x01U) {
		uint8_t xinput[XINPUT_REPORT_SIZE];
		struct bridge_controller_state st;

		if (nano_hid_to_xinput(data, size, xinput, &st)) {
			if (g_notify_count == 0U) {
				stop_zombie_scan();
			}
			g_notify_count++;
			bridge_state_update_input(&st);
			usb_xinput_send_report(xinput);
		} else {
			LOG_WRN("Unexpected report 0x01 size: %u", size);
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
	ARG_UNUSED(hogp);
	uint8_t sz = (rep != NULL) ? bt_hogp_rep_size(rep) : 0;

	LOG_DBG("HID probe read: id=0x%02x err=0x%02x size=%u",
		rep ? bt_hogp_rep_id(rep) : 0, err, sz);
	ARG_UNUSED(data);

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
	bool subscribed_gamepad = false;

	if (g_conn == NULL || !g_sec_ok) {
		return;
	}

	g_gamepad_rep = NULL;
	LOG_INF("Subscribing to all HID input reports");

	while ((rep = bt_hogp_rep_next(&g_hogp, rep)) != NULL) {
		uint8_t type = bt_hogp_rep_type(rep);
		uint8_t id = bt_hogp_rep_id(rep);
		uint8_t sz = bt_hogp_rep_size(rep);

		LOG_INF("  HID report id=0x%02x type=%u size=%u", id, type, sz);

		if (type == BT_HIDS_REPORT_TYPE_INPUT) {
			int err = bt_hogp_rep_subscribe(&g_hogp, rep, hogp_notify_cb);
			if (err) {
				LOG_WRN("Subscribe to report 0x%02x failed (%d)", id, err);
			} else {
				LOG_INF("Subscribed to input report 0x%02x", id);
				if (id == 0x01U ||
				    (g_gamepad_rep == NULL &&
				     IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD))) {
					subscribed_gamepad = true;
					g_gamepad_rep = rep;
				}
			}
		}
	}

	if (subscribed_gamepad) {
		k_work_cancel_delayable(&g_setup_timeout_work);
		(void)bt_hogp_exit_suspend(&g_hogp);
		bridge_state_set_ble(BRIDGE_BLE_CONNECTED, "Streaming XInput");
		if (g_gamepad_rep != NULL) {
			(void)bt_hogp_rep_read(&g_hogp, g_gamepad_rep, hogp_read_probe_cb);
		}
		k_work_reschedule(&g_bas_discover_work, K_MSEC(250));
		if (g_notify_count == 0U) {
			k_work_reschedule(&g_zombie_scan_start_work, K_MSEC(1500));
		}
	} else {
		unpair_and_disconnect_current("No gamepad HID");
	}
}

static void hids_on_ready_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	finish_hids_subscribe();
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
	bridge_state_set_peer((name && name[0]) ? name : "Xbox Nano", addr_str,
			      XBOX_NANO_VID, XBOX_NANO_PID_BLE);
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
		if (bonded) {
			/* Xbox Nano only advertises HIDS UUID (0x1812) when in
			 * Pairing Mode; normal reconnect uses non-discoverable
			 * ADV_IND (flags=0x04, no HIDS UUID). Clear any stale
			 * bond so fresh SMP pairing runs immediately.
			 */
			LOG_WRN("Bonded peer %s is in Pairing Mode (HIDS adv); clearing stale bond",
				addr_str);
			bt_unpair(BT_ID_DEFAULT, addr);
			get_bond_count();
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
	if (is_addr_bonded(addr) && !g_pending_bonded_valid) {
		bt_addr_le_copy(&g_pending_bonded_addr, addr);
		g_pending_bonded_rssi = device_info->recv_info->rssi;
		g_pending_bonded_valid = true;
		k_work_reschedule(&g_bonded_conn_work, K_MSEC(150));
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
	g_sec_ok = false;
	g_discovery_started = false;
	g_notify_count = 0U;
	bridge_state_set_ble(BRIDGE_BLE_CONNECTING, "Securing BLE...");

	k_work_reschedule(&g_setup_timeout_work, K_SECONDS(8));

	int err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		LOG_ERR("bt_conn_set_security failed (%d); clearing stale bond", err);
		unpair_and_disconnect_current("Sec fail, retry");
	}
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	const bt_addr_le_t *dst = bt_conn_get_dst(conn);
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(dst, addr_str, sizeof(addr_str));

	LOG_INF("BLE disconnected from %s (reason 0x%02x, sec_ok=%d)",
		addr_str, reason, g_sec_ok);

	stop_zombie_scan();
	k_work_cancel_delayable(&g_setup_timeout_work);
	k_work_cancel_delayable(&g_bas_discover_work);
	k_work_cancel_delayable(&g_bonded_conn_work);
	g_pending_bonded_valid = false;

	/* If a bonded peer dropped before security completed, clear stale keys
	 * so the next scan performs fresh SMP pairing instead of looping.
	 */
	if (!g_sec_ok && is_addr_bonded(dst)) {
		g_presec_fail_streak++;
		if (reason == BT_HCI_ERR_AUTH_FAIL ||
		    reason == BT_HCI_ERR_PIN_OR_KEY_MISSING ||
		    reason == BT_HCI_ERR_TERM_DUE_TO_MIC_FAIL ||
		    g_presec_fail_streak >= 2U) {
			LOG_WRN("Pre-security disconnect for bonded %s (reason 0x%02x, streak=%u); unpairing",
				addr_str, reason, g_presec_fail_streak);
			bt_unpair(BT_ID_DEFAULT, dst);
			get_bond_count();
			g_presec_fail_streak = 0;
		}
	}

	send_neutral_usb_report();
	g_bas_ready = false;
	g_discovering_bas = false;
	g_sec_ok = false;
	g_discovery_started = false;
	g_notify_count = 0U;
	g_gamepad_rep = NULL;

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
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr_str, sizeof(addr_str));

	if (err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L2) {
		k_work_cancel_delayable(&g_setup_timeout_work);
		LOG_ERR("Security failed for %s: level=%u err=%d; unpairing & retrying",
			addr_str, level, err);
		unpair_and_disconnect_current("Stale bond, retry");
		return;
	}

	LOG_INF("Security established: %s level=%u", addr_str, level);
	g_sec_ok = true;
	g_presec_fail_streak = 0;
	get_bond_count();
	if (!g_discovery_started) {
		g_discovery_started = true;
		/* Extend setup timeout to cover HIDS GATT discovery + HOGP prep */
		k_work_reschedule(&g_setup_timeout_work, K_SECONDS(8));
		start_hids_discovery(conn);
	}
}

static bool le_param_req_cb(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	ARG_UNUSED(conn);
	LOG_INF("LE param req: int_min=%u int_max=%u latency=%u timeout=%u",
		param->interval_min, param->interval_max,
		param->latency, param->timeout);

	/* On a high-latency standby request with zero HID reports received,
	 * run a 3s passive scan check: healthy idle controllers are silent,
	 * whereas zombie controllers continue broadcasting adverts.
	 */
	if (param->latency >= 50U && g_notify_count == 0U) {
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
		bridge_state_set_ble(BRIDGE_BLE_SCANNING,
				     get_bond_count() > 0 ? "Wait bonded/pair" : "Hold Pair on Nano");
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

void ble_central_clear_bonds(void)
{
	LOG_INF("Clearing all BLE bonds");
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
	k_work_init(&g_zombie_recover_work, zombie_recover_work_fn);
	k_work_init_delayable(&g_bas_discover_work, bas_discover_work_fn);
	k_work_init_delayable(&g_rescan_work, rescan_work_fn);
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
		.interval = BT_GAP_SCAN_FAST_INTERVAL,
		.window = BT_GAP_SCAN_FAST_WINDOW,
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
