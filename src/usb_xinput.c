#include "usb_xinput.h"

#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>

#include "ble_central.h"
#include "bridge_state.h"

LOG_MODULE_REGISTER(usb_xinput, LOG_LEVEL_INF);

/* Microsoft Wired Xbox 360 Controller (045E:028E)
 * Exposes 0..4 dynamic FF/5D/01 interfaces — one per connected BLE controller.
 * Supported natively per-interface on macOS & iPadOS (XboxGamepad.dext),
 * Windows (usbccgp + xusb22), Linux / SteamOS / Raspberry Pi / MiSTer (xpad).
 */
#define XBOX360_VID            0x045EU
#define XBOX360_PID_WIRED      0x028EU
#define XBOX360_BCD_WIRED      0x0114U

#define XINPUT_IFACE_CLASS     0xFFU
#define XINPUT_IFACE_SUBCLASS  0x5DU
#define XINPUT_PROTO_WIRED     0x01U

#define XINPUT_EP_MPS          32U
#define XINPUT_IN_INTERVAL     4U  /* 4 ms (250 Hz) */
#define XINPUT_OUT_INTERVAL    8U

#define XINPUT_STATE_ENABLED   0
#define XINPUT_STATE_IN_BUSY   1
#define XINPUT_STATE_OUT_BUSY  2

#define USB_DOWNGRADE_DEBOUNCE_MS 2000

struct xinput_vendor_desc {
	uint8_t bLength;
	uint8_t bDescriptorType;
	uint8_t reserved0[4];
	uint8_t bEndpointAddressIn;
	uint8_t bMaxDataSizeIn;
	uint8_t reserved1[5];
	uint8_t bEndpointAddressOut;
	uint8_t bMaxDataSizeOut;
	uint8_t reserved2[2];
} __packed;

struct xinput_desc {
	struct usb_if_descriptor if0;
	struct xinput_vendor_desc vendor;
	struct usb_ep_descriptor ep_in;
	struct usb_ep_descriptor ep_out;
	struct usb_desc_header nil_desc;
};

struct xinput_iface_ctx {
	uint8_t iface_idx;
	struct xinput_desc *desc;
	const struct usb_desc_header **fs_desc;
	struct usbd_class_data *c_data;
	struct k_work_delayable init_kick_work;
	atomic_t state;
	struct k_spinlock lock;
	uint8_t latest_report[XINPUT_REPORT_SIZE];
	bool dirty;
};

/* Shared pool for IN + OUT interrupt transfers across up to 4 interfaces */
UDC_BUF_POOL_DEFINE(xinput_ep_pool, 32, XINPUT_EP_MPS,
		    sizeof(struct udc_buf_info), NULL);

/* Logical port <-> USB interface mapping (ascending occupied ports P1..P4,
 * automatically calibrated by host XInput Player LED assignments when present)
 */
static struct k_spinlock g_map_lock;
static bool g_port_connected[BRIDGE_MAX_PORTS];
static int8_t g_port_to_iface[BRIDGE_MAX_PORTS] = { -1, -1, -1, -1 };
static int8_t g_iface_to_port[BRIDGE_MAX_PORTS] = { -1, -1, -1, -1 };
static int8_t g_iface_host_player[BRIDGE_MAX_PORTS] = { -1, -1, -1, -1 };
static uint8_t g_port_reports[BRIDGE_MAX_PORTS][XINPUT_REPORT_SIZE];

static uint8_t rebuild_port_map_locked(void);

static struct k_mutex g_usb_lock;
static struct k_work_delayable g_reconfig_work;
static bool g_usb_started;
static uint8_t g_active_ifaces;
static uint8_t g_desired_ifaces;
static int g_forced_ifaces = -1; /* -1 = auto (matches connected count) */

static uint8_t xinput_get_in_ep(struct xinput_iface_ctx *ctx)
{
	return ctx->desc->ep_in.bEndpointAddress;
}

