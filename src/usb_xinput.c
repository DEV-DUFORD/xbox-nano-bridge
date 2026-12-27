#include "usb_xinput.h"

#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>

#include "ble_central.h"
#include "bridge_state.h"

LOG_MODULE_REGISTER(usb_xinput, LOG_LEVEL_INF);

/* Microsoft Wired Xbox 360 Controller identifiers */
#define XBOX360_VID            0x045EU
#define XBOX360_PID            0x028EU
#define XBOX360_BCD_DEVICE     0x0114U

#define XINPUT_IFACE_CLASS     0xFFU
#define XINPUT_IFACE_SUBCLASS  0x5DU
#define XINPUT_IFACE_PROTOCOL  0x01U

#define XINPUT_EP_MPS          32U
#define XINPUT_IN_INTERVAL     4U  /* 4 ms (250 Hz), standard wired Xbox 360 */
#define XINPUT_OUT_INTERVAL    8U

#define XINPUT_STATE_ENABLED   0
#define XINPUT_STATE_IN_BUSY   1
#define XINPUT_STATE_OUT_BUSY  2

/* Standard 17-byte Xbox 360 XInput vendor descriptor (type 0x21) */
struct xinput_vendor_descriptor {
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

struct xinput_desc_set {
	struct usb_if_descriptor if0;
	struct xinput_vendor_descriptor vendor;
	struct usb_ep_descriptor in_ep;
	struct usb_ep_descriptor out_ep;
	struct usb_desc_header nil_desc;
};

struct xinput_ctx {
	struct xinput_desc_set *desc;
	const struct usb_desc_header **fs_desc;
	atomic_t state;
	struct k_spinlock lock;
	uint8_t latest_report[XINPUT_REPORT_SIZE];
	bool dirty;
};

static struct xinput_desc_set xinput_desc = {
	.if0 = {
		.bLength = sizeof(struct usb_if_descriptor),
		.bDescriptorType = USB_DESC_INTERFACE,
		.bInterfaceNumber = 0,
		.bAlternateSetting = 0,
		.bNumEndpoints = 2,
		.bInterfaceClass = XINPUT_IFACE_CLASS,
		.bInterfaceSubClass = XINPUT_IFACE_SUBCLASS,
		.bInterfaceProtocol = XINPUT_IFACE_PROTOCOL,
		.iInterface = 0,
	},
	.vendor = {
		.bLength = sizeof(struct xinput_vendor_descriptor),
		.bDescriptorType = 0x21,
		.reserved0 = { 0x10, 0x01, 0x01, 0x25 },
		.bEndpointAddressIn = 0x81,
		.bMaxDataSizeIn = 0x14,
		.reserved1 = { 0x03, 0x03, 0x03, 0x04, 0x13 },
		.bEndpointAddressOut = 0x01,
		.bMaxDataSizeOut = 0x08,
		.reserved2 = { 0x03, 0x03 },
	},
	.in_ep = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x81,
		.bmAttributes = USB_EP_TYPE_INTERRUPT,
		.wMaxPacketSize = sys_cpu_to_le16(XINPUT_EP_MPS),
		.bInterval = XINPUT_IN_INTERVAL,
	},
	.out_ep = {
		.bLength = sizeof(struct usb_ep_descriptor),
		.bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x01,
		.bmAttributes = USB_EP_TYPE_INTERRUPT,
		.wMaxPacketSize = sys_cpu_to_le16(XINPUT_EP_MPS),
		.bInterval = XINPUT_OUT_INTERVAL,
	},
	.nil_desc = {
		.bLength = 0,
		.bDescriptorType = 0,
	},
};

static const struct usb_desc_header *xinput_fs_desc[] = {
	(struct usb_desc_header *)&xinput_desc.if0,
	(struct usb_desc_header *)&xinput_desc.vendor,
	(struct usb_desc_header *)&xinput_desc.in_ep,
	(struct usb_desc_header *)&xinput_desc.out_ep,
	(struct usb_desc_header *)&xinput_desc.nil_desc,
};

