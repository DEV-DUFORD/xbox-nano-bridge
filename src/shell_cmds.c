#include <stdlib.h>
#include <string.h>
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

	shell_print(sh, "USB:     045E:028E %u iface(s) (%s)",
		    (unsigned)usb_xinput_get_active_ifaces(),
		    st.usb_ready ? "READY" : "IDLE");
	shell_print(sh, "BLE:     %s (%u/4 connected, bonded=%s, last='%s')",
		    ble_state_str(st.ble_status), st.connected_count,
		    st.paired_exists ? "yes" : "no", st.last_event);

	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		const struct bridge_port_status *p = &st.ports[i];
		if (!p->active) {
			shell_print(sh, "  P%u:    (empty)", i + 1U);
			continue;
		}
		shell_print(sh, "  P%u:    %s | %s [%s] %04X:%04X RSSI=%d BAT=%u%% LED=0x%02x PKT=%u BTN=0x%04x",
			    i + 1U, ble_state_str(p->ble_status),
			    p->peer_name[0] ? p->peer_name : "Xbox",
			    p->peer_addr[0] ? p->peer_addr : "-",
			    p->vid, p->pid, p->rssi,
			    p->battery_pct <= 100U ? p->battery_pct : 0U,
			    p->xinput_led, p->input.report_cnt, p->input.buttons);
	}
	return 0;
}

static int cmd_scan(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	ble_central_disconnect_all();
	ble_central_start_scan();
	shell_print(sh, "Disconnected all & restarted BLE scan...");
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

static int cmd_probe(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t port = 0U;
	if (argc >= 2) {
		int p = atoi(argv[1]);
		if (p >= 1 && p <= (int)BRIDGE_MAX_PORTS) {
			port = (uint8_t)(p - 1);
		}
	}
	int err = ble_central_probe_port(port);
	if (err) {
		shell_warn(sh, "Probe P%u failed (%d)", port + 1U, err);
		return err;
	}
	shell_print(sh, "Requested HID Report 0x01 read on P%u...", port + 1U);
	return 0;
}

static int cmd_swap(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_warn(sh, "Usage: bridge swap <1..4> <1..4>");
		return -EINVAL;
	}
	int a = atoi(argv[1]);
	int b = atoi(argv[2]);
	if (a < 1 || a > (int)BRIDGE_MAX_PORTS || b < 1 || b > (int)BRIDGE_MAX_PORTS) {
		shell_warn(sh, "Ports must be 1..4");
		return -EINVAL;
	}
	ble_central_swap_ports((uint8_t)(a - 1), (uint8_t)(b - 1));
	shell_print(sh, "Swapped P%d <-> P%d", a, b);
	return 0;
}

static int cmd_mode(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "USB active XInput interfaces: %u (045E:028E)",
			    (unsigned)usb_xinput_get_active_ifaces());
		return 0;
	}
	if (strcmp(argv[1], "auto") == 0) {
		usb_xinput_force_ifaces(-1);
		shell_print(sh, "USB interface count set to AUTO (matches connected pads)");
	} else if (argv[1][0] >= '0' && argv[1][0] <= '4' && argv[1][1] == '\0') {
		int n = argv[1][0] - '0';
		usb_xinput_force_ifaces(n);
		shell_print(sh, "Forcing USB 045E:028E to %d XInput interface(s)...", n);
	} else {
		shell_warn(sh, "Usage: bridge mode <0|1|2|3|4|auto>");
		return -EINVAL;
	}
	return 0;
}

static int cmd_test_pulse(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t port = 0U;
	if (argc >= 2) {
		int p = atoi(argv[1]);
		if (p >= 1 && p <= (int)BRIDGE_MAX_PORTS) {
			port = (uint8_t)(p - 1);
		}
	}

	if (!usb_xinput_is_ready()) {
		shell_warn(sh, "USB XInput interface is not enabled yet");
		return -EAGAIN;
	}

	uint8_t rep[XINPUT_REPORT_SIZE];
	nano_hid_neutral_xinput(rep);
	rep[3] = 0x10; /* A button pressed */
	usb_xinput_send_report(port, rep);
	shell_print(sh, "Sent synthetic XInput A-button press on P%u (250 ms)...", port + 1U);

	k_msleep(250);

	nano_hid_neutral_xinput(rep);
	usb_xinput_send_report(port, rep);
	shell_print(sh, "Released A button.");
	return 0;
}

static int cmd_bootloader(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "Rebooting into Adafruit UF2 bootloader (NICENANO)...");
	k_msleep(100);
	nrf_power_gpregret_set(NRF_POWER, 0, 0x57);
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_bridge,
	SHELL_CMD(status,     NULL, "Show USB mode and all 4 controller ports", cmd_status),
	SHELL_CMD(scan,       NULL, "Disconnect all and restart BLE scan", cmd_scan),
	SHELL_CMD(clear,      NULL, "Clear all saved BLE bonds and re-pair", cmd_clear),
	SHELL_CMD(probe,      NULL, "Read HID Report 0x01 on port [1..4]", cmd_probe),
	SHELL_CMD(swap,       NULL, "Swap ports: bridge swap <1..4> <1..4>", cmd_swap),
	SHELL_CMD(mode,       NULL, "Get/force USB iface count: bridge mode [0..4|auto]", cmd_mode),
	SHELL_CMD(test,       NULL, "Send 250ms synthetic A-button pulse on port [1..4]", cmd_test_pulse),
	SHELL_CMD(bootloader, NULL, "Reboot into UF2 bootloader (NICENANO drive)", cmd_bootloader),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(bridge, &sub_bridge, "Xbox BLE-to-XInput 4-port bridge controls", NULL);