static uint8_t xinput_get_out_ep(struct xinput_iface_ctx *ctx)
{
	return ctx->desc->ep_out.bEndpointAddress;
}

static int xinput_arm_out(struct usbd_class_data *const c_data)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);

	if (!atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		return -EACCES;
	}
	if (atomic_test_and_set_bit(&ctx->state, XINPUT_STATE_OUT_BUSY)) {
		return 0;
	}

	struct net_buf *buf = usbd_ep_buf_alloc(c_data, xinput_get_out_ep(ctx),
						XINPUT_EP_MPS);
	if (buf == NULL) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
		return -ENOMEM;
	}

	int err = usbd_ep_enqueue(c_data, buf);
	if (err != 0) {
		net_buf_unref(buf);
		atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
	}
	return err;
}

static int xinput_kick_in(struct usbd_class_data *const c_data)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);

	if (!atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		return -EACCES;
	}
	if (atomic_test_and_set_bit(&ctx->state, XINPUT_STATE_IN_BUSY)) {
		return 0;
	}

	uint8_t snap[XINPUT_REPORT_SIZE];
	k_spinlock_key_t key = k_spin_lock(&ctx->lock);
	memcpy(snap, ctx->latest_report, sizeof(snap));
	ctx->dirty = false;
	k_spin_unlock(&ctx->lock, key);

	struct net_buf *buf = usbd_ep_buf_alloc(c_data, xinput_get_in_ep(ctx),
						XINPUT_REPORT_SIZE);
	if (buf == NULL) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
		return -ENOMEM;
	}
	net_buf_add_mem(buf, snap, sizeof(snap));

	int err = usbd_ep_enqueue(c_data, buf);
	if (err != 0) {
		net_buf_unref(buf);
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
	}
	return err;
}

static int8_t xinput_led_to_player(uint8_t led)
{
	switch (led) {
	case 0x02U:
	case 0x06U:
		return 0;
	case 0x03U:
	case 0x07U:
		return 1;
	case 0x04U:
	case 0x08U:
		return 2;
	case 0x05U:
	case 0x09U:
		return 3;
	default:
		return -1;
	}
}

static void xinput_init_kick_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct xinput_iface_ctx *ctx =
		CONTAINER_OF(dwork, struct xinput_iface_ctx, init_kick_work);

	if (ctx->c_data != NULL && atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		(void)xinput_kick_in(ctx->c_data);
	}
}

static void xinput_handle_out(uint8_t iface_idx, const uint8_t *data, size_t len)
{
	if (len < 3U) {
		return;
	}

	if (data[0] == 0x01U && data[1] == 0x03U) {
		int8_t hp = xinput_led_to_player(data[2]);
		int8_t port;

		k_spinlock_key_t key = k_spin_lock(&g_map_lock);
		if (hp >= 0 && g_iface_host_player[iface_idx] != hp) {
			g_iface_host_player[iface_idx] = hp;
			(void)rebuild_port_map_locked();
		}
		port = g_iface_to_port[iface_idx];
		k_spin_unlock(&g_map_lock, key);

		if (port >= 0 && port < (int8_t)BRIDGE_MAX_PORTS) {
			bridge_state_port_set_xinput_led((uint8_t)port, data[2]);
		}
		return;
	}

	int8_t port;
	k_spinlock_key_t key = k_spin_lock(&g_map_lock);
	port = g_iface_to_port[iface_idx];
	k_spin_unlock(&g_map_lock, key);

	if (port < 0 || port >= (int8_t)BRIDGE_MAX_PORTS) {
		return;
	}

	if (data[0] == 0x00U && data[1] == 0x08U && len >= 5U) {
		ble_central_set_port_rumble((uint8_t)port, data[3], data[4]);
	}
}