static struct xinput_ctx xinput_data = {
	.desc = &xinput_desc,
	.fs_desc = xinput_fs_desc,
};

static struct usbd_class_data *g_xinput_class;

static int xinput_submit_out(struct usbd_class_data *c_data)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);
	struct net_buf *buf;
	int err;

	if (!atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		return -EPERM;
	}
	if (atomic_test_and_set_bit(&ctx->state, XINPUT_STATE_OUT_BUSY)) {
		return 0;
	}

	buf = usbd_ep_buf_alloc(c_data, ctx->desc->out_ep.bEndpointAddress,
				XINPUT_EP_MPS);
	if (buf == NULL) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
		LOG_ERR("XInput OUT buf alloc failed");
		return -ENOMEM;
	}

	err = usbd_ep_enqueue(c_data, buf);
	if (err != 0) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
		net_buf_unref(buf);
		LOG_ERR("XInput OUT enqueue failed (%d)", err);
	}
	return err;
}

static int xinput_kick_in(struct usbd_class_data *c_data)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);
	uint8_t report[XINPUT_REPORT_SIZE];
	struct net_buf *buf;
	k_spinlock_key_t key;
	int err;

	if (!atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
		return -EAGAIN;
	}
	if (atomic_test_and_set_bit(&ctx->state, XINPUT_STATE_IN_BUSY)) {
		return 0;
	}

	key = k_spin_lock(&ctx->lock);
	memcpy(report, ctx->latest_report, XINPUT_REPORT_SIZE);
	ctx->dirty = false;
	k_spin_unlock(&ctx->lock, key);

	buf = usbd_ep_buf_alloc(c_data, ctx->desc->in_ep.bEndpointAddress,
				XINPUT_REPORT_SIZE);
	if (buf == NULL) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
		LOG_ERR("XInput IN buf alloc failed");
		return -ENOMEM;
	}

	net_buf_add_mem(buf, report, XINPUT_REPORT_SIZE);

	err = usbd_ep_enqueue(c_data, buf);
	if (err != 0) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
		net_buf_unref(buf);
		LOG_ERR("XInput IN enqueue failed (%d)", err);
	}
	return err;
}

static void handle_host_out_packet(const uint8_t *data, size_t len)
{
	if (len >= 3 && data[0] == 0x01 && data[1] == 0x03) {
		/* Host player LED pattern command (0x06..0x09 => P1..P4 solid) */
		LOG_INF("Host XInput LED cmd: 0x%02x", data[2]);
		bridge_state_set_xinput_led(data[2]);
	} else if (len >= 8 && data[0] == 0x00 && data[1] == 0x08) {
		/* Forward XInput rumble to BLE controller (skipped on motorless Xbox Nano) */
		LOG_DBG("Host XInput rumble: big=%u small=%u", data[3], data[4]);
		ble_central_set_rumble(data[3], data[4]);
	}
}

static int xinput_request_handler(struct usbd_class_data *const c_data,
				  struct net_buf *const buf, const int err)
{
	struct udc_buf_info *bi = (struct udc_buf_info *)net_buf_user_data(buf);
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);
	const uint8_t ep = bi->ep;

	if (ep == ctx->desc->out_ep.bEndpointAddress) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);
		if (err == 0 && buf->len > 0) {
			handle_host_out_packet(buf->data, buf->len);
		}
		net_buf_unref(buf);
		if (err == 0 && atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
			xinput_submit_out(c_data);
		}
		return 0;
	}

	if (ep == ctx->desc->in_ep.bEndpointAddress) {
		atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
		net_buf_unref(buf);

		if (err == 0 && atomic_test_bit(&ctx->state, XINPUT_STATE_ENABLED)) {
			k_spinlock_key_t key = k_spin_lock(&ctx->lock);
			bool has_pending = ctx->dirty;
			k_spin_unlock(&ctx->lock, key);
			if (has_pending) {
				xinput_kick_in(c_data);
			}
		}
		return 0;
	}

	net_buf_unref(buf);
	return 0;
}

