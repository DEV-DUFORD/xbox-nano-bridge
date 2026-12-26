#ifndef BRIDGE_STATE_H_
#define BRIDGE_STATE_H_

#include <stdbool.h>
#include <stdint.h>

enum bridge_ble_status {
	BRIDGE_BLE_IDLE = 0,
	BRIDGE_BLE_SCANNING,
	BRIDGE_BLE_CONNECTING,
	BRIDGE_BLE_DISCOVERING,
	BRIDGE_BLE_CONNECTED,
};

struct bridge_controller_state {
	int16_t lx;
	int16_t ly;
	int16_t rx;
	int16_t ry;
	uint8_t lt;
	uint8_t rt;
	uint8_t dpad;        /* XInput bitmask: Up=0x01 Down=0x02 Left=0x04 Right=0x08 */
	uint16_t buttons;    /* XInput 16-bit combined buttons (low=buf[2], high=buf[3]) */
	uint32_t report_cnt;
};

struct bridge_status {
	enum bridge_ble_status ble_status;
	bool usb_ready;
	bool paired_exists;
	int8_t rssi;
	uint8_t battery_pct; /* 0..100, or 0xFF if unknown */
	uint8_t xinput_led;  /* Player LED command sent by host */
	uint16_t vid;
	uint16_t pid;
	char peer_name[32];
	char peer_addr[30];
	char last_event[32];
	struct bridge_controller_state input;
};

void bridge_state_init(void);
void bridge_state_get(struct bridge_status *out);

void bridge_state_set_ble(enum bridge_ble_status st, const char *event);
void bridge_state_set_peer(const char *name, const char *addr, uint16_t vid, uint16_t pid);
void bridge_state_set_battery(uint8_t pct);
void bridge_state_set_rssi(int8_t rssi);
void bridge_state_set_usb_ready(bool ready);
void bridge_state_set_xinput_led(uint8_t led);
void bridge_state_set_paired_exists(bool exists);
void bridge_state_set_event(const char *event);
void bridge_state_update_input(const struct bridge_controller_state *in);
void bridge_state_clear_input(void);

#endif /* BRIDGE_STATE_H_ */