static int xinput_request(struct usbd_class_data *const c_data,
			  struct net_buf *buf, int err)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	uint8_t ep = bi->ep;

	if (USB_EP_DIR_IS_IN(ep)) {
		net_buf_unref(buf);
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);

		if (err == 0 && atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
			bool need_more;
			k_spinlock_key_t key = k_spin_lock(&ctx->lock);
			need_more = ctx->dirty;
			k_spin_unlock(&ctx->lock, key);
			if (need_more) {
				(void)xinput_kick_in(c_data);
			}
		}
		return 0;
	}

	if (err == 0 && buf->len > 0) {
		xinput_handle_out(ctx->iface_idx, buf->data, buf->len);
	}
	net_buf_unref(buf);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);

	if (err == 0 && atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		(void)xinput_arm_out(c_data);
	}
	return 0;
}

static void xinput_enable(struct usbd_class_data *const c_data)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);

	atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
	atomic_set_bit(&ctx->state, XINPUT_STATE_ENABLED);
	bridge_state_set_usb_ready(true);

	/* Seed from the mapped logical port's current state */
	int8_t port;
	k_spinlock_key_t mkey = k_spin_lock(&g_map_lock);
	port = g_iface_to_port[ctx->iface_idx];
	uint8_t snap[XINPUT_REPORT_SIZE];
	if (port >= 0 && port < (int8_t)BRIDGE_MAX_PORTS) {
		memcpy(snap, g_port_reports[port], sizeof(snap));
	} else {
		nano_hid_neutral_xinput(snap);
	}
	k_spin_unlock(&g_map_lock, mkey);

	k_spinlock_key_t key = k_spin_lock(&ctx->lock);
	memcpy(ctx->latest_report, snap, sizeof(snap));
	ctx->dirty = true;
	k_spin_unlock(&ctx->lock, key);

	LOG_INF("USB XInput iface %u enabled (port P%d, IN=0x%02x OUT=0x%02x)",
		ctx->iface_idx, port >= 0 ? port + 1 : 0,
		xinput_get_in_ep(ctx), xinput_get_out_ep(ctx));
	(void)xinput_arm_out(c_data);
	if (g_active_ifaces >= 2U && ctx->iface_idx > 0U) {
		/* Stagger initial IN reports so first-arrival hosts preserve P1..P4 order */
		k_work_reschedule(&ctx->init_kick_work, K_MSEC((int32_t)ctx->iface_idx * 60));
	} else {
		(void)xinput_kick_in(c_data);
	}
}

static void xinput_disable(struct usbd_class_data *const c_data)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);

	k_work_cancel_delayable(&ctx->init_kick_work);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_ENABLED);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
	if (ctx->iface_idx == 0U) {
		bridge_state_set_usb_ready(false);
	}
}

static void *xinput_get_desc(struct usbd_class_data *const c_data,
			     const enum usbd_speed speed)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);
	ARG_UNUSED(speed);
	return ctx->fs_desc;
}

static int xinput_init(struct usbd_class_data *const c_data)
{
	struct xinput_iface_ctx *ctx = usbd_class_get_private(c_data);

	/* Sync Microsoft 0x21 vendor descriptor endpoint fields to assigned EPs */
	ctx->desc->vendor.bEndpointAddressIn = ctx->desc->ep_in.bEndpointAddress;
	ctx->desc->vendor.bEndpointAddressOut = ctx->desc->ep_out.bEndpointAddress;
	ctx->c_data = c_data;
	nano_hid_neutral_xinput(ctx->latest_report);
	return 0;
}

static struct usbd_class_api xinput_api = {
	.request = xinput_request,
	.enable = xinput_enable,
	.disable = xinput_disable,
	.get_desc = xinput_get_desc,
	.init = xinput_init,
};

