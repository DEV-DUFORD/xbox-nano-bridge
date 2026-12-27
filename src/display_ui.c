#include "display_ui.h"

#include <stdio.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "bridge_state.h"
#include "nano_hid.h"

LOG_MODULE_REGISTER(display_ui, LOG_LEVEL_INF);

#define DISP_W          160
#define DISP_H          68
#define DISP_STRIDE     (DISP_W / 8)
#define DISP_BUF_SIZE   (DISP_STRIDE * DISP_H)

static const struct device *g_disp;
static uint8_t g_fb[DISP_BUF_SIZE];
static uint8_t g_prev_fb[DISP_BUF_SIZE];
static bool g_has_drawn;

/*
 * Sharp LS0XX PIXEL_FORMAT_MONO01:
 *   bit=1 => white (reflective background), bit=0 => black (dark ink)
 *   LSB-first within each horizontal byte.
 */
static inline void fb_clear(bool white_bg)
{
	memset(g_fb, white_bg ? 0xFF : 0x00, sizeof(g_fb));
}

static inline void fb_set_pixel(int x, int y, bool ink)
{
	if (x < 0 || x >= DISP_W || y < 0 || y >= DISP_H) {
		return;
	}
#if defined(CONFIG_BRIDGE_DISPLAY_ROTATE_180)
	x = (DISP_W - 1) - x;
	y = (DISP_H - 1) - y;
#endif
	uint8_t mask = (uint8_t)(1U << (x & 7));
	uint8_t *cell = &g_fb[y * DISP_STRIDE + (x >> 3)];
	if (ink) {
		*cell &= (uint8_t)~mask; /* black ink = 0 */
	} else {
		*cell |= mask;           /* white bg  = 1 */
	}
}

static void fb_hline(int x, int y, int w, bool ink)
{
	for (int i = 0; i < w; i++) {
		fb_set_pixel(x + i, y, ink);
	}
}

static void fb_vline(int x, int y, int h, bool ink)
{
	for (int i = 0; i < h; i++) {
		fb_set_pixel(x, y + i, ink);
	}
}

static void fb_rect(int x, int y, int w, int h, bool ink)
{
	fb_hline(x, y, w, ink);
	fb_hline(x, y + h - 1, w, ink);
	fb_vline(x, y, h, ink);
	fb_vline(x + w - 1, y, h, ink);
}

static void fb_fill_rect(int x, int y, int w, int h, bool ink)
{
	for (int j = 0; j < h; j++) {
		fb_hline(x, y + j, w, ink);
	}
}

