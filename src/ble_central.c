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
static struct bt_bas_client g_bas;
static bool g_bas_ready;
static bool g_discovering_bas;

static struct k_work g_hids_ready_work;
static struct k_work g_bas_discover_work;
static struct k_work_delayable g_rescan_work;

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

static void hids_on_ready_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);
	struct bt_hogp_rep_info *rep = NULL;
	bool subscribed_gamepad = false;

	LOG_INF("HOGP client ready; inspecting input reports");

	while ((rep = bt_hogp_rep_next(&g_hogp, rep)) != NULL) {
		uint8_t type = bt_hogp_rep_type(rep);
		uint8_t id = bt_hogp_rep_id(rep);
		uint8_t sz = bt_hogp_rep_size(rep);

		LOG_INF("  HID report id=0x%02x type=%u size=%u", id, type, sz);

		if (type == BT_HIDS_REPORT_TYPE_INPUT && id == 0x01U) {
			int err = bt_hogp_rep_subscribe(&g_hogp, rep, hogp_notify_cb);
			if (err) {
				LOG_ERR("Subscribe to report 0x01 failed (%d)", err);
				bridge_state_set_event("Sub fail");
			} else {
				subscribed_gamepad = true;
				LOG_INF("Subscribed to gamepad report 0x01");
			}
		}
	}

	/* Fallback: if controller uses a different single gamepad input report ID */
	if (!subscribed_gamepad) {
		rep = NULL;
		while ((rep = bt_hogp_rep_next(&g_hogp, rep)) != NULL) {
			if (bt_hogp_rep_type(rep) == BT_HIDS_REPORT_TYPE_INPUT) {
				int err = bt_hogp_rep_subscribe(&g_hogp, rep, hogp_notify_cb);
				if (err == 0) {
					subscribed_gamepad = true;
					LOG_INF("Fallback subscribe id=0x%02x",
						bt_hogp_rep_id(rep));
				}
			}
		}
	}

	if (subscribed_gamepad) {
		bridge_state_set_ble(BRIDGE_BLE_CONNECTED, "Streaming XInput");
		k_work_submit(&g_bas_discover_work);
	} else {
		bridge_state_set_event("No HID input rep");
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
	LOG_ERR("HOGP preparation failed (err %d)", err);
	bridge_state_set_event("HOGP prep err");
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
		LOG_ERR("bt_hogp_handles_assign failed (%d)", err);
		bridge_state_set_event("HIDS assign err");
	}
}

static void hids_dm_not_found(struct bt_conn *conn, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(context);
	LOG_WRN("HIDS service not found on peer");
	bridge_state_set_event("No HIDS svc");
}

static void hids_dm_error(struct bt_conn *conn, int err, void *context)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(context);
	LOG_ERR("HIDS discovery error (%d)", err);
	bridge_state_set_event("GATT disc err");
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
		LOG_ERR("Failed to start HIDS discovery (%d)", err);
		bridge_state_set_event("Disc start err");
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

	LOG_INF("HIDS adv: addr=%s name='%s' app=0x%04x ms=%d bonded=%d rssi=%d",
		addr_str, parsed.name, parsed.appearance,
		parsed.has_ms_mfg, bonded, device_info->recv_info->rssi);

	if (bonded || looks_like_xbox || IS_ENABLED(CONFIG_BRIDGE_ACCEPT_ANY_HID_GAMEPAD)) {
		connect_to_peer(addr, parsed.name, device_info->recv_info->rssi);
	}
}

static void scan_filter_no_match(struct bt_scan_device_info *device_info,
				 bool connectable)
{
	if (!connectable || g_conn != NULL) {
		return;
	}

	const bt_addr_le_t *addr = device_info->recv_info->addr;
	if (device_info->recv_info->adv_type == BT_GAP_ADV_TYPE_ADV_DIRECT_IND ||
	    is_addr_bonded(addr)) {
		char addr_str[BT_ADDR_LE_STR_LEN];
		bt_addr_le_to_str(addr, addr_str, sizeof(addr_str));
		LOG_INF("Reconnecting to bonded/directed peer %s", addr_str);
		connect_to_peer(addr, "Xbox Nano", device_info->recv_info->rssi);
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
	bridge_state_set_ble(BRIDGE_BLE_CONNECTING, "Securing BLE...");

	int err = bt_conn_set_security(conn, BT_SECURITY_L2);
	if (err) {
		LOG_WRN("bt_conn_set_security returned %d; trying discovery", err);
		start_hids_discovery(conn);
	}
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	char addr_str[BT_ADDR_LE_STR_LEN];
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr_str, sizeof(addr_str));

	LOG_INF("BLE disconnected from %s (reason 0x%02x)", addr_str, reason);

	send_neutral_usb_report();
	g_bas_ready = false;
	g_discovering_bas = false;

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

	if (err != BT_SECURITY_ERR_SUCCESS) {
		LOG_ERR("Security failed for %s: level=%u err=%d", addr_str, level, err);
		if (err == BT_SECURITY_ERR_PIN_OR_KEY_MISSING) {
			/* Stale bond (e.g. controller paired elsewhere): drop bond & retry */
			LOG_WRN("Stale bond detected; clearing bond for %s", addr_str);
			bridge_state_set_event("Stale bond, retry");
			bt_unpair(BT_ID_DEFAULT, bt_conn_get_dst(conn));
			bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		} else {
			bridge_state_set_event("BLE sec err");
		}
		return;
	}

	LOG_INF("Security established: %s level=%u", addr_str, level);
	get_bond_count();
	start_hids_discovery(conn);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected_cb,
	.disconnected = disconnected_cb,
	.security_changed = security_changed_cb,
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
	k_work_init(&g_bas_discover_work, bas_discover_work_fn);
	k_work_init_delayable(&g_rescan_work, rescan_work_fn);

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
		.options = BT_LE_SCAN_OPT_FILTER_DUPLICATE,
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
