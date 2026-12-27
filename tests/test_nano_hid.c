#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "nano_hid.h"

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFU);
	p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static int16_t get_le16s(const uint8_t *p)
{
	return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

int main(void)
{
	uint8_t raw15[15];
	uint8_t raw16[16];
	uint8_t out[XINPUT_REPORT_SIZE];
	struct bridge_controller_state st;

	/* 1. Centered sticks, no buttons, 15-byte BLE payload */
	memset(raw15, 0, sizeof(raw15));
	put_le16(&raw15[0], 32768); /* LX */
	put_le16(&raw15[2], 32768); /* LY */
	put_le16(&raw15[4], 32768); /* RX */
	put_le16(&raw15[6], 32768); /* RY */
	assert(nano_hid_to_xinput(raw15, 15, out, &st));
	assert(out[0] == 0x00 && out[1] == 0x14);
	assert(out[2] == 0x00 && out[3] == 0x00);
	assert(out[4] == 0 && out[5] == 0);
	assert(get_le16s(&out[6]) == 0 && get_le16s(&out[8]) == 0);
	assert(get_le16s(&out[10]) == 0 && get_le16s(&out[12]) == 0);

	/* 2. Full extremes + Y inversion + 10-bit triggers + hat Up-Right + all 11 buttons */
	put_le16(&raw15[0], 65535); /* LX full right -> +32767 */
	put_le16(&raw15[2], 0);     /* LY full up (HID 0) -> XInput +32767 */
	put_le16(&raw15[4], 0);     /* RX full left -> -32768 */
	put_le16(&raw15[6], 65535); /* RY full down (HID 65535) -> XInput -32767 */
	put_le16(&raw15[8], 1023);  /* LT max -> 255 */
	put_le16(&raw15[10], 512);  /* RT half -> 128 */
	raw15[12] = 2;              /* Hat Up-Right -> Up(0x01) | Right(0x08) */
	uint16_t all_btns = 0x0001U | 0x0002U | 0x0008U | 0x0010U | 0x0040U | 0x0080U |
			    0x0400U | 0x0800U | 0x1000U | 0x2000U | 0x4000U;
	put_le16(&raw15[13], all_btns);

	raw16[0] = 0x01;
	memcpy(&raw16[1], raw15, 15);
	assert(nano_hid_to_xinput(raw16, 16, out, &st));
	assert(get_le16s(&out[6]) == 32767);
	assert(get_le16s(&out[8]) == 32767);
	assert(get_le16s(&out[10]) == -32768);
	assert(get_le16s(&out[12]) == -32767);
	assert(out[4] == 255 && out[5] == 128);
	assert(out[2] == (0x01 | 0x08 | 0x10 | 0x20 | 0x40 | 0x80));
	assert(out[3] == (0x01 | 0x02 | 0x04 | 0x10 | 0x20 | 0x40 | 0x80));

	/* 3. Neutral helper */
	nano_hid_neutral_xinput(out);
	assert(out[0] == 0x00 && out[1] == 0x14);
	for (int i = 2; i < XINPUT_REPORT_SIZE; i++) {
		assert(out[i] == 0x00);
	}

	/* 4. Invalid lengths / wrong report ID rejected */
	assert(!nano_hid_to_xinput(raw15, 14, out, &st));
	raw16[0] = 0x05;
	assert(!nano_hid_to_xinput(raw16, 16, out, &st));

	/* 5. Xbox Series X|S (045E:0B13) 16-byte BLE payload:
	 *    - data[0] == 0x01 (LX low byte!) must NOT be misread as Report ID!
	 *    - byte 15 bit 0 is Share and must NOT trigger Back!
	 */
	uint8_t sx16[16];
	memset(sx16, 0, sizeof(sx16));
	put_le16(&sx16[0], 0x8001); /* LX low byte == 0x01 -> +1 */
	put_le16(&sx16[2], 32768);
	put_le16(&sx16[4], 32768);
	put_le16(&sx16[6], 32768);
	put_le16(&sx16[13], 0x0001U); /* A button */
	sx16[15] = 0x01U;             /* Share button */
	assert(xbox_ble_hid_to_xinput(sx16, sizeof(sx16), XBOX_SERIES_PID_BLE,
				      false, false, out, &st));
	assert(get_le16s(&out[6]) == 1);
	assert(out[3] == 0x10); /* A pressed */
	assert((out[2] & 0x20) == 0); /* Share must NOT set Back on Series X|S */

	/* 6. Xbox Elite Series 2 (045E:0B22) 19-byte BLE payload */
	uint8_t elite19[19];
	memset(elite19, 0, sizeof(elite19));
	put_le16(&elite19[0], 32768);
	put_le16(&elite19[2], 32768);
	put_le16(&elite19[4], 32768);
	put_le16(&elite19[6], 32768);
	put_le16(&elite19[13], 0x0810U); /* Y + Menu(Start) */
	assert(xbox_ble_hid_to_xinput(elite19, sizeof(elite19), XBOX_ELITE2_PID_BLE_NEW,
				      false, false, out, &st));
	assert(out[2] == 0x10 && out[3] == 0x80);

	/* 7. Legacy Xbox One S fw 3.1 (045E:02E0) 15-byte packed + separate Guide */
	uint8_t ones15[15];
	memset(ones15, 0, sizeof(ones15));
	put_le16(&ones15[0], 32768);
	put_le16(&ones15[2], 32768);
	put_le16(&ones15[4], 32768);
	put_le16(&ones15[6], 32768);
	ones15[13] = 0x04U | 0x40U; /* X + Back in packed layout */
	ones15[14] = 0x01U;         /* LS */
	assert(xbox_ble_hid_to_xinput(ones15, sizeof(ones15), XBOX_ONES_PID_BLE_OLD,
				      true, true, out, &st));
	assert(out[2] == (0x20 | 0x40)); /* Back + LS */
	assert(out[3] == (0x40 | 0x04)); /* X + separate Guide */

	/* 8. Older Xbox One S fw 4.8 (045E:02FD) 16-byte Back in byte 15 bit 0 */
	uint8_t ones16[16];
	memset(ones16, 0, sizeof(ones16));
	put_le16(&ones16[0], 32768);
	put_le16(&ones16[2], 32768);
	put_le16(&ones16[4], 32768);
	put_le16(&ones16[6], 32768);
	ones16[15] = 0x01U; /* Back on fw 4.8 */
	assert(xbox_ble_hid_to_xinput(ones16, sizeof(ones16), XBOX_ONES_PID_BLE,
				      true, false, out, &st));
	assert((out[2] & 0x20) != 0); /* Back set */

	printf("ALL Xbox BLE HID -> XInput TESTS PASSED!\n");
	return 0;
}