/* Compact 5x7 uppercase/ASCII font (columns, LSB = top pixel) */
static void glyph_5x7(char c, uint8_t cols[5])
{
	if (c >= 'a' && c <= 'z') {
		c = (char)(c - 'a' + 'A');
	}
	memset(cols, 0, 5);

	switch (c) {
	case 'A': { uint8_t g[5] = {0x7E, 0x11, 0x11, 0x11, 0x7E}; memcpy(cols, g, 5); break; }
	case 'B': { uint8_t g[5] = {0x7F, 0x49, 0x49, 0x49, 0x36}; memcpy(cols, g, 5); break; }
	case 'C': { uint8_t g[5] = {0x3E, 0x41, 0x41, 0x41, 0x22}; memcpy(cols, g, 5); break; }
	case 'D': { uint8_t g[5] = {0x7F, 0x41, 0x41, 0x22, 0x1C}; memcpy(cols, g, 5); break; }
	case 'E': { uint8_t g[5] = {0x7F, 0x49, 0x49, 0x49, 0x41}; memcpy(cols, g, 5); break; }
	case 'F': { uint8_t g[5] = {0x7F, 0x09, 0x09, 0x09, 0x01}; memcpy(cols, g, 5); break; }
	case 'G': { uint8_t g[5] = {0x3E, 0x41, 0x49, 0x49, 0x7A}; memcpy(cols, g, 5); break; }
	case 'H': { uint8_t g[5] = {0x7F, 0x08, 0x08, 0x08, 0x7F}; memcpy(cols, g, 5); break; }
	case 'I': { uint8_t g[5] = {0x00, 0x41, 0x7F, 0x41, 0x00}; memcpy(cols, g, 5); break; }
	case 'J': { uint8_t g[5] = {0x20, 0x40, 0x41, 0x3F, 0x01}; memcpy(cols, g, 5); break; }
	case 'K': { uint8_t g[5] = {0x7F, 0x08, 0x14, 0x22, 0x41}; memcpy(cols, g, 5); break; }
	case 'L': { uint8_t g[5] = {0x7F, 0x40, 0x40, 0x40, 0x40}; memcpy(cols, g, 5); break; }
	case 'M': { uint8_t g[5] = {0x7F, 0x02, 0x0C, 0x02, 0x7F}; memcpy(cols, g, 5); break; }
	case 'N': { uint8_t g[5] = {0x7F, 0x04, 0x08, 0x10, 0x7F}; memcpy(cols, g, 5); break; }
	case 'O': { uint8_t g[5] = {0x3E, 0x41, 0x41, 0x41, 0x3E}; memcpy(cols, g, 5); break; }
	case 'P': { uint8_t g[5] = {0x7F, 0x09, 0x09, 0x09, 0x06}; memcpy(cols, g, 5); break; }
	case 'Q': { uint8_t g[5] = {0x3E, 0x41, 0x51, 0x21, 0x5E}; memcpy(cols, g, 5); break; }
	case 'R': { uint8_t g[5] = {0x7F, 0x09, 0x19, 0x29, 0x46}; memcpy(cols, g, 5); break; }
	case 'S': { uint8_t g[5] = {0x46, 0x49, 0x49, 0x49, 0x31}; memcpy(cols, g, 5); break; }
	case 'T': { uint8_t g[5] = {0x01, 0x01, 0x7F, 0x01, 0x01}; memcpy(cols, g, 5); break; }
	case 'U': { uint8_t g[5] = {0x3F, 0x40, 0x40, 0x40, 0x3F}; memcpy(cols, g, 5); break; }
	case 'V': { uint8_t g[5] = {0x1F, 0x20, 0x40, 0x20, 0x1F}; memcpy(cols, g, 5); break; }
	case 'W': { uint8_t g[5] = {0x3F, 0x40, 0x38, 0x40, 0x3F}; memcpy(cols, g, 5); break; }
	case 'X': { uint8_t g[5] = {0x63, 0x14, 0x08, 0x14, 0x63}; memcpy(cols, g, 5); break; }
	case 'Y': { uint8_t g[5] = {0x07, 0x08, 0x70, 0x08, 0x07}; memcpy(cols, g, 5); break; }
	case 'Z': { uint8_t g[5] = {0x61, 0x51, 0x49, 0x45, 0x43}; memcpy(cols, g, 5); break; }
	case '0': { uint8_t g[5] = {0x3E, 0x51, 0x49, 0x45, 0x3E}; memcpy(cols, g, 5); break; }
	case '1': { uint8_t g[5] = {0x00, 0x42, 0x7F, 0x40, 0x00}; memcpy(cols, g, 5); break; }
	case '2': { uint8_t g[5] = {0x42, 0x61, 0x51, 0x49, 0x46}; memcpy(cols, g, 5); break; }
	case '3': { uint8_t g[5] = {0x21, 0x41, 0x45, 0x4B, 0x31}; memcpy(cols, g, 5); break; }
	case '4': { uint8_t g[5] = {0x18, 0x14, 0x12, 0x7F, 0x10}; memcpy(cols, g, 5); break; }
	case '5': { uint8_t g[5] = {0x27, 0x45, 0x45, 0x45, 0x39}; memcpy(cols, g, 5); break; }
	case '6': { uint8_t g[5] = {0x3C, 0x4A, 0x49, 0x49, 0x30}; memcpy(cols, g, 5); break; }
	case '7': { uint8_t g[5] = {0x01, 0x71, 0x09, 0x05, 0x03}; memcpy(cols, g, 5); break; }
	case '8': { uint8_t g[5] = {0x36, 0x49, 0x49, 0x49, 0x36}; memcpy(cols, g, 5); break; }
	case '9': { uint8_t g[5] = {0x06, 0x49, 0x49, 0x29, 0x1E}; memcpy(cols, g, 5); break; }
	case ':': { uint8_t g[5] = {0x00, 0x36, 0x36, 0x00, 0x00}; memcpy(cols, g, 5); break; }
	case '-': { uint8_t g[5] = {0x08, 0x08, 0x08, 0x08, 0x08}; memcpy(cols, g, 5); break; }
	case '.': { uint8_t g[5] = {0x00, 0x60, 0x60, 0x00, 0x00}; memcpy(cols, g, 5); break; }
	case '/': { uint8_t g[5] = {0x20, 0x10, 0x08, 0x04, 0x02}; memcpy(cols, g, 5); break; }
	case '%': { uint8_t g[5] = {0x23, 0x13, 0x08, 0x64, 0x62}; memcpy(cols, g, 5); break; }
	case '!': { uint8_t g[5] = {0x00, 0x00, 0x5F, 0x00, 0x00}; memcpy(cols, g, 5); break; }
	case '>': { uint8_t g[5] = {0x00, 0x41, 0x22, 0x14, 0x08}; memcpy(cols, g, 5); break; }
	case '<': { uint8_t g[5] = {0x08, 0x14, 0x22, 0x41, 0x00}; memcpy(cols, g, 5); break; }
	case '+': { uint8_t g[5] = {0x08, 0x08, 0x3E, 0x08, 0x08}; memcpy(cols, g, 5); break; }
	case '*': { uint8_t g[5] = {0x14, 0x08, 0x3E, 0x08, 0x14}; memcpy(cols, g, 5); break; }
	case '=': { uint8_t g[5] = {0x14, 0x14, 0x14, 0x14, 0x14}; memcpy(cols, g, 5); break; }
	case '(': { uint8_t g[5] = {0x00, 0x1C, 0x22, 0x41, 0x00}; memcpy(cols, g, 5); break; }
	case ')': { uint8_t g[5] = {0x00, 0x41, 0x22, 0x1C, 0x00}; memcpy(cols, g, 5); break; }
	default:
		break;
	}
}

