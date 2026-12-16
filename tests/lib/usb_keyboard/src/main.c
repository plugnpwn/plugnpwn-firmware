/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The keyboard on Zephyr's virtual controller pair, with the test as the USB
 * host: it drives the virtual host controller through the controller interface
 * and has one transfer queued at a time, which it waits for. The virtual bus
 * has few packets, and a transfer that gets no reply uses them up, so no
 * transfer of the host is queued when the device leaves the bus or when the
 * host resets the bus. When a case fails with its transfer queued, the after
 * hook takes the transfer back and removes the keyboard.
 *
 * Each case presents the keyboard and removes it again. The cases run in the
 * order of their names, and the first ones rely on it: until case 3 no report
 * was ever sent, and until case 6 the host never set the LEDs. The listener of
 * output reports that the set-up sets before pnp_usb_keyboard_init() stays
 * until case 11 checks it and removes it, and the listener of changes that it
 * sets there stays until case 14 does.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/ztest.h>

#include <plugnpwn/usb_keyboard.h>

/* Every wait polls once per millisecond and sleeps in between. */
#define WAIT_MS(cond, ms) WAIT_FOR((cond), (ms) * USEC_PER_MSEC, k_msleep(1))

/* The size of the virtual device's control packets. */
#define CONTROL_MPS 64U

/* The address that the host gives the device after each bus reset. */
#define TEST_ADDRESS 4U

/* The keyboard's interrupt endpoints. */
#define EP_IN  0x81U
#define EP_OUT 0x01U

/* bmRequestType: direction, type and recipient. */
#define REQTYPE_DEVICE_IN       0x80U
#define REQTYPE_DEVICE_OUT      0x00U
#define REQTYPE_IFACE_IN        0x81U
#define REQTYPE_CLASS_IFACE_IN  0xA1U
#define REQTYPE_CLASS_IFACE_OUT 0x21U

/* The one language of the strings, English (United States), as wIndex. */
#define LANGID_EN_US 0x0409U

/* The wLength of a GET_DESCRIPTOR: the device sends no more than it has. */
#define DESC_REQUEST_LENGTH 255U

/* A GET_REPORT wLength longer than any report of the keyboard. */
#define LONG_REPORT_REQUEST_LENGTH 64U

/*
 * A GET_REPORT wLength beyond the device controller's whole buffer pool: a
 * reply sized by wLength, not by the report, cannot be allocated.
 */
#define OVERSIZED_REPORT_REQUEST_LENGTH (2U * CONFIG_UDC_BUF_POOL_SIZE)
BUILD_ASSERT(OVERSIZED_REPORT_REQUEST_LENGTH <= UINT16_MAX, "the wLength must fit in 16 bits");

/* The longest string descriptor: its header and two bytes per code unit. */
#define STRING_DESC_MAX (2U + (2U * PNP_USB_KEYBOARD_STR_MAX))

/* SET_IDLE duration, in units of 4 ms: 500 ms. */
#define IDLE_DURATION 125U

/* The ids of the two identities: test pairs of pid.codes, for private, in-house testing only. */
#define VID_A 0x1209U
#define PID_A 0x0001U
#define VID_B 0x1209U
#define PID_B 0x0002U

/* A string of an identity from an array of code units. */
#define STR_UNITS(array) {.chars = (array), .len = ARRAY_SIZE(array)}
/* A string of an identity from a UTF-16 literal, without its terminating NUL. */
#define STR_TEXT(array)  {.chars = (array), .len = ARRAY_SIZE(array) - 1U}

/* Units above 0x7E and below 0x20, at both edges, among printable ones. */
static const uint16_t manufacturer_a[] = {
	'T', 'e', 's', 't', ' ', 0x00E9U, 0x007FU, 0x20ACU, 0x001FU, 0x0000U, '~',
};
/* The same, but for a unit that becomes '?' as well. */
static const uint16_t manufacturer_a_alt[] = {
	'T', 'e', 's', 't', ' ', 0x00FCU, 0x007FU, 0x20ACU, 0x001FU, 0x0000U, '~',
};
static const char manufacturer_a_sent[] = "Test ?????~";

static const uint16_t product_a[] = u"Test keyboard 0123456789ABCDEFGH";
BUILD_ASSERT(ARRAY_SIZE(product_a) - 1U == PNP_USB_KEYBOARD_STR_MAX,
	     "the product string of A has the longest length");
static const uint16_t product_other[] = u"Test keyboard 0123456789ABCDEFGX";

static const uint16_t manufacturer_b[] = u"Second maker";
static const uint16_t product_b[] = u"Second keyboard";
static const uint16_t serial_b[] = u"B0002";

/* A: odd units in the manufacturer, the longest product, an empty serial number. */
static const struct pnp_usb_keyboard_identity identity_a = {
	.vid = VID_A,
	.pid = PID_A,
	.manufacturer = STR_UNITS(manufacturer_a),
	.product = STR_TEXT(product_a),
	.serial = {.chars = NULL, .len = 0U},
};

static const struct pnp_usb_keyboard_identity identity_b = {
	.vid = VID_B,
	.pid = PID_B,
	.manufacturer = STR_TEXT(manufacturer_b),
	.product = STR_TEXT(product_b),
	.serial = STR_TEXT(serial_b),
};

/* Left Shift and the key A. */
static const uint8_t report_press[PNP_USB_KEYBOARD_REPORT_SIZE] = {
	0x02U, 0x00U, 0x04U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
};
/* No key. */
static const uint8_t report_release[PNP_USB_KEYBOARD_REPORT_SIZE] = {0};
/* Key usages above 0x65, up to 0xE7: F13, International 1, Right GUI, and 0x65 itself. */
static const uint8_t report_high[PNP_USB_KEYBOARD_REPORT_SIZE] = {
	0x80U, 0x00U, 0x68U, 0x87U, 0xE7U, 0x65U, 0x00U, 0x00U,
};

/*
 * What the device must send for its configuration, as the host reads it: 41
 * bytes in all, one interface, value 1, no string, bus-powered, 200 mA; the
 * interface with two endpoints, HID, boot subclass, keyboard protocol, no
 * string; HID 1.11, no country, one report descriptor of 65 bytes; the two
 * interrupt endpoints, 8 bytes every 1 ms each.
 */
static const uint8_t expected_config[] = {
	0x09, 0x02, 0x29, 0x00, 0x01, 0x01, 0x00, 0x80, 0x64, /* Configuration */
	0x09, 0x04, 0x00, 0x00, 0x02, 0x03, 0x01, 0x01, 0x00, /* Interface 0 */
	0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x41, 0x00, /* HID */
	0x07, 0x05, 0x81, 0x03, 0x08, 0x00, 0x01,             /* Interrupt IN 0x81 */
	0x07, 0x05, 0x01, 0x03, 0x08, 0x00, 0x01,             /* Interrupt OUT 0x01 */
};

/* The boot keyboard's report descriptor with the key array up to 0xE7, in bytes. */
static const uint8_t expected_rdesc[] = {
	0x05, 0x01,       /* Usage Page (Generic Desktop) */
	0x09, 0x06,       /* Usage (Keyboard) */
	0xA1, 0x01,       /* Collection (Application) */
	0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
	0x19, 0xE0,       /*   Usage Minimum (Left Control) */
	0x29, 0xE7,       /*   Usage Maximum (Right GUI) */
	0x15, 0x00,       /*   Logical Minimum (0) */
	0x25, 0x01,       /*   Logical Maximum (1) */
	0x75, 0x01,       /*   Report Size (1) */
	0x95, 0x08,       /*   Report Count (8) */
	0x81, 0x02,       /*   Input (Data, Variable, Absolute) */
	0x75, 0x08,       /*   Report Size (8) */
	0x95, 0x01,       /*   Report Count (1) */
	0x81, 0x03,       /*   Input (Constant): the reserved byte */
	0x75, 0x01,       /*   Report Size (1) */
	0x95, 0x05,       /*   Report Count (5) */
	0x05, 0x08,       /*   Usage Page (LEDs) */
	0x19, 0x01,       /*   Usage Minimum (Num Lock) */
	0x29, 0x05,       /*   Usage Maximum (Kana) */
	0x91, 0x02,       /*   Output (Data, Variable, Absolute) */
	0x75, 0x03,       /*   Report Size (3) */
	0x95, 0x01,       /*   Report Count (1) */
	0x91, 0x03,       /*   Output (Constant) */
	0x75, 0x08,       /*   Report Size (8) */
	0x95, 0x06,       /*   Report Count (6) */
	0x15, 0x00,       /*   Logical Minimum (0) */
	0x26, 0xE7, 0x00, /*   Logical Maximum (0xE7), a 16-bit item */
	0x05, 0x07,       /*   Usage Page (Keyboard/Keypad) */
	0x19, 0x00,       /*   Usage Minimum (0) */
	0x2A, 0xE7, 0x00, /*   Usage Maximum (0xE7), a 16-bit item */
	0x81, 0x00,       /*   Input (Data, Array, Absolute) */
	0xC0,             /* End Collection */
};

