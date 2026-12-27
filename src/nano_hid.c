#include "nano_hid.h"

#include <string.h>

/* Xbox 360 XInput report byte 2 bitmasks */
#define XINPUT_DPAD_UP     0x01U
#define XINPUT_DPAD_DOWN   0x02U
#define XINPUT_DPAD_LEFT   0x04U
#define XINPUT_DPAD_RIGHT  0x08U
#define XINPUT_BTN_START   0x10U
#define XINPUT_BTN_BACK    0x20U
#define XINPUT_BTN_LS      0x40U
#define XINPUT_BTN_RS      0x80U

/* Xbox 360 XInput report byte 3 bitmasks */
#define XINPUT_BTN_LB      0x01U
#define XINPUT_BTN_RB      0x02U
#define XINPUT_BTN_GUIDE   0x04U
#define XINPUT_BTN_A       0x10U
#define XINPUT_BTN_B       0x20U
#define XINPUT_BTN_X       0x40U
#define XINPUT_BTN_Y       0x80U

/* Xbox Nano BLE Report 0x01 sparse 16-bit button word */
#define NANO_BTN_A         0x0001U
#define NANO_BTN_B         0x0002U
#define NANO_BTN_X         0x0008U
#define NANO_BTN_Y         0x0010U
#define NANO_BTN_LB        0x0040U
#define NANO_BTN_RB        0x0080U
#define NANO_BTN_VIEW      0x0400U
#define NANO_BTN_MENU      0x0800U
#define NANO_BTN_GUIDE     0x1000U
#define NANO_BTN_LS        0x2000U
#define NANO_BTN_RS        0x4000U

static inline uint16_t read_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void write_le16(uint8_t *p, int16_t v)
{
	uint16_t u = (uint16_t)v;
	p[0] = (uint8_t)(u & 0xFFU);
	p[1] = (uint8_t)((u >> 8) & 0xFFU);
}

static inline int16_t u16_to_signed_axis(uint16_t raw)
{
	return (int16_t)((int32_t)raw - 32768);
}

static inline int16_t u16_to_inverted_axis(uint16_t raw)
{
	int32_t down = (int32_t)raw - 32768;
	if (down == -32768) {
		return 32767;
	}
	return (int16_t)(-down);
}

void nano_hid_neutral_xinput(uint8_t xinput_out[XINPUT_REPORT_SIZE])
{
	memset(xinput_out, 0, XINPUT_REPORT_SIZE);
	xinput_out[0] = 0x00;
	xinput_out[1] = XINPUT_REPORT_SIZE;
}

static bool parse_xbox_payload(const uint8_t *p, size_t len, uint16_t pid,
			       bool has_separate_guide, bool guide_pressed,
			       uint8_t xinput_out[XINPUT_REPORT_SIZE],
			       struct bridge_controller_state *state_out)
{
	if (p == NULL || xinput_out == NULL || len < 15U) {
		return false;
	}

	int16_t lx = u16_to_signed_axis(read_le16(&p[0]));
	int16_t ly = u16_to_inverted_axis(read_le16(&p[2]));
	int16_t rx = u16_to_signed_axis(read_le16(&p[4]));
	int16_t ry = u16_to_inverted_axis(read_le16(&p[6]));

	uint16_t lt_raw = read_le16(&p[8]) & 0x03FFU;
	uint16_t rt_raw = read_le16(&p[10]) & 0x03FFU;
	uint8_t lt = (uint8_t)(lt_raw >> 2);
	uint8_t rt = (uint8_t)(rt_raw >> 2);

	uint8_t hat = p[12] & 0x0FU;
	uint8_t dpad = 0;
	switch (hat) {
	case 1:
		dpad = XINPUT_DPAD_UP;
		break;
	case 2:
		dpad = XINPUT_DPAD_UP | XINPUT_DPAD_RIGHT;
		break;
	case 3:
		dpad = XINPUT_DPAD_RIGHT;
		break;
	case 4:
		dpad = XINPUT_DPAD_DOWN | XINPUT_DPAD_RIGHT;
		break;
	case 5:
		dpad = XINPUT_DPAD_DOWN;
		break;
	case 6:
		dpad = XINPUT_DPAD_DOWN | XINPUT_DPAD_LEFT;
		break;
	case 7:
		dpad = XINPUT_DPAD_LEFT;
		break;
	case 8:
		dpad = XINPUT_DPAD_UP | XINPUT_DPAD_LEFT;
		break;
	default:
		dpad = 0;
		break;
	}

	uint8_t b0 = dpad;
	uint8_t b1 = 0;

