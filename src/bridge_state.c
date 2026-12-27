#include "bridge_state.h"

#include <string.h>
#include <zephyr/kernel.h>

static struct k_mutex state_lock;
static struct bridge_status g_state;

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
	if (dst_sz == 0) {
		return;
	}
	if (src == NULL) {
		dst[0] = '\0';
		return;
	}
	strncpy(dst, src, dst_sz - 1);
	dst[dst_sz - 1] = '\0';
}

void bridge_state_init(void)
{
	k_mutex_init(&state_lock);
	k_mutex_lock(&state_lock, K_FOREVER);
	memset(&g_state, 0, sizeof(g_state));
	g_state.ble_status = BRIDGE_BLE_IDLE;
	g_state.battery_pct = 0xFF;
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

void bridge_state_set_ble(enum bridge_ble_status st, const char *event)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.ble_status = st;
	if (event != NULL) {
		copy_str(g_state.last_event, sizeof(g_state.last_event), event);
	}
	if (st == BRIDGE_BLE_IDLE || st == BRIDGE_BLE_SCANNING) {
		g_state.battery_pct = 0xFF;
		g_state.rssi = 0;
		g_state.vid = 0;
		g_state.pid = 0;
		memset(&g_state.input, 0, sizeof(g_state.input));
	}
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_peer(const char *name, const char *addr, uint16_t vid, uint16_t pid)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	if (name != NULL) {
		copy_str(g_state.peer_name, sizeof(g_state.peer_name), name);
	}
	if (addr != NULL) {
		copy_str(g_state.peer_addr, sizeof(g_state.peer_addr), addr);
	}
	if (vid != 0) {
		g_state.vid = vid;
	}
	if (pid != 0) {
		g_state.pid = pid;
	}
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_battery(uint8_t pct)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.battery_pct = pct;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_rssi(int8_t rssi)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.rssi = rssi;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_usb_ready(bool ready)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.usb_ready = ready;
	k_mutex_unlock(&state_lock);
}

void bridge_state_set_xinput_led(uint8_t led)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	g_state.xinput_led = led;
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

void bridge_state_update_input(const struct bridge_controller_state *in)
{
	if (in == NULL) {
		return;
	}
	k_mutex_lock(&state_lock, K_FOREVER);
	uint32_t cnt = g_state.input.report_cnt + 1U;
	g_state.input = *in;
	g_state.input.report_cnt = cnt;
	k_mutex_unlock(&state_lock);
}

void bridge_state_clear_input(void)
{
	k_mutex_lock(&state_lock, K_FOREVER);
	memset(&g_state.input, 0, sizeof(g_state.input));
	k_mutex_unlock(&state_lock);
}