static const struct device *const uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));

/* The host's view of the device. Its address changes only while no transfer for it is queued. */
static struct usb_device test_udev = {
	.dev_desc = {.bMaxPacketSize0 = CONTROL_MPS},
};

/* The configuration descriptor as the device sent it: the host's view of the endpoints. */
static uint8_t config_desc[64];

/* Given by the host controller's events. */
static K_SEM_DEFINE(host_connected, 0, 1);
static K_SEM_DEFINE(host_removed, 0, 1);
static K_SEM_DEFINE(host_done, 0, 1);
static int host_done_err;

/* A transfer of the test, with its buffer. */
struct host_req {
	struct uhc_transfer *xfer;
	struct net_buf *buf;
};

/*
 * The test's one transfer at a time. It lives here and not in a case, so that
 * the after hook can still take it back and free it when a case fails.
 */
static struct host_req req;
/* Set from the enqueue until the host controller gives the transfer back. */
static atomic_t req_queued;

/* Runs on the system work queue: it only records and gives. */
static int host_event(const struct device *dev, const struct uhc_event *const event)
{
	ARG_UNUSED(dev);

	switch (event->type) {
	case UHC_EVT_DEV_CONNECTED_FS:
		k_sem_give(&host_connected);
		break;
	case UHC_EVT_DEV_REMOVED:
		k_sem_give(&host_removed);
		break;
	case UHC_EVT_EP_REQUEST:
		host_done_err = event->xfer->err;
		(void)atomic_clear(&req_queued);
		k_sem_give(&host_done);
		break;
	default:
		/* Nothing else concerns the cases. */
		break;
	}

	return 0;
}

/* Allocates the transfer for @p ep in req, with a buffer of @p size bytes unless it is 0. */
static void host_alloc(const uint8_t ep, const size_t size)
{
	req.buf = NULL;
	req.xfer = uhc_xfer_alloc(uhc, ep, &test_udev, NULL, NULL);
	zassert_not_null(req.xfer, "no transfer for endpoint 0x%02x", ep);

	if (size > 0U) {
		req.buf = uhc_xfer_buf_alloc(uhc, size);
		zassert_not_null(req.buf, "no buffer of %zu bytes", size);
		zassert_ok(uhc_xfer_buf_add(uhc, req.xfer, req.buf));
	}
}

/* Queues the transfer in req, which comes back through host_event(). */
static void host_enqueue(void)
{
	int ret;

	k_sem_reset(&host_done);
	/* Set first: the transfer may come back before uhc_ep_enqueue() returns. */
	(void)atomic_set(&req_queued, 1);
	ret = uhc_ep_enqueue(uhc, req.xfer);
	if (ret != 0) {
		(void)atomic_clear(&req_queued);
	}

	zassert_ok(ret);
}

/* The result of the queued transfer once it comes back, or -EAGAIN. */
static int host_wait(k_timeout_t timeout)
{
	if (k_sem_take(&host_done, timeout) != 0) {
		return -EAGAIN;
	}

	return host_done_err;
}

/* Frees the transfer and its buffer; the after hook calls it too, so it asserts nothing. */
static int host_free(void)
{
	int ret = 0;

	if (req.buf != NULL) {
		uhc_xfer_buf_free(uhc, req.buf);
		req.buf = NULL;
	}

	if (req.xfer != NULL) {
		ret = uhc_xfer_free(uhc, req.xfer);
		req.xfer = NULL;
	}

	return ret;
}

/* Waits for the queued transfer; one that does not come back stays queued for the after hook. */
static int host_finish(void)
{
	const int err = host_wait(K_SECONDS(1));

	zassert_not_equal(err, -EAGAIN, "the transfer did not come back");

	return err;
}

static void setup_make(uint8_t setup[8], const uint8_t type, const uint8_t request,
		       const uint16_t value, const uint16_t index, const uint16_t length)
{
	setup[0] = type;
	setup[1] = request;
	sys_put_le16(value, &setup[2]);
	sys_put_le16(index, &setup[4]);
	sys_put_le16(length, &setup[6]);
}

/*
 * Runs a control transfer to the address in test_udev, with a host buffer of
 * @p buf_size bytes for the data stage: wLength, or fewer for a data stage to
 * the host, which then ends on the device's short packet. With bit 7 of
 * bmRequestType set, the data stage, if any, goes to the host: up to @p size
 * of its bytes go to @p data and their number to @p len. Otherwise the host
 * sends wLength bytes from @p data. Returns the transfer's result, -EPIPE for
 * a stall.
 */
static int host_control(const uint8_t setup[8], const size_t buf_size, uint8_t *const data,
			const size_t size, size_t *const len)
{
	/* Bit 7 of bmRequestType: the data stage goes to the host. */
	const bool to_host = (setup[0] & 0x80U) != 0U;
	const uint16_t length = sys_get_le16(&setup[6]);
	int err;

	host_alloc((to_host && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT, buf_size);
	memcpy(req.xfer->setup_pkt, setup, 8U);
	if (!to_host && (length > 0U)) {
		net_buf_add_mem(req.buf, data, length);
	}

	host_enqueue();
	err = host_finish();

	if (len != NULL) {
		*len = 0U;
	}

	if (to_host && (req.buf != NULL)) {
		memcpy(data, req.buf->data, MIN(size, (size_t)req.buf->len));
		if (len != NULL) {
			*len = req.buf->len;
		}
	}

	zassert_ok(host_free());

	return err;
}

/* GET_DESCRIPTOR of the device's descriptor @p type with @p index, in @p langid. */
static int host_get_descriptor(const uint8_t type, const uint8_t index, const uint16_t langid,
			       uint8_t *const data, const size_t size, size_t *const len)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_IN, USB_SREQ_GET_DESCRIPTOR,
		   (uint16_t)((type << 8) | index), langid, DESC_REQUEST_LENGTH);

	return host_control(setup, DESC_REQUEST_LENGTH, data, size, len);
}

/* A class request to the keyboard's interface. */
static int host_class_request(const uint8_t type, const uint8_t request, const uint16_t value,
			      uint8_t *const data, const uint16_t length, size_t *const len)
{
	uint8_t setup[8];

	setup_make(setup, type, request, value, 0U, length);

	return host_control(setup, length, data, length, len);
}

/*
 * After the device has connected: resets the bus, reads the device
 * descriptor at address 0 and gives the device TEST_ADDRESS.
 */
static void host_attach(struct usb_device_descriptor *const desc)
{
	uint8_t setup[8];
	size_t len;

	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued before the bus reset");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	zassert_ok(
		host_get_descriptor(USB_DESC_DEVICE, 0U, 0U, (uint8_t *)desc, sizeof(*desc), &len));
	zassert_equal(len, sizeof(*desc), "device descriptor of %zu bytes", len);

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_ADDRESS, TEST_ADDRESS, 0U, 0U);
	zassert_ok(host_control(setup, 0U, NULL, 0U, NULL), "Set Address failed");
	test_udev.addr = TEST_ADDRESS;
}

/* Reads the configuration descriptor and points the host's view of the endpoints into it. */
static size_t host_read_config(void)
{
	size_t len;

	zassert_ok(host_get_descriptor(USB_DESC_CONFIGURATION, 0U, 0U, config_desc,
				       sizeof(config_desc), &len));
	zassert_true(len <= sizeof(config_desc), "configuration of %zu bytes", len);

	for (size_t off = 0; (off + 2U) <= len; off += config_desc[off]) {
		struct usb_ep_descriptor *const ep = (void *)&config_desc[off];

		zassert_true(config_desc[off] >= 2U, "descriptor of %u bytes", config_desc[off]);
		if ((config_desc[off + 1U] != USB_DESC_ENDPOINT) || ((off + sizeof(*ep)) > len)) {
			continue;
		}

		if (USB_EP_DIR_IS_IN(ep->bEndpointAddress)) {
			test_udev.ep_in[USB_EP_GET_IDX(ep->bEndpointAddress) & 0xFU].desc = ep;
		} else {
			test_udev.ep_out[USB_EP_GET_IDX(ep->bEndpointAddress) & 0xFU].desc = ep;
		}
	}

	return len;
}