static void fb_draw_text(int x, int y, const char *s, bool ink)
{
	while (*s && x < DISP_W) {
		uint8_t cols[5];
		glyph_5x7(*s, cols);
		for (int c = 0; c < 5; c++) {
			uint8_t bits = cols[c];
			for (int r = 0; r < 7; r++) {
				if (bits & (1U << r)) {
					fb_set_pixel(x + c, y + r, ink);
				}
			}
		}
		x += 6;
		s++;
	}
}

static void draw_badge(int x, int y, const char *label, bool active)
{
	int len = (int)strlen(label);
	int w = len * 6 + 1; /* 5px glyph + 1px spacing + 1px side padding */
	int h = 9;
	if (active) {
		fb_fill_rect(x, y, w, h, true);
		fb_draw_text(x + 1, y + 1, label, false);
	} else {
		fb_draw_text(x + 1, y + 1, label, true);
	}
}

static void draw_stick(int x, int y, int sz, int16_t ax, int16_t ay, bool clicked)
{
	fb_rect(x, y, sz, sz, true);
	if (clicked) {
		/* Bold double border on L3/R3 click */
		fb_rect(x + 1, y + 1, sz - 2, sz - 2, true);
	}
	int cx = x + sz / 2;
	int cy = y + sz / 2;
	fb_set_pixel(cx, cy, true);

	int dx = ((int32_t)ax * (sz / 2 - 3)) / 32768;
	int dy = -((int32_t)ay * (sz / 2 - 3)) / 32768;
	if (clicked) {
		fb_fill_rect(cx + dx - 2, cy + dy - 2, 5, 5, true);
	} else {
		fb_fill_rect(cx + dx - 1, cy + dy - 1, 3, 3, true);
	}
}

static void draw_trigger_bar(int x, int y, int w, int h, uint8_t val)
{
	fb_rect(x, y, w, h, true);
	int fill = ((int)val * (h - 2)) / 255;
	if (fill > 0) {
		fb_fill_rect(x + 1, y + h - 1 - fill, w - 2, fill, true);
	}
}

