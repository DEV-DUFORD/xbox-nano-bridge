#ifndef NANO_HID_H_
#define NANO_HID_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bridge_state.h"

#define XINPUT_REPORT_SIZE 20

#define XBOX_VID                  0x045EU
#define XBOX_NANO_VID             XBOX_VID
#define XBOX_NANO_PID_USB         0x0B4EU
#define XBOX_NANO_PID_BLE         0x0B4FU
#define XBOX_SERIES_PID_BLE       0x0B13U
#define XBOX_ONES_PID_BLE_OLD     0x02E0U
#define XBOX_ONES_PID_BLE         0x02FDU
#define XBOX_ONES_PID_BLE_NEW     0x0B20U
#define XBOX_ELITE2_PID_BLE       0x0B05U
#define XBOX_ELITE2_PID_BLE_NEW   0x0B22U
#define XBOX_ADAPTIVE_PID_BLE     0x0B0CU
#define XBOX_ADAPTIVE_PID_BLE_NEW 0x0B21U

/*
 * Parse a Microsoft Xbox BLE HID Report 0x01 payload (without Report ID byte:
 * 15 bytes for Xbox Nano / legacy One S, 16 bytes for Xbox Series X|S & One S 5.x,
 * 18..54 bytes for Elite Series 2) into a 20-byte wired Xbox 360 XInput report.
 */
bool xbox_ble_hid_to_xinput(const uint8_t *data, size_t len, uint16_t pid,
			    bool has_separate_guide, bool guide_pressed,
			    uint8_t xinput_out[XINPUT_REPORT_SIZE],
			    struct bridge_controller_state *state_out);

/*
 * Convenience wrapper for Xbox Nano Controller HID Report 0x01
 * (15-byte BLE payload or 16-byte USB report starting with 0x01).
 */
bool nano_hid_to_xinput(const uint8_t *data, size_t len,
			uint8_t xinput_out[XINPUT_REPORT_SIZE],
			struct bridge_controller_state *state_out);

/* Build a neutral (all sticks centered, no buttons pressed) 20-byte XInput report. */
void nano_hid_neutral_xinput(uint8_t xinput_out[XINPUT_REPORT_SIZE]);

#endif /* NANO_HID_H_ */