static void host_set_configuration(void)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_CONFIGURATION, 1U, 0U, 0U);
	zassert_ok(host_control(setup, 0U, NULL, 0U, NULL), "Set Configuration failed");
}

/* Queues a Set Configuration and returns: host_finish() and host_free() end it. */
static void host_set_configuration_start(void)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_CONFIGURATION, 1U, 0U, 0U);
	host_alloc(USB_CONTROL_EP_OUT, 0U);
	memcpy(req.xfer->setup_pkt, setup, 8U);
	host_enqueue();
}

/* Resets the bus, with no transfer of the host queued; the device then answers at address 0. */
static void host_reset_bus(void)
{
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued before the bus reset");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
}

/* Gives the device TEST_ADDRESS again, once it has handled a bus reset. */
static void host_set_address(void)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_ADDRESS, TEST_ADDRESS, 0U, 0U);
	zassert_ok(host_control(setup, 0U, NULL, 0U, NULL), "Set Address failed");
	test_udev.addr = TEST_ADDRESS;
}

/* One poll of the interrupt IN endpoint, after the device has queued a report. */
static void host_poll_report(uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE])
{
	/* A buffer of exactly one report: a full packet then ends the transfer. */
	host_alloc(EP_IN, PNP_USB_KEYBOARD_REPORT_SIZE);
	host_enqueue();
	zassert_ok(host_finish(), "the interrupt IN transfer failed");
	zassert_equal(req.buf->len, PNP_USB_KEYBOARD_REPORT_SIZE, "a report of %u bytes",
		      req.buf->len);
	memcpy(report, req.buf->data, PNP_USB_KEYBOARD_REPORT_SIZE);
	zassert_ok(host_free());
}

/* Reads the input report with a GET_REPORT: the keys that the host reads as down. */
static void host_get_keys(uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE])
{
	size_t len;

	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      PNP_USB_KEYBOARD_REPORT_SIZE, &len));
	zassert_equal(len, PNP_USB_KEYBOARD_REPORT_SIZE, "input report of %zu bytes", len);
}

/* One output report through the interrupt OUT endpoint. */
static void host_send_leds(const uint8_t leds)
{
	host_alloc(EP_OUT, 1U);
	net_buf_add_u8(req.buf, leds);
	host_enqueue();
	zassert_ok(host_finish(), "the interrupt OUT transfer failed");
	zassert_ok(host_free());
}

/* Reads the string at @p index and checks it against @p sent, one unit per character. */
static void host_check_string(const uint8_t index, const char *const sent)
{
	const size_t n = strlen(sent);
	uint8_t desc[STRING_DESC_MAX];
	size_t len;

	zassert_ok(host_get_descriptor(USB_DESC_STRING, index, LANGID_EN_US, desc, sizeof(desc),
				       &len));
	zassert_equal(len, 2U + (2U * n), "string %u of %zu bytes", index, len);
	zassert_equal(desc[0], len, "string %u: bLength %u", index, desc[0]);
	zassert_equal(desc[1], USB_DESC_STRING);

	for (size_t i = 0; i < n; i++) {
		zassert_equal(sys_get_le16(&desc[2U + (2U * i)]), (uint16_t)sent[i],
			      "string %u, unit %zu", index, i);
	}
}

/* Presents @p id, and the host enumerates the keyboard and configures it. */
static void keyboard_up(const struct pnp_usb_keyboard_identity *const id)
{
	struct usb_device_descriptor desc;

	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(id));
	host_attach(&desc);
	zassert_equal(sys_le16_to_cpu(desc.idVendor), id->vid);
	zassert_equal(sys_le16_to_cpu(desc.idProduct), id->pid);
	(void)host_read_config();
	host_set_configuration();
	zassert_true(pnp_usb_keyboard_ready(NULL), "not ready after Set Configuration");
}

/* Removes the keyboard; nothing of the host is queued, and the host sees the device go. */
static void keyboard_down(void)
{
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued before the removal");
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_keyboard_remove());
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	test_udev.addr = 0U;
}

/* One output report of @p len bytes through a SET_REPORT with report ID 0. */
static void host_set_report_leds(uint8_t *const data, const uint16_t len)
{
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), data, len, NULL),
		   "SET_REPORT of %u bytes failed", len);
}

/* One transfer of @p len bytes through the interrupt OUT endpoint; 0 is a zero-length packet. */
static void host_send_output(const uint8_t *const data, const size_t len)
{
	/* A buffer of one byte at least, which a zero-length packet leaves empty. */
	host_alloc(EP_OUT, MAX(len, 1U));
	if (len > 0U) {
		net_buf_add_mem(req.buf, data, len);
	}

	host_enqueue();
	zassert_ok(host_finish(), "the interrupt OUT transfer failed");
	zassert_ok(host_free());
}

/*
 * Reads the LED byte back with a GET_REPORT of the output report. The stack's
 * thread handles the host's finished transfers in the order in which they
 * finished, so when this returns, every output report sent before it has been
 * handled and its listener called.
 */
static uint8_t host_get_leds(void)
{
	uint8_t byte = 0U;
	size_t len;

	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), &byte, 1U, &len));
	zassert_equal(len, 1U, "output report of %zu bytes", len);

	return byte;
}

/* The most calls whose details a record keeps. */
#define LEDS_RECORD_MAX 8U

/* What a listener of output reports received, call by call. */
struct leds_record {
	/* Every call counts; the arrays keep the first LEDS_RECORD_MAX. */
	atomic_t calls;
	/* The byte that the call received. */
	uint8_t leds[LEDS_RECORD_MAX];
	/* What pnp_usb_keyboard_leds() returned during the call. */
	uint8_t stored[LEDS_RECORD_MAX];
	/* What pnp_usb_keyboard_ready() returned during the call. */
	bool ready[LEDS_RECORD_MAX];
};

/* The record of the listener that the set-up sets, and two of the cases' listeners. */
static struct leds_record record_early;
static struct leds_record record_a;
static struct leds_record record_b;

/*
 * The listener, on the stack's thread: it only records. pnp_usb_keyboard_ready()
 * takes the library's lock, so with the spinlock validation of the image a call
 * made under that lock would fail an assertion.
 */
static void leds_listener(const uint8_t leds, void *const user_data)
{
	struct leds_record *const rec = user_data;
	const atomic_val_t n = atomic_get(&rec->calls);

	if (n < (atomic_val_t)LEDS_RECORD_MAX) {
		rec->leds[n] = leds;
		rec->stored[n] = pnp_usb_keyboard_leds();
		rec->ready[n] = pnp_usb_keyboard_ready(NULL);
	}

	(void)atomic_inc(&rec->calls);
}

static void leds_record_reset(struct leds_record *const rec)
{
	(void)atomic_clear(&rec->calls);
	memset(rec->leds, 0, sizeof(rec->leds));
	memset(rec->stored, 0, sizeof(rec->stored));
	memset(rec->ready, 0, sizeof(rec->ready));
}

/*
 * Checks that @p rec received the @p n bytes of @p expected, in this order,
 * each one after it was stored, with the keyboard ready.
 */
static void leds_record_check(struct leds_record *const rec, const uint8_t *const expected,
			      const size_t n)
{
	const atomic_val_t calls = atomic_get(&rec->calls);

	zassert_equal(calls, (atomic_val_t)n, "%ld calls, not %zu", (long)calls, n);
	for (size_t i = 0U; i < n; i++) {
		zassert_equal(rec->leds[i], expected[i], "call %zu received 0x%02x, not 0x%02x", i,
			      rec->leds[i], expected[i]);
		zassert_equal(rec->stored[i], expected[i],
			      "call %zu came before the byte was stored", i);
		zassert_true(rec->ready[i], "call %zu: the keyboard was not ready", i);
	}
}

/* The most calls whose details a record of the listener of changes keeps. */
#define WAKE_RECORD_MAX 8U

