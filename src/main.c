#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "ble_central.h"
#include "bridge_state.h"
#include "display_ui.h"
#include "usb_xinput.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET_OR(DT_ALIAS(led0), gpios, {0});
static const struct gpio_dt_spec sw0 = GPIO_DT_SPEC_GET_OR(DT_ALIAS(sw0), gpios, {0});

static void update_led_pattern(const struct bridge_status *st, uint32_t tick_50ms)
{
	if (!gpio_is_ready_dt(&led0)) {
		return;
	}

	bool on = false;
	switch (st->ble_status) {
	case BRIDGE_BLE_SCANNING:
		/* Fast blink: 200ms on / 200ms off */
		on = ((tick_50ms / 4U) % 2U) == 0U;
		break;
	case BRIDGE_BLE_CONNECTING:
	case BRIDGE_BLE_DISCOVERING:
		/* Double-blink pattern */
		on = (tick_50ms % 12U) == 0U || (tick_50ms % 12U) == 2U;
		break;
	case BRIDGE_BLE_CONNECTED:
		/* Solid ON when USB ready, slow blink if waiting for USB */
		on = st->usb_ready ? true : (((tick_50ms / 10U) % 2U) == 0U);
		break;
	default:
		on = false;
		break;
	}

	gpio_pin_set_dt(&led0, on ? 1 : 0);
}

int main(void)
{
	int err;

	bridge_state_init();

	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
	}
	if (gpio_is_ready_dt(&sw0)) {
		gpio_pin_configure_dt(&sw0, GPIO_INPUT);
	}

	err = usb_xinput_init();
	if (err) {
		LOG_ERR("usb_xinput_init failed (%d)", err);
		bridge_state_set_event("USB init err");
	}

#if defined(CONFIG_BRIDGE_DISPLAY)
	(void)display_ui_init();
#endif

	/* Give USB CDC ACM a moment to enumerate when debug console is enabled */
#if defined(CONFIG_BRIDGE_USB_DEBUG_CONSOLE)
	k_msleep(800);
	LOG_INF("Xbox Nano BLE-to-XInput Bridge starting (debug console enabled)");
#endif

	err = ble_central_init();
	if (err) {
		LOG_ERR("ble_central_init failed (%d)", err);
		bridge_state_set_event("BLE init err");
	}

	uint32_t tick = 0;
	uint32_t btn_hold_ticks = 0;
	bool btn_cleared = false;

	while (true) {
		struct bridge_status st;
		bridge_state_get(&st);

		update_led_pattern(&st, tick);

		/* Optional D4->GND hold for 3 seconds clears BLE bonds */
		if (gpio_is_ready_dt(&sw0)) {
			if (gpio_pin_get_dt(&sw0) > 0) {
				btn_hold_ticks++;
				if (btn_hold_ticks >= 60U && !btn_cleared) { /* 60 * 50ms = 3s */
					btn_cleared = true;
					ble_central_clear_bonds();
				}
			} else {
				btn_hold_ticks = 0;
				btn_cleared = false;
			}
		}

#if defined(CONFIG_BRIDGE_DISPLAY)
		/* Refresh display at up to 10 Hz (skipped internally if unchanged) */
		if ((tick % 2U) == 0U) {
			display_ui_refresh();
		}
#endif

		tick++;
		k_msleep(50);
	}

	return 0;
}