#define DEFINE_XINPUT_IFACE(idx)                                                     \
	static struct xinput_desc xinput_desc_##idx = {                              \
		.if0 = {                                                             \
			.bLength = sizeof(struct usb_if_descriptor),                 \
			.bDescriptorType = USB_DESC_INTERFACE,                       \
			.bInterfaceNumber = 0,                                       \
			.bAlternateSetting = 0,                                      \
			.bNumEndpoints = 2,                                          \
			.bInterfaceClass = XINPUT_IFACE_CLASS,                       \
			.bInterfaceSubClass = XINPUT_IFACE_SUBCLASS,                 \
			.bInterfaceProtocol = XINPUT_PROTO_WIRED,                    \
			.iInterface = 0,                                             \
		},                                                                   \
		.vendor = {                                                          \
			.bLength = sizeof(struct xinput_vendor_desc),                \
			.bDescriptorType = 0x21,                                     \
			.reserved0 = { 0x10, 0x01, 0x01, 0x25 },                     \
			.bEndpointAddressIn = 0x81,                                  \
			.bMaxDataSizeIn = 0x14,                                      \
			.reserved1 = { 0x03, 0x03, 0x03, 0x04, 0x13 },               \
			.bEndpointAddressOut = 0x01,                                 \
			.bMaxDataSizeOut = 0x08,                                     \
			.reserved2 = { 0x03, 0x03 },                                 \
		},                                                                   \
		.ep_in = {                                                           \
			.bLength = sizeof(struct usb_ep_descriptor),                 \
			.bDescriptorType = USB_DESC_ENDPOINT,                        \
			.bEndpointAddress = 0x81,                                    \
			.bmAttributes = USB_EP_TYPE_INTERRUPT,                       \
			.wMaxPacketSize = sys_cpu_to_le16(XINPUT_EP_MPS),            \
			.bInterval = XINPUT_IN_INTERVAL,                             \
		},                                                                   \
		.ep_out = {                                                          \
			.bLength = sizeof(struct usb_ep_descriptor),                 \
			.bDescriptorType = USB_DESC_ENDPOINT,                        \
			.bEndpointAddress = 0x01,                                    \
			.bmAttributes = USB_EP_TYPE_INTERRUPT,                       \
			.wMaxPacketSize = sys_cpu_to_le16(XINPUT_EP_MPS),            \
			.bInterval = XINPUT_OUT_INTERVAL,                            \
		},                                                                   \
		.nil_desc = { .bLength = 0, .bDescriptorType = 0 },                  \
	};                                                                           \
	static const struct usb_desc_header *xinput_fs_desc_##idx[] = {              \
		(struct usb_desc_header *)&xinput_desc_##idx.if0,                    \
		(struct usb_desc_header *)&xinput_desc_##idx.vendor,                 \
		(struct usb_desc_header *)&xinput_desc_##idx.ep_in,                  \
		(struct usb_desc_header *)&xinput_desc_##idx.ep_out,                 \
		(struct usb_desc_header *)&xinput_desc_##idx.nil_desc,               \
	};                                                                           \
	static struct xinput_iface_ctx xinput_ctx_##idx = {                          \
		.iface_idx = idx,                                                    \
		.desc = &xinput_desc_##idx,                                          \
		.fs_desc = xinput_fs_desc_##idx,                                     \
	};                                                                           \
	USBD_DEFINE_CLASS(xinput_##idx, &xinput_api, &xinput_ctx_##idx, NULL)

DEFINE_XINPUT_IFACE(0);
DEFINE_XINPUT_IFACE(1);
DEFINE_XINPUT_IFACE(2);
DEFINE_XINPUT_IFACE(3);

static struct xinput_iface_ctx *const g_iface_ctxs[BRIDGE_MAX_PORTS] = {
	&xinput_ctx_0, &xinput_ctx_1, &xinput_ctx_2, &xinput_ctx_3,
};

static const char *const g_iface_names[BRIDGE_MAX_PORTS] = {
	"xinput_0", "xinput_1", "xinput_2", "xinput_3",
};

/* ==================== Single Dynamic USBD Context (045E:028E) ==================== */

USBD_DEVICE_DEFINE(bridge_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   XBOX360_VID, XBOX360_PID_WIRED);

USBD_DESC_LANG_DEFINE(bridge_lang);
USBD_DESC_MANUFACTURER_DEFINE(bridge_mfr, "Microsoft Corporation");
USBD_DESC_PRODUCT_DEFINE(bridge_prod, "Controller");
USBD_DESC_CONFIG_DEFINE(bridge_cfg_desc, "XInput Bridge");
USBD_CONFIGURATION_DEFINE(bridge_fs_cfg, 0, 250, &bridge_cfg_desc);
#if defined(CONFIG_HWINFO)
USBD_DESC_SERIAL_NUMBER_DEFINE(bridge_sn);
#endif

static void bridge_usbd_msg_cb(struct usbd_context *const ctx,
			       const struct usbd_msg *msg)
{
	ARG_UNUSED(ctx);

	switch (msg->type) {
	case USBD_MSG_CONFIGURATION:
		LOG_INF("USB host configured (ifaces=%u)", g_active_ifaces);
		break;
	case USBD_MSG_RESET:
		LOG_DBG("USB bus reset");
		break;
	default:
		break;
	}
}

/* Recomputes logical port -> USB interface map.
 * Active interfaces are sorted by host-assigned XInput LED player index
 * (if the host sent player LED commands) with interface index as tiebreaker,
 * so our P1..P4 always match the host's Player 1..4 order.
 * Caller holds g_map_lock.
 */
static uint8_t rebuild_port_map_locked(void)
{
	for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
		g_port_to_iface[i] = -1;
		g_iface_to_port[i] = -1;
	}

	uint8_t connected_ports[BRIDGE_MAX_PORTS];
	uint8_t n = 0U;
	for (uint8_t p = 0; p < BRIDGE_MAX_PORTS; p++) {
		if (g_port_connected[p]) {
			connected_ports[n++] = p;
		}
	}

	uint8_t target = n;
	if (g_forced_ifaces >= 0) {
		target = (uint8_t)g_forced_ifaces;
		if (target > BRIDGE_MAX_PORTS) {
			target = BRIDGE_MAX_PORTS;
		}
	}

	/* Sort active interfaces 0..target-1 by (host_player >= 0 ? host_player : 4 + idx) */
	uint8_t order[BRIDGE_MAX_PORTS] = { 0, 1, 2, 3 };
	for (uint8_t i = 0; i < target; i++) {
		for (uint8_t j = i + 1U; j < target; j++) {
			uint8_t a = order[i];
			uint8_t b = order[j];
			int ka = (g_iface_host_player[a] >= 0) ? g_iface_host_player[a] : (4 + a);
			int kb = (g_iface_host_player[b] >= 0) ? g_iface_host_player[b] : (4 + b);
			if (kb < ka) {
				order[i] = b;
				order[j] = a;
			}
		}
	}

	uint8_t assign = (n < target) ? n : target;
	for (uint8_t i = 0; i < assign; i++) {
		uint8_t iface = order[i];
		uint8_t port = connected_ports[i];
		g_port_to_iface[port] = (int8_t)iface;
		g_iface_to_port[iface] = (int8_t)port;
	}

	if (g_forced_ifaces >= 0) {
		/* Allow synthetic test pulses on unmapped forced interfaces */
		for (uint8_t i = 0; i < target; i++) {
			if (g_iface_to_port[i] < 0 && g_port_to_iface[i] < 0) {
				g_iface_to_port[i] = (int8_t)i;
				g_port_to_iface[i] = (int8_t)i;
			}
		}
	}

	return target;
}