static const char *short_tag_for_pid(uint16_t pid)
{
	switch (pid) {
	case XBOX_NANO_PID_BLE:
		return "NANO";
	case XBOX_SERIES_PID_BLE:
		return "XBSX";
	case XBOX_ONES_PID_BLE:
	case XBOX_ONES_PID_BLE_OLD:
	case XBOX_ONES_PID_BLE_NEW:
		return "XB1S";
	case XBOX_ELITE2_PID_BLE:
	case XBOX_ELITE2_PID_BLE_NEW:
		return "ELIT";
	case XBOX_ADAPTIVE_PID_BLE:
	case XBOX_ADAPTIVE_PID_BLE_NEW:
		return "ADPT";
	default:
		return "XBOX";
	}
}

static const char *header_for_pid(uint16_t pid, enum bridge_ble_status ble_st)
{
	if (ble_st != BRIDGE_BLE_CONNECTED) {
		return "XBOX>360";
	}
	switch (pid) {
	case XBOX_NANO_PID_BLE:
		return "NANO>360";
	case XBOX_SERIES_PID_BLE:
		return "XBSX>360";
	case XBOX_ONES_PID_BLE:
	case XBOX_ONES_PID_BLE_OLD:
	case XBOX_ONES_PID_BLE_NEW:
		return "XB1S>360";
	case XBOX_ELITE2_PID_BLE:
	case XBOX_ELITE2_PID_BLE_NEW:
		return "ELIT>360";
	case XBOX_ADAPTIVE_PID_BLE:
	case XBOX_ADAPTIVE_PID_BLE_NEW:
		return "ADPT>360";
	default:
		return "XBOX>360";
	}
}

static void draw_dpad_arrow(int x, int y, uint8_t dir_idx, bool ink)
{
	/* 5x7 bitmaps (bit 4 = leftmost col 0, bit 0 = rightmost col 4):
	 * 0 = Up (P1), 1 = Right (P2), 2 = Down (P3), 3 = Left (P4)
	 */
	static const uint8_t arrows[4][7] = {
		{ 0x04, 0x0E, 0x1F, 0x04, 0x04, 0x04, 0x04 }, /* Up    */
		{ 0x00, 0x04, 0x06, 0x1F, 0x06, 0x04, 0x00 }, /* Right */
		{ 0x04, 0x04, 0x04, 0x04, 0x1F, 0x0E, 0x04 }, /* Down  */
		{ 0x00, 0x04, 0x0C, 0x1F, 0x0C, 0x04, 0x00 }, /* Left  */
	};
	const uint8_t *rows = arrows[dir_idx & 3U];

	for (int r = 0; r < 7; r++) {
		uint8_t bits = rows[r];
		for (int c = 0; c < 5; c++) {
			if (bits & (1U << (4 - c))) {
				fb_set_pixel(x + c, y + r, ink);
			}
		}
	}
}