/* What a listener of changes and finished reports received, call by call. */
struct wake_record {
	/* Every call counts; the arrays keep the first WAKE_RECORD_MAX. */
	atomic_t calls;
	/* Given at each call, once the call is recorded: the cases wait on it. */
	struct k_sem called;
	/* The calls that the case has taken from the semaphore. */
	atomic_val_t taken;
	/* The thread that made the call. */
	k_tid_t thread[WAKE_RECORD_MAX];
	/* What pnp_usb_keyboard_ready() returned during the call. */
	bool ready[WAKE_RECORD_MAX];
};

/* The record of the listener that the set-up sets, and two of the cases' listeners. */
static struct wake_record wake_early;
static struct wake_record wake_a;
static struct wake_record wake_b;

/*
 * The listener: it records, then gives. The stack's thread and a thread that
 * removes the keyboard may both call it, so each call takes its own slot.
 */
static void wake_listener(void *const user_data)
{
	struct wake_record *const rec = user_data;
	const atomic_val_t n = atomic_inc(&rec->calls);

	if (n < (atomic_val_t)WAKE_RECORD_MAX) {
		rec->thread[n] = k_current_get();
		rec->ready[n] = pnp_usb_keyboard_ready(NULL);
	}

	k_sem_give(&rec->called);
}

static void wake_record_reset(struct wake_record *const rec)
{
	(void)atomic_clear(&rec->calls);
	k_sem_reset(&rec->called);
	rec->taken = 0;
	memset(rec->thread, 0, sizeof(rec->thread));
	memset(rec->ready, 0, sizeof(rec->ready));
}

/*
 * Waits on the semaphore that the listener gives until @p rec has received
 * @p total calls, a second at most for each, and checks that it received no
 * more.
 */
static void wake_record_wait(struct wake_record *const rec, const atomic_val_t total)
{
	atomic_val_t calls;

	while (rec->taken < total) {
		zassert_ok(k_sem_take(&rec->called, K_SECONDS(1)), "call %ld did not come",
			   (long)(rec->taken + 1));
		rec->taken++;
	}

	calls = atomic_get(&rec->calls);
	zassert_equal(calls, total, "%ld calls, not %ld", (long)calls, (long)total);
}

/* The device stack names its thread "usbd", and this image keeps the names of threads. */
static bool is_stack_thread(const k_tid_t thread)
{
	const char *const name = (thread != NULL) ? k_thread_name_get(thread) : NULL;

	return (name != NULL) && (strcmp(name, "usbd") == 0);
}

/*
 * The probe: a thread that a listener wakes and lets run before its call
 * returns. The stack's thread is cooperative, so a thread that a call wakes
 * otherwise runs only after the call, when the order inside it no longer
 * shows. What the probe reads inside the call shows whether the library gave
 * the semaphore of the change or of the report before it called.
 */
/* The probe used 264 bytes of it in this suite, measured with CONFIG_INIT_STACKS. */
#define PROBE_STACK_SIZE 512U
/* Cooperative, and above the stack's thread, K_PRIO_COOP(8): a yield of that thread runs it. */
#define PROBE_PRIORITY   K_PRIO_COOP(1)

/* What the probe read inside each call. */
struct wake_probe {
	/* The calls and what pnp_usb_keyboard_ready() returned; no thread is kept. */
	struct wake_record rec;
	/* What pnp_usb_keyboard_wait_change(K_NO_WAIT) returned. */
	int change[WAKE_RECORD_MAX];
	/* What pnp_usb_keyboard_wait_sent(K_NO_WAIT) returned. */
	int sent[WAKE_RECORD_MAX];
};

static struct wake_probe probe;
static K_SEM_DEFINE(probe_wake, 0, 1);

/*
 * Reads, then gives the record's semaphore. The case's thread meanwhile waits
 * outside the library, so the probe's calls are the library's only ones.
 */
static void probe_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* The thread's only job is this wait. */
	while (k_sem_take(&probe_wake, K_FOREVER) == 0) {
		const atomic_val_t n = atomic_inc(&probe.rec.calls);

		if (n < (atomic_val_t)WAKE_RECORD_MAX) {
			probe.rec.ready[n] = pnp_usb_keyboard_ready(NULL);
			probe.change[n] = pnp_usb_keyboard_wait_change(K_NO_WAIT);
			probe.sent[n] = pnp_usb_keyboard_wait_sent(K_NO_WAIT);
		}

		k_sem_give(&probe.rec.called);
	}
}

K_THREAD_DEFINE(probe_tid, PROBE_STACK_SIZE, probe_thread, NULL, NULL, NULL, PROBE_PRIORITY, 0, 0);

/* The probe's listener: it wakes the probe through @p user_data and yields to it. */
static void probe_listener(void *const user_data)
{
	k_sem_give(user_data);
	/* A cooperative thread runs on until it yields: the probe reads here, inside the call. */
	k_yield();
}

static void probe_reset(void)
{
	wake_record_reset(&probe.rec);
	memset(probe.change, 0, sizeof(probe.change));
	memset(probe.sent, 0, sizeof(probe.sent));
}

ZTEST(usb_keyboard, test_01_identity)
{
	const uint16_t too_long[PNP_USB_KEYBOARD_STR_MAX + 1U] = {'x'};
	struct pnp_usb_keyboard_identity bad = identity_a;
	struct usb_device_descriptor desc;
	uint8_t lang[4];
	size_t len;

	/* The refusals of the interface, before anything is presented. */
	zassert_equal(pnp_usb_keyboard_init(), -EALREADY);
	zassert_equal(pnp_usb_keyboard_present(NULL), -EINVAL);
	bad.product.chars = too_long;
	bad.product.len = ARRAY_SIZE(too_long);
	zassert_equal(pnp_usb_keyboard_present(&bad), -EINVAL);
	bad.product = identity_a.product;
	bad.serial.len = 1U;
	zassert_equal(pnp_usb_keyboard_present(&bad), -EINVAL);
	zassert_equal(pnp_usb_keyboard_remove(), -EALREADY);
	zassert_equal(pnp_usb_keyboard_leds(), 0U, "the host never set the LEDs");

	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	zassert_equal(pnp_usb_keyboard_present(&identity_b), -EBUSY);
	host_attach(&desc);

	/* The ids, the class triple 0/0/0 and the string indexes. */
	zassert_equal(desc.bLength, sizeof(desc));
	zassert_equal(desc.bDescriptorType, USB_DESC_DEVICE);
	zassert_equal(sys_le16_to_cpu(desc.idVendor), VID_A);
	zassert_equal(sys_le16_to_cpu(desc.idProduct), PID_A);
	zassert_equal(desc.bDeviceClass, 0U);
	zassert_equal(desc.bDeviceSubClass, 0U);
	zassert_equal(desc.bDeviceProtocol, 0U);
	zassert_equal(desc.bNumConfigurations, 1U);
	zassert_true((desc.iManufacturer != 0U) && (desc.iProduct != 0U) &&
			     (desc.iSerialNumber != 0U),
		     "a string index is 0");
	zassert_true((desc.iManufacturer != desc.iProduct) &&
			     (desc.iManufacturer != desc.iSerialNumber) &&
			     (desc.iProduct != desc.iSerialNumber),
		     "two strings share an index");

	/* String 0, the language: English (United States). */
	zassert_ok(host_get_descriptor(USB_DESC_STRING, 0U, 0U, lang, sizeof(lang), &len));
	zassert_equal(len, sizeof(lang));
	zassert_equal(lang[0], sizeof(lang));
	zassert_equal(lang[1], USB_DESC_STRING);
	zassert_equal(sys_get_le16(&lang[2]), LANGID_EN_US);

	/*
	 * Units above 0x7E and below 0x20 arrive as '?', the 32 units whole, the
	 * empty string as its 2 bytes of header.
	 */
	host_check_string(desc.iManufacturer, manufacturer_a_sent);
	host_check_string(desc.iProduct, "Test keyboard 0123456789ABCDEFGH");
	host_check_string(desc.iSerialNumber, "");

	keyboard_down();
}

