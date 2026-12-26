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

	printf("ALL nano_hid_to_xinput TESTS PASSED!\n");
	return 0;
}