static int xinput_control_to_host(struct usbd_class_data *c_data,
				  const struct usb_setup_packet *const setup,
				  struct net_buf *const buf)
{
	/*
	 * Some hosts (Linux xpad, Windows xusb, SDL) send vendor/class GET
	 * requests (e.g. bRequest 0x01, wValue 0x0100 for controller capabilities
	 * or wValue 0x0000 for serial). Returning the standard 20-byte wired
	 * Xbox 360 capabilities reply keeps strict hosts happy.
	 */
	if (setup->bRequest == 0x01 && setup->wValue == 0x0100) {
		static const uint8_t cap_reply[20] = {
			0x00, 0x14, 0xFF, 0xF7, 0xFF, 0xFF, 0xC0, 0xFF,
			0xC0, 0xFF, 0xC0, 0xFF, 0xC0, 0xFF, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00,
		};
		size_t n = MIN(sizeof(cap_reply), setup->wLength);
		net_buf_add_mem(buf, cap_reply, n);
		return 0;
	}

	if (setup->bRequest == 0x01 && setup->wValue == 0x0000) {
		static const uint8_t id_reply[4] = { 0x00, 0x00, 0x00, 0x00 };
		size_t n = MIN(sizeof(id_reply), setup->wLength);
		net_buf_add_mem(buf, id_reply, n);
		return 0;
	}

	errno = -ENOTSUP;
	return 0;
}

static void *xinput_get_desc(struct usbd_class_data *const c_data,
			     const enum usbd_speed speed)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);
	ARG_UNUSED(speed);
	return ctx->fs_desc;
}

static void xinput_enable(struct usbd_class_data *const c_data)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);

	/* Sync vendor descriptor endpoints with whatever UDC assigned */
	ctx->desc->vendor.bEndpointAddressIn = ctx->desc->in_ep.bEndpointAddress;
	ctx->desc->vendor.bEndpointAddressOut = ctx->desc->out_ep.bEndpointAddress;

	atomic_set_bit(&ctx->state, XINPUT_STATE_ENABLED);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);

	bridge_state_set_usb_ready(true);
	LOG_INF("XInput interface enabled (IN=0x%02x OUT=0x%02x)",
		ctx->desc->in_ep.bEndpointAddress,
		ctx->desc->out_ep.bEndpointAddress);

	xinput_submit_out(c_data);
	xinput_kick_in(c_data);
}

static void xinput_disable(struct usbd_class_data *const c_data)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);

	atomic_clear_bit(&ctx->state, XINPUT_STATE_ENABLED);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_IN_BUSY);
	atomic_clear_bit(&ctx->state, XINPUT_STATE_OUT_BUSY);

	bridge_state_set_usb_ready(false);
	LOG_INF("XInput interface disabled");
}

static int xinput_init(struct usbd_class_data *c_data)
{
	struct xinput_ctx *ctx = usbd_class_get_private(c_data);

	g_xinput_class = c_data;
	nano_hid_neutral_xinput(ctx->latest_report);
	ctx->dirty = true;

	/* Ensure the vendor descriptor advertises the assigned endpoint addresses */
	ctx->desc->vendor.bEndpointAddressIn = ctx->desc->in_ep.bEndpointAddress;
	ctx->desc->vendor.bEndpointAddressOut = ctx->desc->out_ep.bEndpointAddress;
	return 0;
}

static struct usbd_class_api xinput_api = {
	.control_to_host = xinput_control_to_host,
	.request = xinput_request_handler,
	.get_desc = xinput_get_desc,
	.enable = xinput_enable,
	.disable = xinput_disable,
	.init = xinput_init,
};

USBD_DEFINE_CLASS(xinput_0, &xinput_api, &xinput_data, NULL);

/* USB Device context & descriptors */
USBD_DEVICE_DEFINE(bridge_usbd,
		   DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)),
		   XBOX360_VID, XBOX360_PID);

USBD_DESC_LANG_DEFINE(bridge_lang);
USBD_DESC_MANUFACTURER_DEFINE(bridge_mfr, "Microsoft Corporation");
USBD_DESC_PRODUCT_DEFINE(bridge_product, "Controller");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(bridge_sn)));
USBD_DESC_CONFIG_DEFINE(bridge_cfg_desc, "Xbox 360 Controller");