ZTEST(usb_keyboard, test_02_configuration)
{
	struct usb_device_descriptor desc;
	uint8_t rdesc[80];
	size_t len;

	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	host_attach(&desc);

	/* The configuration, the interface, the HID descriptor and the two endpoints. */
	len = host_read_config();
	zassert_equal(len, sizeof(expected_config), "configuration of %zu bytes", len);
	zassert_mem_equal(config_desc, expected_config, sizeof(expected_config));

	/*
	 * The report descriptor, longer than one packet. It comes from the
	 * interface, which the stack serves only in a configuration.
	 */
	host_set_configuration();
	zassert_ok(host_class_request(REQTYPE_IFACE_IN, USB_SREQ_GET_DESCRIPTOR,
				      (uint16_t)(USB_DESC_HID_REPORT << 8), rdesc, sizeof(rdesc),
				      &len));
	zassert_equal(len, sizeof(expected_rdesc), "report descriptor of %zu bytes", len);
	zassert_mem_equal(rdesc, expected_rdesc, sizeof(expected_rdesc));

	keyboard_down();
}

ZTEST(usb_keyboard, test_03_ready)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	struct usb_device_descriptor desc;
	int64_t requested_ms;
	int64_t done_ms;
	int64_t since_ms;
	size_t len;

	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	host_attach(&desc);
	(void)host_read_config();

	/* Addressed, not configured: nothing changed since the presentation, and no report goes. */
	zassert_false(pnp_usb_keyboard_ready(NULL));
	zassert_equal(pnp_usb_keyboard_wait_change(K_NO_WAIT), -EAGAIN);
	zassert_equal(pnp_usb_keyboard_send(report_press), -EACCES);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "a refused report is in flight");

	requested_ms = k_uptime_get();
	host_set_configuration();
	done_ms = k_uptime_get();
	zassert_true(pnp_usb_keyboard_ready(&since_ms));
	zassert_true((since_ms >= requested_ms) && (since_ms <= done_ms),
		     "ready since %lld ms, not within %lld to %lld ms", (long long)since_ms,
		     (long long)requested_ms, (long long)done_ms);
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)));
	zassert_equal(pnp_usb_keyboard_wait_change(K_NO_WAIT), -EAGAIN);

	/* No report was sent yet, and the refused one did not become the last one. */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      sizeof(report), &len));
	zassert_equal(len, sizeof(report));
	zassert_mem_equal(report, report_release, sizeof(report));

	/* Leaving the configuration is a change as well. */
	keyboard_down();
	zassert_false(pnp_usb_keyboard_ready(NULL));
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)));
}

ZTEST(usb_keyboard, test_04_reports)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];

	keyboard_up(&identity_a);

	/* A second report waits for the completion of the first. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	zassert_equal(pnp_usb_keyboard_send(report_release), -EBUSY);
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	/* Usages above 0x65 arrive unchanged. */
	zassert_ok(pnp_usb_keyboard_send(report_high));
	host_poll_report(report);
	zassert_mem_equal(report, report_high, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	/* While the bus is suspended no report goes. */
	zassert_false(pnp_usb_keyboard_suspended());
	zassert_ok(uhc_bus_suspend(uhc));
	zassert_true(WAIT_MS(pnp_usb_keyboard_suspended(), 1000), "no suspend seen");
	zassert_equal(pnp_usb_keyboard_send(report_release), -EPERM);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "a refused report is in flight");
	zassert_ok(uhc_bus_resume(uhc));
	zassert_true(WAIT_MS(!pnp_usb_keyboard_suspended(), 1000), "no resume seen");

	zassert_ok(pnp_usb_keyboard_send(report_release));
	host_poll_report(report);
	zassert_mem_equal(report, report_release, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	keyboard_down();
}

ZTEST(usb_keyboard, test_05_never_polled)
{
	keyboard_up(&identity_a);

	zassert_ok(pnp_usb_keyboard_send(report_press));
	zassert_equal(pnp_usb_keyboard_wait_sent(K_MSEC(100)), -EAGAIN);
	zassert_equal(pnp_usb_keyboard_send(report_release), -EBUSY);

	/* The removal cancels the transfer; its completion comes from the stack's thread. */
	keyboard_down();
	zassert_equal(pnp_usb_keyboard_wait_sent(K_SECONDS(1)), -ECANCELED,
		      "the removal did not cancel the report");
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT));
}

ZTEST(usb_keyboard, test_06_requests)
{
	uint8_t reply[LONG_REPORT_REQUEST_LENGTH];
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	uint8_t setup[8];
	uint8_t byte;
	size_t len;
	int err;

	keyboard_up(&identity_a);

	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	/* GET_REPORT of the input report: the last report sent. */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      sizeof(report), &len));
	zassert_equal(len, sizeof(report));
	zassert_mem_equal(report, report_press, sizeof(report));

	/* With a longer wLength the reply is still the report: 8 bytes, no more. */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), reply, sizeof(reply),
				      &len));
	zassert_equal(len, PNP_USB_KEYBOARD_REPORT_SIZE, "input report of %zu bytes", len);
	zassert_mem_equal(reply, report_press, PNP_USB_KEYBOARD_REPORT_SIZE);

	/*
	 * With a wLength beyond the controller's whole buffer pool, through a host
	 * buffer of 64 bytes, the reply is still the report. The class sizes it by
	 * get_report_size(); without that callback it would size it by wLength,
	 * fail to allocate it and stall.
	 */
	memset(reply, 0, sizeof(reply));
	setup_make(setup, REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
		   (uint16_t)(HID_REPORT_TYPE_INPUT << 8), 0U, OVERSIZED_REPORT_REQUEST_LENGTH);
	err = host_control(setup, sizeof(reply), reply, sizeof(reply), &len);
	zassert_ok(err, "GET_REPORT with a wLength of %u failed: %d",
		   OVERSIZED_REPORT_REQUEST_LENGTH, err);
	zassert_equal(len, PNP_USB_KEYBOARD_REPORT_SIZE, "input report of %zu bytes", len);
	zassert_mem_equal(reply, report_press, PNP_USB_KEYBOARD_REPORT_SIZE);

	/* SET_REPORT of the output report: Caps Lock. GET_REPORT reads it back. */
	byte = 0x02U;
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), &byte, 1U, NULL));
	zassert_equal(pnp_usb_keyboard_leds(), 0x02U);
	byte = 0U;
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), &byte, 1U, &len));
	zassert_equal(len, 1U);
	zassert_equal(byte, 0x02U);

	/* With a wLength of 8 the reply is still the LED byte alone. */
	memset(report, 0, sizeof(report));
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), report,
				      sizeof(report), &len));
	zassert_equal(len, 1U, "output report of %zu bytes", len);
	zassert_equal(report[0], 0x02U);

	/* The output report through the interrupt OUT endpoint: Num Lock and Scroll Lock. */
	host_send_leds(0x05U);
	zassert_true(WAIT_MS(pnp_usb_keyboard_leds() == 0x05U, 1000), "LEDs 0x%02x",
		     pnp_usb_keyboard_leds());

	/*
	 * SET_IDLE, then GET_IDLE returns the duration. For report ID 0 the class
	 * stores the rate and answers GET_IDLE itself.
	 */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_IDLE,
				      (uint16_t)(IDLE_DURATION << 8), NULL, 0U, NULL));
	byte = 0U;
	zassert_ok(
		host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_IDLE, 0U, &byte, 1U, &len));
	zassert_equal(len, 1U);
	zassert_equal(byte, IDLE_DURATION);

	/* GET_IDLE of report ID 1 stalls, and GET_IDLE of report ID 0 is still answered. */
	zassert_equal(
		host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_IDLE, 1U, &byte, 1U, &len),
		-EPIPE, "GET_IDLE of report ID 1 did not stall");
	byte = 0U;
	zassert_ok(
		host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_IDLE, 0U, &byte, 1U, &len));
	zassert_equal(len, 1U);
	zassert_equal(byte, IDLE_DURATION);

	/* SET_PROTOCOL to the boot protocol is accepted, and back to the report protocol. */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_PROTOCOL,
				      HID_PROTOCOL_BOOT, NULL, 0U, NULL));
	byte = 0xFFU;
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_PROTOCOL, 0U, &byte, 1U,
				      &len));
	zassert_equal(len, 1U);
	zassert_equal(byte, HID_PROTOCOL_BOOT);
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_PROTOCOL,
				      HID_PROTOCOL_REPORT, NULL, 0U, NULL));

	/* GET_REPORT of a feature report stalls, and the next request is answered. */
	zassert_equal(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
					 (uint16_t)(HID_REPORT_TYPE_FEATURE << 8), report,
					 sizeof(report), &len),
		      -EPIPE, "GET_REPORT of a feature report did not stall");
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      sizeof(report), &len));
	zassert_mem_equal(report, report_press, sizeof(report));

	/*
	 * The report descriptor declares no report ID, so 0 is the only one.
	 * GET_REPORT of report ID 1 stalls, and the next request is answered.
	 */
	zassert_equal(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
					 (uint16_t)((HID_REPORT_TYPE_INPUT << 8) | 1U), report,
					 sizeof(report), &len),
		      -EPIPE, "GET_REPORT of report ID 1 did not stall");
	memset(report, 0, sizeof(report));
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      sizeof(report), &len));
	zassert_equal(len, sizeof(report));
	zassert_mem_equal(report, report_press, sizeof(report));

	/*
	 * SET_REPORT of report ID 1, with Num Lock, Caps Lock and Scroll Lock,
	 * stalls and leaves the LEDs as they were; the next request is answered.
	 */
	byte = 0x07U;
	zassert_equal(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_REPORT,
					 (uint16_t)((HID_REPORT_TYPE_OUTPUT << 8) | 1U), &byte, 1U,
					 NULL),
		      -EPIPE, "SET_REPORT of report ID 1 did not stall");
	zassert_equal(pnp_usb_keyboard_leds(), 0x05U, "LEDs 0x%02x", pnp_usb_keyboard_leds());
	byte = 0U;
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), &byte, 1U, &len));
	zassert_equal(len, 1U);
	zassert_equal(byte, 0x05U);

	keyboard_down();
}