static void render_multi_port(const struct bridge_status *st)
{
	char line[32];

	fb_clear(true);

	/* Inverted header bar */
	fb_fill_rect(0, 0, DISP_W, 11, true);
	fb_draw_text(3, 2, "4P XBOX>360", false);
	snprintf(line, sizeof(line), "%u/4 ON", (unsigned)st->connected_count);
	fb_draw_text(118, 2, line, false);

	/* 4 port rows: y = 13, 23, 33, 43 (each 9 px tall) */
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		const struct bridge_port_status *p = &st->ports[i];
		int y = 13 + (int)i * 10;
		char ptag[4];
		snprintf(ptag, sizeof(ptag), "P%u", (unsigned)(i + 1U));

		bool connected = (p->ble_status == BRIDGE_BLE_CONNECTED);
		draw_badge(2, y, ptag, connected);
		/* Show the D-pad arrow mapped to this port (Up/Right/Down/Left) */
		draw_dpad_arrow(19, y + 1, i, true);

		if (connected) {
			fb_draw_text(27, y + 1, short_tag_for_pid(p->pid), true);

			if (p->battery_pct <= 100U) {
				snprintf(line, sizeof(line), "%3u%%", (unsigned)p->battery_pct);
			} else {
				snprintf(line, sizeof(line), " --%%");
			}
			fb_draw_text(54, y + 1, line, true);

			snprintf(line, sizeof(line), "%4d", (int)p->rssi);
			fb_draw_text(81, y + 1, line, true);

			/* Active input indicator (button or stick activity) */
			bool active_btn = (p->input.buttons != 0U) ||
					  (p->input.lt > 20U) || (p->input.rt > 20U);
			if (active_btn) {
				draw_badge(109, y, "IN", true);
			} else {
				snprintf(line, sizeof(line), "%4u",
					 (unsigned)(p->input.report_cnt % 10000U));
				fb_draw_text(109, y + 1, line, true);
			}

			/* Active port dot */
			fb_fill_rect(149, y + 2, 5, 5, true);
		} else if (p->active) {
			fb_draw_text(27, y + 1, "CONNECTING...", true);
		} else {
			fb_draw_text(27, y + 1, "----  ---%", true);
		}
	}

	/* Footer bar: show swap/mode toast for 2.5 s, else USB status + combo hint */
	fb_hline(0, 55, DISP_W, true);
	if (st->toast_msg[0] != '\0' && k_uptime_get() < st->toast_until_ms) {
		fb_fill_rect(0, 56, DISP_W, 12, true);
		fb_draw_text(4, 58, st->toast_msg, false);
	} else {
		if (st->usb_ready) {
			snprintf(line, sizeof(line), "USB:%uP", (unsigned)st->connected_count);
		} else {
			snprintf(line, sizeof(line), "USB:WAIT");
		}
		fb_draw_text(3, 58, line, true);
		fb_draw_text(58, 58, "BK+LB+RB+D:SWAP", true);
	}
}