static void reset_iface_descriptors(uint8_t idx)
{
	struct xinput_desc *d = g_iface_ctxs[idx]->desc;

	d->if0.bInterfaceNumber = 0;
	d->ep_in.bEndpointAddress = 0x81;
	d->ep_out.bEndpointAddress = 0x01;
	d->vendor.bEndpointAddressIn = 0x81;
	d->vendor.bEndpointAddressOut = 0x01;
	atomic_clear(&g_iface_ctxs[idx]->state);
}

static int apply_usb_ifaces_locked(uint8_t target_ifaces)
{
	if (target_ifaces > BRIDGE_MAX_PORTS) {
		target_ifaces = BRIDGE_MAX_PORTS;
	}

	if (g_usb_started) {
		(void)usbd_disable(&bridge_usbd);
		(void)usbd_shutdown(&bridge_usbd);
		g_usb_started = false;
		bridge_state_set_usb_ready(false);
		for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
			atomic_clear(&g_iface_ctxs[i]->state);
		}
		/* Let the host detect clean USB disconnect before re-enumeration */
		k_msleep(250);
	}

	g_active_ifaces = target_ifaces;
	{
		k_spinlock_key_t mkey = k_spin_lock(&g_map_lock);
		for (uint8_t i = 0; i < BRIDGE_MAX_PORTS; i++) {
			g_iface_host_player[i] = -1;
		}
		(void)rebuild_port_map_locked();
		k_spin_unlock(&g_map_lock, mkey);
	}
	bridge_state_set_usb_mode(target_ifaces >= 2U
				  ? BRIDGE_USB_MODE_4P_RECEIVER
				  : BRIDGE_USB_MODE_1P_WIRED);

