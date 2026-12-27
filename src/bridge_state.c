#include "bridge_state.h"

#include <string.h>
#include <zephyr/kernel.h>

static struct k_mutex state_lock;
static struct bridge_status g_state;

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (dst_sz == 0U) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	strncpy(dst, src, dst_sz - 1U);
	dst[dst_sz - 1U] = '\0';
}

static void recompute_aggregate_locked(void)
{
	uint8_t conn_cnt = 0U;
	uint8_t act_cnt = 0U;
	uint8_t primary = 0U;
	bool found_conn = false;
	bool found_act = false;
	enum bridge_ble_status agg = BRIDGE_BLE_SCANNING;

	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		const struct bridge_port_status *p = &g_state.ports[i];
		if (!p->active) {
			continue;
		}
		act_cnt++;
		if (!found_act) {
			found_act = true;
			primary = i;
		}
		if (p->ble_status == BRIDGE_BLE_CONNECTED) {
			conn_cnt++;
			if (!found_conn) {
				found_conn = true;
				primary = i;
			}
			agg = BRIDGE_BLE_CONNECTED;
		} else if (agg != BRIDGE_BLE_CONNECTED &&
			   (p->ble_status == BRIDGE_BLE_CONNECTING ||
			    p->ble_status == BRIDGE_BLE_DISCOVERING)) {
			agg = p->ble_status;
		}
	}

	g_state.connected_count = conn_cnt;
	g_state.active_count = act_cnt;
	g_state.primary_port = primary;
	g_state.ble_status = agg;
}

void bridge_state_init(void)
{
	k_mutex_init(&state_lock);
	k_mutex_lock(&state_lock, K_FOREVER);
	memset(&g_state, 0, sizeof(g_state));
	g_state.ble_status = BRIDGE_BLE_IDLE;
	g_state.usb_mode = BRIDGE_USB_MODE_1P_WIRED;
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		g_state.ports[i].ble_status = BRIDGE_BLE_IDLE;
		g_state.ports[i].battery_pct = 0xFFU;
	}
	copy_str(g_state.last_event, sizeof(g_state.last_event), "Booting");
	k_mutex_unlock(&state_lock);
}

void bridge_state_get(struct bridge_status *out)
{
	if (out == NULL) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	*out = g_state;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_usb_mode(enum bridge_usb_mode mode)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.usb_mode = mode;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_usb_ready(bool ready)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.usb_ready = ready;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_paired_exists(bool exists)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.paired_exists = exists;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_event(const char *event)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	copy_str(g_state.last_event, sizeof(g_state.last_event), event);
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_scanning(const char *event)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	if (event != NULL) {
		copy_str(g_state.last_event, sizeof(g_state.last_event), event);
	}
	recompute_aggregate_locked();
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_toast(const char *msg, uint32_t duration_ms)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	copy_str(g_state.toast_msg, sizeof(g_state.toast_msg), msg);
	g_state.toast_until_ms = k_uptime_get() + (int64_t)duration_ms;
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_set_ble(uint8_t port, enum bridge_ble_status st, const char *event)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	struct bridge_port_status *p = &g_state.ports[port];
	p->ble_status = st;
	p->active = (st == BRIDGE_BLE_CONNECTING ||
		     st == BRIDGE_BLE_DISCOVERING ||
		     st == BRIDGE_BLE_CONNECTED);
	if (!p->active) {
		p->battery_pct = 0xFFU;
		p->rssi = 0;
		p->vid = 0;
		p->pid = 0;
		memset(&p->input, 0, sizeof(p->input));
	}
	if (event != NULL) {
		copy_str(g_state.last_event, sizeof(g_state.last_event), event);
	}
	recompute_aggregate_locked();
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_set_peer(uint8_t port, const char *name, const char *addr,
				uint16_t vid, uint16_t pid)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	struct bridge_port_status *p = &g_state.ports[port];
	if (name != NULL) {
		copy_str(p->peer_name, sizeof(p->peer_name), name);
	}
	if (addr != NULL) {
		copy_str(p->peer_addr, sizeof(p->peer_addr), addr);
	}
	if (vid != 0U) {
		p->vid = vid;
	}
	if (pid != 0U) {
		p->pid = pid;
	}
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_set_battery(uint8_t port, uint8_t pct)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.ports[port].battery_pct = pct;
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_set_rssi(uint8_t port, int8_t rssi)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.ports[port].rssi = rssi;
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_set_xinput_led(uint8_t port, uint8_t led)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.ports[port].xinput_led = led;
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_update_input(uint8_t port, const struct bridge_controller_state *in)
{
	if (port >= BRIDGE_MAX_PORTS || in == NULL) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	uint32_t cnt = g_state.ports[port].input.report_cnt + 1U;
	g_state.ports[port].input = *in;
	g_state.ports[port].input.report_cnt = cnt;
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_clear(uint8_t port)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	uint8_t led = g_state.ports[port].xinput_led;
	memset(&g_state.ports[port], 0, sizeof(g_state.ports[port]));
	g_state.ports[port].ble_status = BRIDGE_BLE_IDLE;
	g_state.ports[port].battery_pct = 0xFFU;
	g_state.ports[port].xinput_led = led;
	recompute_aggregate_locked();
	k_mutex_unlock(&state_lock);
}

void bridge_state_port_swap(uint8_t port_a, uint8_t port_b)
{
	if (port_a >= BRIDGE_MAX_PORTS || port_b >= BRIDGE_MAX_PORTS || port_a == port_b) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	struct bridge_port_status tmp = g_state.ports[port_a];
	uint8_t led_a = g_state.ports[port_a].xinput_led;
	uint8_t led_b = g_state.ports[port_b].xinput_led;

	g_state.ports[port_a] = g_state.ports[port_b];
	g_state.ports[port_b] = tmp;
	/* Keep host-assigned player LEDs tied to their USB ports */
	g_state.ports[port_a].xinput_led = led_a;
	g_state.ports[port_b].xinput_led = led_b;

	recompute_aggregate_locked();
	k_mutex_unlock(&state_lock);
}
