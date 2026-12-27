#ifndef BRIDGE_STATE_H_
#define BRIDGE_STATE_H_

#include <stdbool.h>
#include <stdint.h>

#define BRIDGE_MAX_PORTS 4U

enum bridge_ble_status {
	BRIDGE_BLE_IDLE = 0,
	BRIDGE_BLE_SCANNING,
	BRIDGE_BLE_CONNECTING,
	BRIDGE_BLE_DISCOVERING,
	BRIDGE_BLE_CONNECTED,
};

enum bridge_usb_mode {
	BRIDGE_USB_MODE_1P_WIRED = 0,
	BRIDGE_USB_MODE_4P_RECEIVER = 1,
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

struct bridge_port_status {
	enum bridge_ble_status ble_status;
	bool active;
	int8_t rssi;
	uint8_t battery_pct; /* 0..100, or 0xFF if unknown */
	uint8_t xinput_led;  /* Player LED command sent by host */
	uint16_t vid;
	uint16_t pid;
	char peer_name[24];
	char peer_addr[30];
	struct bridge_controller_state input;
};

struct bridge_status {
	enum bridge_ble_status ble_status;   /* Aggregate status for LED/single-view */
	enum bridge_usb_mode usb_mode;
	bool usb_ready;
	bool paired_exists;
	uint8_t connected_count;
	uint8_t active_count;
	uint8_t primary_port;                /* First connected/active port for 1P UI */
	int64_t toast_until_ms;
	char toast_msg[28];
	char last_event[32];
	struct bridge_port_status ports[BRIDGE_MAX_PORTS];
};

void bridge_state_init(void);
void bridge_state_get(struct bridge_status *out);

void bridge_state_set_usb_mode(enum bridge_usb_mode mode);
void bridge_state_set_usb_ready(bool ready);
void bridge_state_set_paired_exists(bool exists);
void bridge_state_set_event(const char *event);
void bridge_state_set_scanning(const char *event);
void bridge_state_set_toast(const char *msg, uint32_t duration_ms);

void bridge_state_port_set_ble(uint8_t port, enum bridge_ble_status st, const char *event);
void bridge_state_port_set_peer(uint8_t port, const char *name, const char *addr,
				uint16_t vid, uint16_t pid);
void bridge_state_port_set_battery(uint8_t port, uint8_t pct);
void bridge_state_port_set_rssi(uint8_t port, int8_t rssi);
void bridge_state_port_set_xinput_led(uint8_t port, uint8_t led);
void bridge_state_port_update_input(uint8_t port, const struct bridge_controller_state *in);
void bridge_state_port_clear(uint8_t port);
void bridge_state_port_swap(uint8_t port_a, uint8_t port_b);

#endif /* BRIDGE_STATE_H_ */