#if !defined(CONFIG_BRIDGE_USB_DEBUG_CONSOLE)
	/* Release build: when 0 controllers are connected, stay detached from USB
	 * so the host sees zero ghost controllers.
	 */
	if (target_ifaces == 0U) {
		LOG_INF("USB detached (0 controllers connected)");
		return 0;
	}
#endif

	struct usbd_context *ctx = &bridge_usbd;
	int err;

	/* Clear cached serial index before conditionally adding iSerialNumber:
	 * omitting iSerialNumber in multi-controller mode prevents Apple's
	 * GameController.framework from deduplicating separate interfaces by
	 * a shared USB SerialNumber string.
	 */
	if (ctx->fs_desc != NULL) {
		((struct usb_device_descriptor *)ctx->fs_desc)->iSerialNumber = 0;
	}

	err = usbd_add_descriptor(ctx, &bridge_lang);
	if (err != 0) { return err; }
	err = usbd_add_descriptor(ctx, &bridge_mfr);
	if (err != 0) { return err; }
	err = usbd_add_descriptor(ctx, &bridge_prod);
	if (err != 0) { return err; }
#if defined(CONFIG_HWINFO)
	if (target_ifaces <= 1U) {
		err = usbd_add_descriptor(ctx, &bridge_sn);
		if (err != 0) { return err; }
	}
#endif
	err = usbd_add_configuration(ctx, USBD_SPEED_FS, &bridge_fs_cfg);
	if (err != 0) { return err; }

	for (uint8_t i = 0; i < target_ifaces; i++) {
		reset_iface_descriptors(i);
		err = usbd_register_class(ctx, g_iface_names[i], USBD_SPEED_FS, 1);
		if (err != 0) {
			LOG_ERR("Failed to register %s (%d)", g_iface_names[i], err);
			return err;
		}
	}

#if defined(CONFIG_BRIDGE_USB_DEBUG_CONSOLE)
	err = usbd_register_class(ctx, "cdc_acm_0", USBD_SPEED_FS, 1);
	if (err != 0) { return err; }
	usbd_device_set_code_triple(ctx, USBD_SPEED_FS,
				    USB_BCC_MISCELLANEOUS, 0x02, 0x01);
#else
	if (target_ifaces == 1U) {
		/* Exact authentic single Wired Xbox 360 Controller class triple */
		usbd_device_set_code_triple(ctx, USBD_SPEED_FS, 0xFF, 0xFF, 0xFF);
	} else {
		/* Standard composite device: macOS/iPadOS/Windows/Linux bind
		 * each FF/5D/01 interface as an independent Xbox 360 gamepad.
		 */
		usbd_device_set_code_triple(ctx, USBD_SPEED_FS, 0x00, 0x00, 0x00);
	}
