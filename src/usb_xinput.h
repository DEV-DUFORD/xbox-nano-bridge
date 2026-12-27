#ifndef USB_XINPUT_H_
#define USB_XINPUT_H_

#include <stdbool.h>
#include <stdint.h>

#include "bridge_state.h"
#include "nano_hid.h"

int usb_xinput_init(void);
void usb_xinput_request_mode(enum bridge_usb_mode mode);
enum bridge_usb_mode usb_xinput_get_mode(void);
uint8_t usb_xinput_get_active_ifaces(void);
void usb_xinput_force_ifaces(int count);

int usb_xinput_send_report(uint8_t port, const uint8_t report[XINPUT_REPORT_SIZE]);
void usb_xinput_set_port_connected(uint8_t port, bool connected);
void usb_xinput_swap_ports(uint8_t port_a, uint8_t port_b);
void usb_xinput_set_port_battery(uint8_t port, uint8_t pct);
bool usb_xinput_is_ready(void);

#endif /* USB_XINPUT_H_ */