ZTEST(usb_keyboard, test_07_second_identity)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	struct usb_device_descriptor desc;

	keyboard_up(&identity_a);
	keyboard_down();

	/* Another identity, on a stack that the presentation initialises afresh. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_b));
	host_attach(&desc);
	zassert_equal(sys_le16_to_cpu(desc.idVendor), VID_B);
	zassert_equal(sys_le16_to_cpu(desc.idProduct), PID_B);
	zassert_equal(desc.bDeviceClass, 0U);
	host_check_string(desc.iManufacturer, "Second maker");
	host_check_string(desc.iProduct, "Second keyboard");
	host_check_string(desc.iSerialNumber, "B0002");

	(void)host_read_config();
	host_set_configuration();
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	keyboard_down();
}

ZTEST(usb_keyboard, test_08_off_and_back)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];

	keyboard_up(&identity_a);

	/* A key down, queued and returned by GET_REPORT, then cancelled by the removal. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_get_keys(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	keyboard_down();
	zassert_equal(pnp_usb_keyboard_wait_sent(K_SECONDS(1)), -ECANCELED);

	/* The same identity again: the host sees the device come back and enumerates it. */
	keyboard_up(&identity_a);

	/* Until the first report of this presentation GET_REPORT returns the empty report. */
	host_get_keys(report);
	zassert_mem_equal(report, report_release, sizeof(report), "a key of the last presentation");

	/* A report queued after the join is returned, before the host takes it and after. */
	zassert_ok(pnp_usb_keyboard_send(report_high));
	host_get_keys(report);
	zassert_mem_equal(report, report_high, sizeof(report));
	host_poll_report(report);
	zassert_mem_equal(report, report_high, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));
	host_get_keys(report);
	zassert_mem_equal(report, report_high, sizeof(report));

	keyboard_down();
}

ZTEST(usb_keyboard, test_09_is_presented)
{
	struct pnp_usb_keyboard_identity other = identity_a;

	zassert_false(pnp_usb_keyboard_is_presented(&identity_a), "nothing is presented yet");

	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");

	zassert_true(pnp_usb_keyboard_is_presented(&identity_a));
	/* A unit that becomes '?' as well. */
	other.manufacturer = (struct pnp_usb_keyboard_str)STR_UNITS(manufacturer_a_alt);
	zassert_true(pnp_usb_keyboard_is_presented(&other));

	other = identity_a;
	/* No vendor's id: it is only compared, never presented. */
	other.vid = 0x0000U;
	zassert_false(pnp_usb_keyboard_is_presented(&other), "another vendor id");
	other = identity_a;
	other.pid = PID_B;
	zassert_false(pnp_usb_keyboard_is_presented(&other), "another product id");
	other = identity_a;
	other.product = (struct pnp_usb_keyboard_str)STR_TEXT(product_other);
	zassert_false(pnp_usb_keyboard_is_presented(&other), "another product string");
	other = identity_a;
	other.serial = (struct pnp_usb_keyboard_str)STR_TEXT(serial_b);
	zassert_false(pnp_usb_keyboard_is_presented(&other), "another serial number");
	zassert_false(pnp_usb_keyboard_is_presented(&identity_b));
	zassert_false(pnp_usb_keyboard_is_presented(NULL));

	keyboard_down();
	zassert_false(pnp_usb_keyboard_is_presented(&identity_a), "presented after the removal");
}

ZTEST(usb_keyboard, test_10_reset_with_report_queued)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	uint8_t setup[8];
	size_t len;

	keyboard_up(&identity_a);
	/* The configuration's change, taken so that the next one is the reset's. */
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)));
	zassert_equal(pnp_usb_keyboard_wait_change(K_NO_WAIT), -EAGAIN);

	zassert_ok(pnp_usb_keyboard_send(report_press));
	zassert_equal(pnp_usb_keyboard_wait_sent(K_MSEC(100)), -EAGAIN);

	/*
	 * The host resets the bus with the report queued and not polled. The stack
	 * leaves its configuration, which cancels the report's transfer and
	 * disables the interface.
	 */
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued before the bus reset");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	zassert_equal(pnp_usb_keyboard_wait_sent(K_SECONDS(1)), -ECANCELED,
		      "the bus reset did not cancel the report");
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)), "no change at the bus reset");
	zassert_false(pnp_usb_keyboard_ready(NULL), "ready after the bus reset");
	zassert_equal(pnp_usb_keyboard_send(report_release), -EACCES);

	/* Addressed and configured again, the keyboard is ready and its reports go. */
	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_ADDRESS, TEST_ADDRESS, 0U, 0U);
	zassert_ok(host_control(setup, 0U, NULL, 0U, NULL), "Set Address failed");
	test_udev.addr = TEST_ADDRESS;
	host_set_configuration();
	zassert_true(pnp_usb_keyboard_ready(NULL), "not ready after Set Configuration");

	/* After the join GET_REPORT returns the empty report, not the cancelled one. */
	zassert_ok(host_class_request(REQTYPE_CLASS_IFACE_IN, USB_HID_GET_REPORT,
				      (uint16_t)(HID_REPORT_TYPE_INPUT << 8), report,
				      sizeof(report), &len));
	zassert_equal(len, sizeof(report));
	zassert_mem_equal(report, report_release, sizeof(report));

	/*
	 * The host sets the configuration again with a report queued and not
	 * polled: the stack leaves the configuration, which cancels the report,
	 * and enters it again. The keyboard is ready at once, and the report goes
	 * when it is sent again.
	 */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	zassert_equal(pnp_usb_keyboard_wait_sent(K_MSEC(100)), -EAGAIN);
	host_set_configuration();
	zassert_equal(pnp_usb_keyboard_wait_sent(K_SECONDS(1)), -ECANCELED,
		      "Set Configuration did not cancel the report");
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "a report is in flight after its cancel");
	zassert_true(pnp_usb_keyboard_ready(NULL), "not ready after Set Configuration");
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));

	/*
	 * This time the host took the report before it set the configuration
	 * again, and the keyboard waits only after that: the report was taken.
	 */
	host_set_configuration();
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)),
		   "a report taken was reported cancelled");

	zassert_ok(pnp_usb_keyboard_send(report_high));
	host_poll_report(report);
	zassert_mem_equal(report, report_high, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	keyboard_down();
}