#endif
	usbd_device_set_bcd_device(ctx, XBOX360_BCD_WIRED);
	usbd_device_set_bcd_usb(ctx, USBD_SPEED_FS, 0x0200);
	usbd_self_powered(ctx, false);

	err = usbd_msg_register_cb(ctx, bridge_usbd_msg_cb);
	if (err != 0 && err != -EALREADY) { return err; }

	err = usbd_init(ctx);
	if (err != 0) { return err; }
	err = usbd_enable(ctx);
	if (err != 0) { return err; }

	g_usb_started = true;
	LOG_INF("USB enumerated 045E:028E with %u XInput interface(s)", target_ifaces);
	return 0;
}

static void reconfig_work_fn(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&g_usb_lock, K_FOREVER);
	uint8_t target = g_desired_ifaces;
	if (target != g_active_ifaces ||
	    (!g_usb_started && (target > 0U || IS_ENABLED(CONFIG_BRIDGE_USB_DEBUG_CONSOLE)))) {
		int err = apply_usb_ifaces_locked(target);
		if (err != 0) {
			LOG_ERR("USB reconfig to %u iface(s) failed (%d)", target, err);
		}
	}
	k_mutex_unlock(&g_usb_lock);
}

static void schedule_reconfig(uint8_t target, bool immediate)
{
	g_desired_ifaces = target;
	if (target == g_active_ifaces) {
		k_work_cancel_delayable(&g_reconfig_work);
		return;
	}

	if (immediate || target > g_active_ifaces) {
		k_work_reschedule(&g_reconfig_work, K_NO_WAIT);
	} else {
		k_work_reschedule(&g_reconfig_work, K_MSEC(USB_DOWNGRADE_DEBOUNCE_MS));
	}
}

/* ==================== Public API ==================== */

int usb_xinput_init(void)
{
	k_mutex_init(&g_usb_lock);
	k_work_init_delayable(&g_reconfig_work, reconfig_work_fn);

	for (uint8_t p = 0; p < BRIDGE_MAX_PORTS; p++) {
		nano_hid_neutral_xinput(g_port_reports[p]);
		k_work_init_delayable(&g_iface_ctxs[p]->init_kick_work,
				      xinput_init_kick_work_fn);
	}

	k_mutex_lock(&g_usb_lock, K_FOREVER);
	g_desired_ifaces = 0U;
	int err = apply_usb_ifaces_locked(0U);
	k_mutex_unlock(&g_usb_lock);
	return err;
}

void usb_xinput_request_mode(enum bridge_usb_mode mode)
{
	/* Legacy shim: auto-count handles interface scaling dynamically */
	ARG_UNUSED(mode);
}

enum bridge_usb_mode usb_xinput_get_mode(void)
{
	return (g_active_ifaces >= 2U)
	       ? BRIDGE_USB_MODE_4P_RECEIVER
	       : BRIDGE_USB_MODE_1P_WIRED;
}

uint8_t usb_xinput_get_active_ifaces(void)
{
	return g_active_ifaces;
}

void usb_xinput_force_ifaces(int count)
{
	k_spinlock_key_t key = k_spin_lock(&g_map_lock);
	g_forced_ifaces = (count < 0) ? -1 : (count > (int)BRIDGE_MAX_PORTS ? (int)BRIDGE_MAX_PORTS : count);
	uint8_t target = rebuild_port_map_locked();
	k_spin_unlock(&g_map_lock, key);

	schedule_reconfig(target, true);
}

void usb_xinput_set_port_connected(uint8_t port, bool connected)
{
	if (port >= BRIDGE_MAX_PORTS) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&g_map_lock);
	if (g_port_connected[port] == connected) {
		k_spin_unlock(&g_map_lock, key);
		return;
	}
	g_port_connected[port] = connected;
	if (!connected) {
		nano_hid_neutral_xinput(g_port_reports[port]);
	}
	uint8_t target = rebuild_port_map_locked();
	k_spin_unlock(&g_map_lock, key);

	schedule_reconfig(target, false);
}