static void render_status(const struct bridge_status *st)
{
	char line[32];

	/* Show 4-port overview whenever in 4P mode or 2+ controllers are active */
	if (st->usb_mode == BRIDGE_USB_MODE_4P_RECEIVER || st->active_count >= 2U) {
		render_multi_port(st);
		return;
	}

	const struct bridge_port_status *p = &st->ports[st->primary_port];

	fb_clear(true);

	/* Inverted dark header bar (y = 0..10) */
	fb_fill_rect(0, 0, DISP_W, 11, true);
	fb_draw_text(3, 2, header_for_pid(p->pid, st->ble_status), false);

	if (p->battery_pct <= 100U) {
		snprintf(line, sizeof(line), "BAT:%3u%%", p->battery_pct);
	} else {
		snprintf(line, sizeof(line), "BAT:--%%");
	}
	fb_draw_text(108, 2, line, false);

	if (st->ble_status == BRIDGE_BLE_CONNECTED) {
		uint8_t b0 = (uint8_t)(p->input.buttons & 0xFFU);
		uint8_t b1 = (uint8_t)(p->input.buttons >> 8);
		bool l3 = (b0 & 0x40) != 0;
		bool r3 = (b0 & 0x80) != 0;

		/* Connected live input visualizer: sticks + triggers */
		draw_stick(3, 15, 26, p->input.lx, p->input.ly, l3);
		draw_stick(32, 15, 26, p->input.rx, p->input.ry, r3);
		draw_trigger_bar(61, 15, 7, 26, p->input.lt);
		draw_trigger_bar(70, 15, 7, 26, p->input.rt);

		draw_badge(9, 43, "L3", l3);
		draw_badge(38, 43, "R3", r3);
		fb_draw_text(62, 44, "L", true);
		fb_draw_text(71, 44, "R", true);

		/* Row 1: Face buttons & bumpers (A B X Y LB RB) */
		draw_badge(82,  15, "A",  (b1 & 0x10) != 0);
		draw_badge(92,  15, "B",  (b1 & 0x20) != 0);
		draw_badge(102, 15, "X",  (b1 & 0x40) != 0);
		draw_badge(112, 15, "Y",  (b1 & 0x80) != 0);
		draw_badge(124, 15, "LB", (b1 & 0x01) != 0);
		draw_badge(141, 15, "RB", (b1 & 0x02) != 0);

		/* Row 2: System buttons & stick clicks (BK GD ST L3 R3) */
		draw_badge(82,  27, "BK", (b0 & 0x20) != 0);
		draw_badge(98,  27, "GD", (b1 & 0x04) != 0);
		draw_badge(114, 27, "ST", (b0 & 0x10) != 0);
		draw_badge(130, 27, "L3", l3);
		draw_badge(145, 27, "R3", r3);

		/* Row 3: D-Pad (U D L R) + live packet counter */
		fb_draw_text(82, 40, "D:", true);
		draw_badge(95,  39, "U", (b0 & 0x01) != 0);
		draw_badge(105, 39, "D", (b0 & 0x02) != 0);
		draw_badge(115, 39, "L", (b0 & 0x04) != 0);
		draw_badge(125, 39, "R", (b0 & 0x08) != 0);
		snprintf(line, sizeof(line), "%3u", (unsigned)(p->input.report_cnt % 1000U));
		fb_draw_text(138, 40, line, true);
	} else {
		/* Scanning / Connecting / Discovering status */
		const char *headline = "IDLE";
		switch (st->ble_status) {
		case BRIDGE_BLE_SCANNING:
			headline = "BLE: SCANNING";
			break;
		case BRIDGE_BLE_CONNECTING:
			headline = "BLE: CONNECTING";
			break;
		case BRIDGE_BLE_DISCOVERING:
			headline = "BLE: HID SETUP";
			break;
		default:
			break;
		}
		fb_draw_text(4, 17, headline, true);
		fb_draw_text(4, 29, st->last_event, true);
		fb_draw_text(4, 41, "D4-GND 3S: CLEAR", true);
	}

	/* Footer bar */
	fb_hline(0, 55, DISP_W, true);
	if (st->toast_msg[0] != '\0' && k_uptime_get() < st->toast_until_ms) {
		fb_fill_rect(0, 56, DISP_W, 12, true);
		fb_draw_text(4, 58, st->toast_msg, false);
	} else {
		const char *usb_lbl = st->usb_ready ? "360 OK"
				    : (st->connected_count == 0U ? "IDLE" : "WAIT");
		snprintf(line, sizeof(line), "USB:%s", usb_lbl);
		fb_draw_text(4, 58, line, true);

		if (p->xinput_led >= 0x06 && p->xinput_led <= 0x09) {
			snprintf(line, sizeof(line), "P%u", (unsigned)(p->xinput_led - 0x05));
			fb_draw_text(74, 58, line, true);
		}

		if (st->ble_status == BRIDGE_BLE_CONNECTED) {
			snprintf(line, sizeof(line), "RSSI:%d", (int)p->rssi);
			fb_draw_text(102, 58, line, true);
		} else {
			fb_draw_text(98, 58, st->paired_exists ? "BOND:YES" : "BOND:NO", true);
		}
	}
}

int display_ui_init(void)
{
	g_disp = DEVICE_DT_GET_OR_NULL(DT_CHOSEN(zephyr_display));
	if (g_disp == NULL || !device_is_ready(g_disp)) {
		LOG_WRN("nice!view display device not ready");
		g_disp = NULL;
		return -ENODEV;
	}

	g_has_drawn = false;
	display_ui_refresh();
	LOG_INF("nice!view 160x68 display initialized");
	return 0;
}

void display_ui_refresh(void)
{
	if (g_disp == NULL) {
		return;
	}

	struct bridge_status st;
	bridge_state_get(&st);
	render_status(&st);

	if (g_has_drawn && memcmp(g_fb, g_prev_fb, sizeof(g_fb)) == 0) {
		return;
	}

	struct display_buffer_descriptor desc = {
		.buf_size = sizeof(g_fb),
		.width = DISP_W,
		.height = DISP_H,
		.pitch = DISP_W,
	};

	if (display_write(g_disp, 0, 0, &desc, g_fb) == 0) {
		memcpy(g_prev_fb, g_fb, sizeof(g_fb));
		g_has_drawn = true;
	}
}