	/* Legacy Xbox One S firmware 3.1 (045E:02E0, 15-byte packed buttons) */
	if (len == 15U && pid == XBOX_ONES_PID_BLE_OLD) {
		uint8_t d0 = p[13];
		uint8_t d1 = p[14];

		if (d0 & 0x01U) { b1 |= XINPUT_BTN_A; }
		if (d0 & 0x02U) { b1 |= XINPUT_BTN_B; }
		if (d0 & 0x04U) { b1 |= XINPUT_BTN_X; }
		if (d0 & 0x08U) { b1 |= XINPUT_BTN_Y; }
		if (d0 & 0x10U) { b1 |= XINPUT_BTN_LB; }
		if (d0 & 0x20U) { b1 |= XINPUT_BTN_RB; }
		if (d0 & 0x40U) { b0 |= XINPUT_BTN_BACK; }
		if (d0 & 0x80U) { b0 |= XINPUT_BTN_START; }
		if (d1 & 0x01U) { b0 |= XINPUT_BTN_LS; }
		if (d1 & 0x02U) { b0 |= XINPUT_BTN_RS; }
		if (guide_pressed) { b1 |= XINPUT_BTN_GUIDE; }
	} else {
		/* Standard sparse 16-bit button word shared by Xbox Nano (0B4F),
		 * Xbox Series X|S (0B13), Xbox One S 4.x/5.x (02FD/0B20),
		 * Elite Series 2 (0B05/0B22), and Adaptive (0B0C/0B21).
		 */
		uint16_t btns = read_le16(&p[13]);

		if (btns & NANO_BTN_MENU)  { b0 |= XINPUT_BTN_START; }
		if (btns & NANO_BTN_VIEW)  { b0 |= XINPUT_BTN_BACK; }
		if (btns & NANO_BTN_LS)    { b0 |= XINPUT_BTN_LS; }
		if (btns & NANO_BTN_RS)    { b0 |= XINPUT_BTN_RS; }

		if (btns & NANO_BTN_LB)    { b1 |= XINPUT_BTN_LB; }
		if (btns & NANO_BTN_RB)    { b1 |= XINPUT_BTN_RB; }
		if (btns & NANO_BTN_A)     { b1 |= XINPUT_BTN_A; }
		if (btns & NANO_BTN_B)     { b1 |= XINPUT_BTN_B; }
		if (btns & NANO_BTN_X)     { b1 |= XINPUT_BTN_X; }
		if (btns & NANO_BTN_Y)     { b1 |= XINPUT_BTN_Y; }

		if (has_separate_guide) {
			if (guide_pressed) { b1 |= XINPUT_BTN_GUIDE; }
		} else if (btns & NANO_BTN_GUIDE) {
			b1 |= XINPUT_BTN_GUIDE;
		}

		/* Older Xbox One S / Elite 2 4.x firmware places Back in byte 15 bit 0
		 * (on Xbox Series X|S 0B13 and 5.x firmware, byte 15 bit 0 is Share).
		 */
		if (len >= 16U &&
		    (pid == XBOX_ONES_PID_BLE ||
		     pid == XBOX_ELITE2_PID_BLE ||
		     pid == XBOX_ADAPTIVE_PID_BLE)) {
			if (p[15] & 0x01U) {
				b0 |= XINPUT_BTN_BACK;
			}
		}
	}

	memset(xinput_out, 0, XINPUT_REPORT_SIZE);
	xinput_out[0] = 0x00;
	xinput_out[1] = XINPUT_REPORT_SIZE;
	xinput_out[2] = b0;
	xinput_out[3] = b1;
	xinput_out[4] = lt;
	xinput_out[5] = rt;
	write_le16(&xinput_out[6], lx);
	write_le16(&xinput_out[8], ly);
	write_le16(&xinput_out[10], rx);
	write_le16(&xinput_out[12], ry);

	if (state_out != NULL) {
		state_out->lx = lx;
		state_out->ly = ly;
		state_out->rx = rx;
		state_out->ry = ry;
		state_out->lt = lt;
		state_out->rt = rt;
		state_out->dpad = dpad;
		state_out->buttons = (uint16_t)b0 | ((uint16_t)b1 << 8);
	}

	return true;
}

bool xbox_ble_hid_to_xinput(const uint8_t *data, size_t len, uint16_t pid,
			    bool has_separate_guide, bool guide_pressed,
			    uint8_t xinput_out[XINPUT_REPORT_SIZE],
			    struct bridge_controller_state *state_out)
{
	return parse_xbox_payload(data, len, pid, has_separate_guide, guide_pressed,
				  xinput_out, state_out);
}

bool nano_hid_to_xinput(const uint8_t *data, size_t len,
			uint8_t xinput_out[XINPUT_REPORT_SIZE],
			struct bridge_controller_state *state_out)
{
	if (data == NULL) {
		return false;
	}
	if (len == 15U) {
		return parse_xbox_payload(data, 15U, XBOX_NANO_PID_BLE, false, false,
					  xinput_out, state_out);
	}
	if (len == 16U && data[0] == 0x01U) {
		return parse_xbox_payload(data + 1, 15U, XBOX_NANO_PID_BLE, false, false,
					  xinput_out, state_out);
	}
	return false;
}