void usb_xinput_swap_ports(uint8_t port_a, uint8_t port_b)
{
	if (port_a >= BRIDGE_MAX_PORTS || port_b >= BRIDGE_MAX_PORTS || port_a == port_b) {
		return;
	}

	uint8_t neutral[XINPUT_REPORT_SIZE];
	nano_hid_neutral_xinput(neutral);

	k_spinlock_key_t key = k_spin_lock(&g_map_lock);
	bool tmp = g_port_connected[port_a];
	g_port_connected[port_a] = g_port_connected[port_b];
	g_port_connected[port_b] = tmp;
	memcpy(g_port_reports[port_a], neutral, sizeof(neutral));
	memcpy(g_port_reports[port_b], neutral, sizeof(neutral));
	(void)rebuild_port_map_locked();
	int8_t if_a = g_port_to_iface[port_a];
	int8_t if_b = g_port_to_iface[port_b];
	k_spin_unlock(&g_map_lock, key);

	/* Flush neutral on both affected interfaces immediately — zero USB drop */
	if (if_a >= 0 && if_a < (int8_t)BRIDGE_MAX_PORTS) {
		struct xinput_iface_ctx *ctx = g_iface_ctxs[if_a];
		k_spinlock_key_t ikey = k_spin_lock(&ctx->lock);
		memcpy(ctx->latest_report, neutral, sizeof(neutral));
		ctx->dirty = true;
		k_spin_unlock(&ctx->lock, ikey);
		if (ctx->c_data != NULL) {
			(void)xinput_kick_in(ctx->c_data);
		}
	}
	if (if_b >= 0 && if_b < (int8_t)BRIDGE_MAX_PORTS) {
		struct xinput_iface_ctx *ctx = g_iface_ctxs[if_b];
		k_spinlock_key_t ikey = k_spin_lock(&ctx->lock);
		memcpy(ctx->latest_report, neutral, sizeof(neutral));
		ctx->dirty = true;
		k_spin_unlock(&ctx->lock, ikey);
		if (ctx->c_data != NULL) {
			(void)xinput_kick_in(ctx->c_data);
		}
	}
}

void usb_xinput_set_port_battery(uint8_t port, uint8_t pct)
{
	/* Wired Xbox 360 interfaces do not carry wireless battery packets */
	ARG_UNUSED(port);
	ARG_UNUSED(pct);
}

int usb_xinput_send_report(uint8_t port, const uint8_t report[XINPUT_REPORT_SIZE])
{
	if (port >= BRIDGE_MAX_PORTS || report == NULL) {
		return -EINVAL;
	}

	int8_t iface;
	k_spinlock_key_t mkey = k_spin_lock(&g_map_lock);
	memcpy(g_port_reports[port], report, XINPUT_REPORT_SIZE);
	iface = g_port_to_iface[port];
	k_spin_unlock(&g_map_lock, mkey);

	if (iface < 0 || iface >= (int8_t)BRIDGE_MAX_PORTS) {
		return -ENODEV;
	}

	struct xinput_iface_ctx *ctx = g_iface_ctxs[iface];
	if (ctx->c_data == NULL) {
		return -ENODEV;
	}

	k_spinlock_key_t ikey = k_spin_lock(&ctx->lock);
	memcpy(ctx->latest_report, report, XINPUT_REPORT_SIZE);
	ctx->dirty = true;
	k_spin_unlock(&ctx->lock, ikey);

	return xinput_kick_in(ctx->c_data);
}

bool usb_xinput_is_ready(void)
{
	for (uint8_t i = 0; i < g_active_ifaces && i < BRIDGE_MAX_PORTS; i++) {
		if (atomic_test_bit(&g_iface_ctxs[i]->state, XINPUT_STATE_ENABLED)) {
			return true;
		}
	}
	return false;
}
