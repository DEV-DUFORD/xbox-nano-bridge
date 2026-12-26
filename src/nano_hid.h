#ifndef NANO_HID_H_
#define NANO_HID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bridge_state.h"

#define XINPUT_REPORT_SIZE 20

#define XBOX_NANO_VID        0x045E
#define XBOX_NANO_PID_USB    0x0B4E
#define XBOX_NANO_PID_BLE    0x0B4F

/*
 * Parse a Microsoft Xbox Nano Controller BLE HID Report 0x01
 * (15-byte payload without Report ID, or 16 bytes starting with 0x01)
 * into a 20-byte standard wired Xbox 360 XInput report and decoded state.
 */
bool nano_hid_to_xinput(const uint8_t *data, size_t len,
			uint8_t xinput_out[XINPUT_REPORT_SIZE],
			struct bridge_controller_state *state_out);

/* Build a neutral (all sticks centered, no buttons pressed) 20-byte XInput report. */
void nano_hid_neutral_xinput(uint8_t xinput_out[XINPUT_REPORT_SIZE]);

#endif /* NANO_HID_H_ */