ZTEST(usb_keyboard, test_11_leds_listener)
{
	static const uint8_t early[] = {0x01U};
	/*
	 * Both paths in the order of arrival. Equal reports in a row are a call
	 * each, and of a report longer than the LED byte the first byte counts.
	 */
	static const uint8_t expected[] = {0x04U, 0x04U, 0x04U, 0x08U, 0x08U, 0x10U, 0x03U};
	uint8_t longer[2] = {0x10U, 0xFFU};
	uint8_t byte;

	keyboard_up(&identity_a);

	/* The listener that the set-up set before pnp_usb_keyboard_init() is called. */
	leds_record_reset(&record_early);
	host_send_leds(0x01U);
	zassert_equal(host_get_leds(), 0x01U);
	leds_record_check(&record_early, early, ARRAY_SIZE(early));

	/* With no listener the byte is stored all the same. */
	pnp_usb_keyboard_leds_listener(NULL, NULL);
	host_send_leds(0x02U);
	zassert_equal(host_get_leds(), 0x02U);
	zassert_equal(pnp_usb_keyboard_leds(), 0x02U);
	leds_record_check(&record_early, early, ARRAY_SIZE(early));

	leds_record_reset(&record_a);
	pnp_usb_keyboard_leds_listener(leds_listener, &record_a);
	host_send_leds(0x04U);
	byte = 0x04U;
	host_set_report_leds(&byte, 1U);
	byte = 0x04U;
	host_set_report_leds(&byte, 1U);
	host_send_leds(0x08U);
	host_send_leds(0x08U);
	host_set_report_leds(longer, sizeof(longer));
	longer[0] = 0x03U;
	host_send_output(longer, sizeof(longer));
	zassert_equal(host_get_leds(), 0x03U);
	leds_record_check(&record_a, expected, ARRAY_SIZE(expected));

	pnp_usb_keyboard_leds_listener(NULL, NULL);
	keyboard_down();
}

ZTEST(usb_keyboard, test_12_leds_listener_changes)
{
	static const uint8_t to_a[] = {0x01U};
	static const uint8_t to_b[] = {0x02U, 0x04U};
	uint8_t byte;

	keyboard_up(&identity_a);
	leds_record_reset(&record_a);
	leds_record_reset(&record_b);

	pnp_usb_keyboard_leds_listener(leds_listener, &record_a);
	host_send_leds(0x01U);
	zassert_equal(host_get_leds(), 0x01U);

	/* Replaced, with another argument: the next reports go to the new listener only. */
	pnp_usb_keyboard_leds_listener(leds_listener, &record_b);
	host_send_leds(0x02U);
	byte = 0x04U;
	host_set_report_leds(&byte, 1U);
	zassert_equal(host_get_leds(), 0x04U);
	leds_record_check(&record_a, to_a, ARRAY_SIZE(to_a));
	leds_record_check(&record_b, to_b, ARRAY_SIZE(to_b));

	/* Removed: no call through either path, and the byte is still stored. */
	pnp_usb_keyboard_leds_listener(NULL, NULL);
	host_send_leds(0x08U);
	byte = 0x10U;
	host_set_report_leds(&byte, 1U);
	zassert_equal(host_get_leds(), 0x10U);
	zassert_equal(pnp_usb_keyboard_leds(), 0x10U);
	leds_record_check(&record_a, to_a, ARRAY_SIZE(to_a));
	leds_record_check(&record_b, to_b, ARRAY_SIZE(to_b));

	keyboard_down();
}

ZTEST(usb_keyboard, test_13_leds_without_data)
{
	static const uint8_t after[] = {0x07U};

	keyboard_up(&identity_a);
	host_send_leds(0x06U);
	zassert_equal(host_get_leds(), 0x06U);
	leds_record_reset(&record_a);
	pnp_usb_keyboard_leds_listener(leds_listener, &record_a);

	/* The class refuses a SET_REPORT without data before it reaches the library. */
	zassert_equal(host_class_request(REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_REPORT,
					 (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), NULL, 0U, NULL),
		      -EPIPE, "SET_REPORT without data did not stall");

	/* A zero-length packet on the OUT endpoint reaches it as a report of no byte. */
	host_send_output(NULL, 0U);

	/* Neither is a call, and the byte stays. */
	zassert_equal(host_get_leds(), 0x06U);
	zassert_equal(pnp_usb_keyboard_leds(), 0x06U);
	zassert_equal(atomic_get(&record_a.calls), 0, "%ld calls",
		      (long)atomic_get(&record_a.calls));

	/* The OUT endpoint was armed again: the next report is a call. */
	host_send_leds(0x07U);
	zassert_equal(host_get_leds(), 0x07U);
	leds_record_check(&record_a, after, ARRAY_SIZE(after));

	pnp_usb_keyboard_leds_listener(NULL, NULL);
	keyboard_down();
}

ZTEST(usb_keyboard, test_14_wake_changes)
{
	const k_tid_t self = k_current_get();
	struct usb_device_descriptor desc;

	/*
	 * The listener that the set-up set before pnp_usb_keyboard_init(). The bus
	 * reset and the address of the enumeration are no change: nothing joined.
	 */
	wake_record_reset(&wake_early);
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	host_attach(&desc);
	(void)host_read_config();
	wake_record_wait(&wake_early, 0);

	/*
	 * The join of an addressed device: one call, in the stack's thread, which
	 * marks the device configured only after the call. The test waits for the
	 * call, runs after that and finds the keyboard ready and the change given.
	 */
	host_set_configuration_start();
	wake_record_wait(&wake_early, 1);
	zassert_true(pnp_usb_keyboard_ready(NULL), "not ready when the join's call woke the test");
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the join was not given");
	zassert_ok(host_finish(), "Set Configuration failed");
	zassert_ok(host_free());
	zassert_true(is_stack_thread(wake_early.thread[0]), "the join's call came from elsewhere");
	zassert_false(wake_early.ready[0], "ready inside the call for the join");

	/*
	 * The host sets the configuration again: a leave, then a join, both in the
	 * stack's thread. The device stays configured, so only inside the call for
	 * the leave is the keyboard not ready.
	 */
	host_set_configuration();
	wake_record_wait(&wake_early, 3);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the changes were not given");
	zassert_true(is_stack_thread(wake_early.thread[1]), "the leave's call came from elsewhere");
	zassert_true(is_stack_thread(wake_early.thread[2]), "the join's call came from elsewhere");
	zassert_false(wake_early.ready[1], "ready inside the call for the leave");
	zassert_true(wake_early.ready[2], "not ready inside the call for the join");

	/* The host resets the bus: a leave, in the stack's thread. */
	host_reset_bus();
	wake_record_wait(&wake_early, 4);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the leave was not given");
	zassert_false(pnp_usb_keyboard_ready(NULL), "ready after the bus reset");
	zassert_true(is_stack_thread(wake_early.thread[3]), "the leave's call came from elsewhere");
	zassert_false(wake_early.ready[3], "ready inside the call for the leave");

	/* Addressed and configured again: the join of an addressed device. */
	host_set_address();
	host_set_configuration();
	wake_record_wait(&wake_early, 5);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the join was not given");
	zassert_true(is_stack_thread(wake_early.thread[4]), "the join's call came from elsewhere");
	zassert_false(wake_early.ready[4], "ready inside the call for the join");

	/* The removal: a leave, in the thread that removes the keyboard, the test's. */
	keyboard_down();
	wake_record_wait(&wake_early, 6);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the leave was not given");
	zassert_equal(wake_early.thread[5], self, "the removal's call came from another thread");
	zassert_false(wake_early.ready[5], "ready inside the call for the leave");

	/* Removed before the host configured it, the keyboard never joined: no leave. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	host_attach(&desc);
	keyboard_down();
	wake_record_wait(&wake_early, 6);
	zassert_equal(pnp_usb_keyboard_wait_change(K_NO_WAIT), -EAGAIN, "a change without a join");

	pnp_usb_keyboard_wake_listener(NULL, NULL);
}

ZTEST(usb_keyboard, test_15_wake_reports)
{
	const k_tid_t self = k_current_get();
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];

	/* Set after pnp_usb_keyboard_init(), with the record that it fills as its argument. */
	wake_record_reset(&wake_a);
	pnp_usb_keyboard_wake_listener(wake_listener, &wake_a);
	keyboard_up(&identity_a);
	wake_record_wait(&wake_a, 1);

	/* A report that the host takes: a call, in the stack's thread, then the result is there. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	wake_record_wait(&wake_a, 2);
	zassert_true(is_stack_thread(wake_a.thread[1]), "the report's call came from elsewhere");
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "no result after the report's call");

	/*
	 * A report that the host never polls, when it resets the bus: a call for
	 * the leave and one for the report, both in the stack's thread. Then the
	 * report's result is there: cancelled.
	 */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	zassert_equal(pnp_usb_keyboard_wait_sent(K_MSEC(100)), -EAGAIN);
	host_reset_bus();
	wake_record_wait(&wake_a, 4);
	zassert_true(is_stack_thread(wake_a.thread[2]), "a reset's call came from elsewhere");
	zassert_true(is_stack_thread(wake_a.thread[3]), "a reset's call came from elsewhere");
	zassert_equal(pnp_usb_keyboard_wait_sent(K_NO_WAIT), -ECANCELED,
		      "no cancellation after the report's call");

	host_set_address();
	host_set_configuration();
	wake_record_wait(&wake_a, 5);

	/*
	 * A report in flight when the keyboard is removed: the call for the report
	 * comes from the stack's thread and the call for the leave from the test's,
	 * in either order. Then the report's result is there: cancelled.
	 */
	zassert_ok(pnp_usb_keyboard_send(report_high));
	zassert_equal(pnp_usb_keyboard_wait_sent(K_MSEC(100)), -EAGAIN);
	keyboard_down();
	wake_record_wait(&wake_a, 7);
	zassert_true((is_stack_thread(wake_a.thread[5]) && (wake_a.thread[6] == self)) ||
			     ((wake_a.thread[5] == self) && is_stack_thread(wake_a.thread[6])),
		     "the removal's calls came from other threads");
	zassert_equal(pnp_usb_keyboard_wait_sent(K_NO_WAIT), -ECANCELED,
		      "no cancellation after the report's call");

	pnp_usb_keyboard_wake_listener(NULL, NULL);
}