USBD_CONFIGURATION_DEFINE(bridge_fs_config,
			  USB_SCD_REMOTE_WAKEUP,
			  250, /* 500 mA */
			  &bridge_cfg_desc);

static void bridge_usbd_msg_cb(struct usbd_context *const ctx,
			       const struct usbd_msg *const msg)
{
	ARG_UNUSED(ctx);
	switch (msg->type) {
	case USBD_MSG_CONFIGURATION:
		LOG_INF("USB configured");
		break;
	case USBD_MSG_RESET:
		LOG_INF("USB bus reset");
		break;
	case USBD_MSG_SUSPEND:
		LOG_INF("USB suspended");
		break;
	case USBD_MSG_RESUME:
		LOG_INF("USB resumed");
		break;
	default:
		break;
	}
}

int usb_xinput_init(void)
{
	int err;

	err = usbd_add_descriptor(&bridge_usbd, &bridge_lang);
	if (err) {
		return err;
	}
	err = usbd_add_descriptor(&bridge_usbd, &bridge_mfr);
	if (err) {
		return err;
	}
	err = usbd_add_descriptor(&bridge_usbd, &bridge_product);
	if (err) {
		return err;
	}
#if defined(CONFIG_HWINFO)
	err = usbd_add_descriptor(&bridge_usbd, &bridge_sn);
	if (err) {
		return err;
	}
#endif

	err = usbd_add_configuration(&bridge_usbd, USBD_SPEED_FS, &bridge_fs_config);
	if (err) {
		return err;
	}

	/* Register XInput FIRST so it always occupies Interface 0 */
	err = usbd_register_class(&bridge_usbd, "xinput_0", USBD_SPEED_FS, 1);
	if (err) {
		LOG_ERR("Failed to register xinput_0 (%d)", err);
		return err;
	}

#if defined(CONFIG_BRIDGE_USB_DEBUG_CONSOLE)
	err = usbd_register_class(&bridge_usbd, "cdc_acm_0", USBD_SPEED_FS, 1);
	if (err) {
		LOG_ERR("Failed to register cdc_acm_0 (%d)", err);
		return err;
	}
	/* Composite device with IAD (XInput + CDC ACM) */
	usbd_device_set_code_triple(&bridge_usbd, USBD_SPEED_FS,
				    USB_BCC_MISCELLANEOUS, 0x02, 0x01);
#else
	/* Pure wired Xbox 360 Controller device descriptor triple */
	usbd_device_set_code_triple(&bridge_usbd, USBD_SPEED_FS,
				    0xFF, 0xFF, 0xFF);
#endif

	usbd_device_set_bcd_device(&bridge_usbd, XBOX360_BCD_DEVICE);
	usbd_device_set_bcd_usb(&bridge_usbd, USBD_SPEED_FS, 0x0200);
	usbd_self_powered(&bridge_usbd, false);

	err = usbd_msg_register_cb(&bridge_usbd, bridge_usbd_msg_cb);
	if (err) {
		return err;
	}

	err = usbd_init(&bridge_usbd);
	if (err) {
		LOG_ERR("usbd_init failed (%d)", err);
		return err;
	}

	err = usbd_enable(&bridge_usbd);
	if (err) {
		LOG_ERR("usbd_enable failed (%d)", err);
		return err;
	}

	return 0;
}

int usb_xinput_send_report(const uint8_t report[XINPUT_REPORT_SIZE])
{
	k_spinlock_key_t key;

	if (g_xinput_class == NULL || report == NULL) {
		return -ENODEV;
	}

	key = k_spin_lock(&xinput_data.lock);
	memcpy(xinput_data.latest_report, report, XINPUT_REPORT_SIZE);
	xinput_data.dirty = true;
	k_spin_unlock(&xinput_data.lock, key);

	return xinput_kick_in(g_xinput_class);
}

bool usb_xinput_is_ready(void)
{
	return atomic_test_bit(&xinput_data.state, XINPUT_STATE_ENABLED);
}
