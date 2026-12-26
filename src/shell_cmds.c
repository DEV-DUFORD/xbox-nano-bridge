#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>

#include "ble_central.h"
#include "bridge_state.h"
#include "nano_hid.h"
#include "usb_xinput.h"

static const char *ble_state_str(enum bridge_ble_status st)
{
	switch (st) {
	case BRIDGE_BLE_IDLE:
		return "IDLE";
	case BRIDGE_BLE_SCANNING:
		return "SCANNING";
	case BRIDGE_BLE_CONNECTING:
		return "CONNECTING";
	case BRIDGE_BLE_DISCOVERING:
		return "DISCOVERING";
	case BRIDGE_BLE_CONNECTED:
		return "CONNECTED";
	default:
		return "UNKNOWN";
	}
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	struct bridge_status st;
	bridge_state_get(&st);

	shell_print(sh, "BLE:     %s (%s)", ble_state_str(st.ble_status), st.last_event);
	shell_print(sh, "Peer:    %s [%s] VID:PID=%04X:%04X RSSI=%d",
		    st.peer_name[0] ? st.peer_name : "(none)",
		    st.peer_addr[0] ? st.peer_addr : "-",
		    st.vid, st.pid, st.rssi);
	shell_print(sh, "Bonded:  %s", st.paired_exists ? "yes" : "no");
	shell_print(sh, "Battery: %s (%u)", st.battery_pct <= 100 ? "ok" : "unknown",
		    st.battery_pct);
	shell_print(sh, "USB 360: %s (LED cmd=0x%02x)",
		    st.usb_ready ? "READY" : "NOT READY", st.xinput_led);
	shell_print(sh, "Input:   LX=%d LY=%d RX=%d RY=%d LT=%u RT=%u BTN=0x%04x PKT=%u",
		    st.input.lx, st.input.ly, st.input.rx, st.input.ry,
		    st.input.lt, st.input.rt, st.input.buttons, st.input.report_cnt);
	return 0;
}

static int cmd_scan(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	ble_central_disconnect();
	ble_central_start_scan();
	shell_print(sh, "Scanning for Xbox Nano Controller...");
	return 0;
}

static int cmd_clear(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	ble_central_clear_bonds();
	shell_print(sh, "Cleared all BLE bonds; rescanning...");
	return 0;
}

static int cmd_test_pulse(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (!usb_xinput_is_ready()) {
		shell_warn(sh, "USB XInput interface is not enabled yet");
		return -EAGAIN;
	}

	uint8_t rep[XINPUT_REPORT_SIZE];
	nano_hid_neutral_xinput(rep);
	rep[3] = 0x10; /* A button pressed */
	usb_xinput_send_report(rep);
	shell_print(sh, "Sent synthetic XInput A-button press (250 ms)...");

	k_msleep(250);

	nano_hid_neutral_xinput(rep);
	usb_xinput_send_report(rep);
	shell_print(sh, "Released A button.");
	return 0;
}

static int cmd_probe(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	int err = ble_central_probe_report();
	if (err) {
		shell_warn(sh, "Probe failed (%d)", err);
		return err;
	}
	shell_print(sh, "Requested HID Report 0x01 read (check log)...");
	return 0;
}

static int cmd_bootloader(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "Rebooting into Adafruit UF2 bootloader (NICENANO)...");
	k_msleep(100);
	/* Adafruit nRF52 UF2 bootloader magic value in GPREGRET */
	nrf_power_gpregret_set(NRF_POWER, 0, 0x57);
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_bridge,
	SHELL_CMD(status,     NULL, "Show BLE, USB XInput, battery, and live input state", cmd_status),
	SHELL_CMD(scan,       NULL, "Disconnect and restart BLE scan", cmd_scan),
	SHELL_CMD(clear,      NULL, "Clear all saved BLE bonds and re-pair", cmd_clear),
	SHELL_CMD(probe,      NULL, "Read HID Report 0x01 on demand and dump hex", cmd_probe),
	SHELL_CMD(test,       NULL, "Send a 250ms synthetic XInput A-button pulse to host", cmd_test_pulse),
	SHELL_CMD(bootloader, NULL, "Reboot into UF2 bootloader (NICENANO drive)", cmd_bootloader),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(bridge, &sub_bridge, "Xbox Nano BLE-to-XInput bridge controls", NULL);