ZTEST(usb_keyboard, test_16_wake_output_reports)
{
	static const uint8_t expected[] = {0x01U, 0x02U};
	uint8_t byte;

	wake_record_reset(&wake_a);
	pnp_usb_keyboard_wake_listener(wake_listener, &wake_a);
	keyboard_up(&identity_a);
	wake_record_wait(&wake_a, 1);
	leds_record_reset(&record_b);
	pnp_usb_keyboard_leds_listener(leds_listener, &record_b);

	/* An output report through either path goes to the listener of output reports only. */
	host_send_leds(0x01U);
	byte = 0x02U;
	host_set_report_leds(&byte, 1U);
	zassert_equal(host_get_leds(), 0x02U);
	leds_record_check(&record_b, expected, ARRAY_SIZE(expected));
	wake_record_wait(&wake_a, 1);

	pnp_usb_keyboard_leds_listener(NULL, NULL);
	pnp_usb_keyboard_wake_listener(NULL, NULL);
	keyboard_down();
}

ZTEST(usb_keyboard, test_17_wake_listener_changes)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];

	wake_record_reset(&wake_a);
	wake_record_reset(&wake_b);

	/* With no listener the changes and the reports' results are given all the same. */
	pnp_usb_keyboard_wake_listener(NULL, NULL);
	keyboard_up(&identity_a);
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)), "no change at the join");
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	/* Set while the keyboard is configured: the host sets the configuration again. */
	pnp_usb_keyboard_wake_listener(wake_listener, &wake_a);
	host_set_configuration();
	wake_record_wait(&wake_a, 2);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the changes were not given");

	/* Replaced, with another argument: the next calls go to the new listener only. */
	pnp_usb_keyboard_wake_listener(wake_listener, &wake_b);
	zassert_ok(pnp_usb_keyboard_send(report_release));
	host_poll_report(report);
	wake_record_wait(&wake_b, 1);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "no result after the report's call");
	host_reset_bus();
	wake_record_wait(&wake_b, 2);
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "the leave was not given");
	wake_record_wait(&wake_a, 2);

	/* Removed: no call, and the changes and the reports' results are given all the same. */
	pnp_usb_keyboard_wake_listener(NULL, NULL);
	host_set_address();
	host_set_configuration();
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)), "no change at the join");
	zassert_ok(pnp_usb_keyboard_send(report_high));
	host_poll_report(report);
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));
	keyboard_down();
	zassert_ok(pnp_usb_keyboard_wait_change(K_SECONDS(1)), "no change at the removal");
	wake_record_wait(&wake_a, 2);
	wake_record_wait(&wake_b, 2);
}

ZTEST(usb_keyboard, test_18_wake_order)
{
	struct usb_device_descriptor desc;
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];

	/* Addressed, not configured yet: the probe reads from the join on. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_keyboard_present(&identity_a));
	host_attach(&desc);
	(void)host_read_config();
	probe_reset();
	pnp_usb_keyboard_wake_listener(probe_listener, &probe_wake);

	/*
	 * The join of an addressed device. The probe finds the keyboard not yet
	 * ready, so it read inside the call, and the change already given.
	 */
	host_set_configuration();
	wake_record_wait(&probe.rec, 1);
	zassert_false(probe.rec.ready[0], "the probe read after the join's call");
	zassert_ok(probe.change[0], "the join's call came before its change was given");

	/* A report that the host takes: its result is there inside its call. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	wake_record_wait(&probe.rec, 2);
	zassert_equal(probe.change[1], -EAGAIN, "a change came with the report");
	zassert_ok(probe.sent[1], "the report's call came before its result was given");

	/*
	 * The host sets the configuration again with a report queued. Inside the
	 * calls for the leave and the join the probe finds each change given and
	 * the report still in flight, inside the call for the report its result.
	 */
	zassert_ok(pnp_usb_keyboard_send(report_high));
	host_set_configuration();
	wake_record_wait(&probe.rec, 5);
	zassert_ok(probe.change[2], "the leave's call came before its change was given");
	zassert_equal(probe.sent[2], -EAGAIN, "the report ended before the leave");
	zassert_ok(probe.change[3], "the join's call came before its change was given");
	zassert_equal(probe.sent[3], -EAGAIN, "the report ended before the join");
	zassert_equal(probe.change[4], -EAGAIN, "a change came with the report");
	zassert_equal(probe.sent[4], -ECANCELED,
		      "the report's call came before its result was given");

	/* The probe took every change and result. */
	zassert_equal(pnp_usb_keyboard_wait_change(K_NO_WAIT), -EAGAIN, "a change was left");
	zassert_ok(pnp_usb_keyboard_wait_sent(K_NO_WAIT), "a report is still in flight");

	/* Removed first: the probe must not read while this thread is in the library. */
	pnp_usb_keyboard_wake_listener(NULL, NULL);
	keyboard_down();
}

/* The host controller is on before any connect: before uhc_init() it drops the connect event. */
static void *usb_keyboard_setup(void)
{
	zassert_ok(uhc_init(uhc, host_event, NULL));
	zassert_ok(uhc_enable(uhc));

	/* Before init() has completed, present() refuses first, ahead of checking the identity. */
	zassert_equal(pnp_usb_keyboard_present(NULL), -EPERM);
	zassert_equal(pnp_usb_keyboard_present(&identity_a), -EPERM);

	/* The listener may be set before init(); case 11 shows that it is called. */
	pnp_usb_keyboard_leds_listener(leds_listener, &record_early);

	/* So may the listener of changes, which gives its record's semaphore; case 14 shows it. */
	zassert_ok(k_sem_init(&wake_early.called, 0U, K_SEM_MAX_LIMIT));
	zassert_ok(k_sem_init(&wake_a.called, 0U, K_SEM_MAX_LIMIT));
	zassert_ok(k_sem_init(&wake_b.called, 0U, K_SEM_MAX_LIMIT));
	zassert_ok(k_sem_init(&probe.rec.called, 0U, K_SEM_MAX_LIMIT));
	pnp_usb_keyboard_wake_listener(wake_listener, &wake_early);

	zassert_ok(pnp_usb_keyboard_init());

	return NULL;
}

/*
 * After every case. A case that failed may have left its transfer queued, the
 * keyboard presented or a report in flight. Nothing here asserts: after a
 * case, ztest takes a failed assertion for a critical error and stops the run.
 */
static void usb_keyboard_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (atomic_get(&req_queued) != 0) {
		/* Whether the transfer came back shows in req_queued below. */
		(void)uhc_ep_dequeue(uhc, req.xfer);
		(void)k_sem_take(&host_done, K_SECONDS(1));
	}

	/* A transfer that the host controller still holds is not freed under it. */
	if (atomic_get(&req_queued) == 0) {
		/* Freeing reports nothing that a hook could act on. */
		(void)host_free();
	}

	/* Only a case that failed leaves the keyboard presented: -EALREADY otherwise. */
	if (pnp_usb_keyboard_remove() == 0) {
		(void)k_sem_take(&host_removed, K_SECONDS(1));
	}

	/* The completion of a report in flight comes once the keyboard is off the bus. */
	(void)pnp_usb_keyboard_wait_sent(K_SECONDS(1));
	test_udev.addr = 0U;
}

ZTEST_SUITE(usb_keyboard, NULL, usb_keyboard_setup, NULL, usb_keyboard_after, NULL);
