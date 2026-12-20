/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The device library on Zephyr's virtual controller pair, with the test as the
 * USB host: it drives the virtual host controller through the controller
 * interface and has one transfer queued at a time, which it waits for. The
 * virtual bus has few packets, and a transfer that gets no reply uses them up,
 * so no transfer of the host is queued when the device leaves the bus or when
 * the host resets the bus. When a case fails with its transfer queued, the
 * after hook takes the transfer back and removes the set.
 *
 * The library and the keyboard are initialised once in an image, so the set-up
 * records what the library answers before each of them, and the first case
 * checks it. Each case presents a set and removes it again.
 *
 * In an image with the drive, the test's RAM disk carries the drive's name,
 * and the host talks to the drive through the Bulk-Only Transport of bot.c
 * over its bulk pipes. The last cases read what the library counts of the
 * host's command blocks and tells its listener, and what it tells its data
 * listener of each piece of data that a READ (10) or WRITE (10) moves. Those
 * log the calls of both listeners and of the disk in their order, on a disk
 * that a case may make larger than one buffer of the class, or failing. The
 * image without the drive checks the refusal of a set with it, and the image
 * with a second logical unit a presentation that fails.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_msc.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd_msg.h>
#include <zephyr/ztest.h>

#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_keyboard.h>

#include "bot.h"
#include "ram_disk.h"

/* Every wait polls once per millisecond and sleeps in between. */
#define WAIT_MS(cond, ms) WAIT_FOR((cond), (ms) * USEC_PER_MSEC, k_msleep(1))

/* The size of the virtual device's control packets. */
#define CONTROL_MPS 64U

/* The address that the host gives the device after each bus reset. */
#define TEST_ADDRESS 4U

/* The keyboard's interrupt IN endpoint. */
#define EP_IN 0x81U

/* bmRequestType: direction, type and recipient. */
#define REQTYPE_DEVICE_IN  0x80U
#define REQTYPE_DEVICE_OUT 0x00U
#define REQTYPE_IFACE_IN   0x81U

/* The one language of the strings, English (United States), as wIndex. */
#define LANGID_EN_US 0x0409U

/* The wLength of a GET_DESCRIPTOR: the device sends no more than it has. */
#define DESC_REQUEST_LENGTH 255U

/* The longest string descriptor: its header and two bytes per code unit. */
#define STRING_DESC_MAX (2U + (2U * PNP_USB_STR_MAX))

/* A function that the library does not know. */
#define FN_UNKNOWN BIT(2)

/* The ids of the two identities: test pairs of pid.codes, for private, in-house testing only. */
#define VID_A 0x1209U
#define PID_A 0x0001U
#define VID_B 0x1209U
#define PID_B 0x0002U

/* A string of an identity from an array of code units. */
#define STR_UNITS(array) {.chars = (array), .len = ARRAY_SIZE(array)}
/* A string of an identity from a UTF-16 literal, without its terminating NUL. */
#define STR_TEXT(array)  {.chars = (array), .len = ARRAY_SIZE(array) - 1U}

/* Units above 0x7E and below 0x20 among printable ones. */
static const uint16_t manufacturer_a[] = {
	'T', 'e', 's', 't', ' ', 0x00E9U, 0x007FU, 0x001FU, '~',
};
static const char manufacturer_a_sent[] = "Test ???~";
static const uint16_t product_a[] = u"Test device";
static const uint16_t serial_a[] = u"A0001";

static const uint16_t manufacturer_b[] = u"Second maker";
static const uint16_t product_b[] = u"Second device";
static const uint16_t serial_b[] = u"B0002";

static const struct pnp_usb_identity identity_a = {
	.vid = VID_A,
	.pid = PID_A,
	.manufacturer = STR_UNITS(manufacturer_a),
	.product = STR_TEXT(product_a),
	.serial = STR_TEXT(serial_a),
};

static const struct pnp_usb_identity identity_b = {
	.vid = VID_B,
	.pid = PID_B,
	.manufacturer = STR_TEXT(manufacturer_b),
	.product = STR_TEXT(product_b),
	.serial = STR_TEXT(serial_b),
};

/* identity_b as the keyboard library takes it. */
static const struct pnp_usb_keyboard_identity kb_identity_b = {
	.vid = VID_B,
	.pid = PID_B,
	.manufacturer = STR_TEXT(manufacturer_b),
	.product = STR_TEXT(product_b),
	.serial = STR_TEXT(serial_b),
};

/* Texts for a set with the drive. */
static const struct pnp_usb_drive_texts drive_texts = {
	.vendor = "Test",
	.product = "Test drive",
	.revision = "0001",
};

/* Left Shift and the key A. */
static const uint8_t report_press[PNP_USB_KEYBOARD_REPORT_SIZE] = {
	0x02U, 0x00U, 0x04U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
};

/*
 * The keyboard set's configuration as the host reads it: 41 bytes in all, one
 * interface, value 1, no string, bus-powered, 200 mA; interface 0 with two
 * endpoints, HID, boot subclass, keyboard protocol, no string; HID 1.11, no
 * country, one report descriptor of 65 bytes; the two interrupt endpoints, 8
 * bytes every 1 ms each.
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

/* Set while a case has the bus suspended, so that the after hook resumes it. */
static bool bus_suspended;

/* What the library answered in the set-up. */
static struct {
	/* Before pnp_usb_device_init(). */
	int present;
	int present_empty;
	int remove;
	uint32_t functions;
	/* pnp_usb_device_init(), twice. */
	int init;
	int init_again;
	/* A set with the keyboard before pnp_usb_keyboard_init(). */
	int present_keyboard;
} setup_seen;

/*
 * What present() and remove() of the device library and of the keyboard
 * answered in an interrupt or on the system work queue.
 */
struct calls_seen {
	bool context;
	int present;
	int remove;
	int keyboard_present;
	int keyboard_remove;
};

static struct calls_seen isr_seen;
static struct calls_seen work_seen;
static K_SEM_DEFINE(calls_done, 0, 1);

/* What the listener saw: one bit per message type, the last configuration value, the calls. */
static atomic_t listener_types;
static atomic_t listener_config;
static atomic_t listener_calls;
/* Set if the listener ever ran outside the system work queue. */
static atomic_t listener_elsewhere;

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

/* The result of the queued transfer once it comes back, or -EAGAIN. */
static int host_wait(k_timeout_t timeout)
{
	if (k_sem_take(&host_done, timeout) != 0) {
		return -EAGAIN;
	}

	return host_done_err;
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
 * Runs a control transfer to the address in test_udev. With bit 7 of
 * bmRequestType set, the data stage, if any, goes to the host into a buffer of
 * wLength bytes, and up to @p size of its bytes go to @p data and their number
 * to @p len. Otherwise the request has no data stage. Returns the transfer's
 * result, -EPIPE for a stall.
 */
static int host_control(const uint8_t setup[8], uint8_t *const data, const size_t size,
			size_t *const len)
{
	/* Bit 7 of bmRequestType: the data stage goes to the host. */
	const bool to_host = (setup[0] & 0x80U) != 0U;
	const uint16_t length = sys_get_le16(&setup[6]);
	int err;

	host_alloc((to_host && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT,
		   to_host ? length : 0U);
	memcpy(req.xfer->setup_pkt, setup, 8U);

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

	return host_control(setup, data, size, len);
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
	zassert_ok(host_control(setup, NULL, 0U, NULL), "Set Address failed");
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
	zassert_ok(host_control(setup, NULL, 0U, NULL), "Set Configuration failed");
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

/* Reads the string at @p index and checks it against @p sent, one unit per character. */
static void host_check_string(const uint8_t index, const char *const sent)
{
	const size_t n = strlen(sent);
	uint8_t desc[STRING_DESC_MAX];
	size_t len;

	zassert_not_equal(index, 0U, "the string has no index");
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

/* Presents the keyboard set with @p id; the host resets the bus and addresses the device. */
static void device_attach(const struct pnp_usb_identity *const id,
			  struct usb_device_descriptor *const desc)
{
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, id, NULL));
	host_attach(desc);
	zassert_equal(sys_le16_to_cpu(desc->idVendor), id->vid);
	zassert_equal(sys_le16_to_cpu(desc->idProduct), id->pid);
}

/* Presents the keyboard set with @p id, and the host enumerates and configures it. */
static void device_up(const struct pnp_usb_identity *const id,
		      struct usb_device_descriptor *const desc)
{
	device_attach(id, desc);
	(void)host_read_config();
	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
}

/* Removes the set; nothing of the host is queued, and the host sees the device go. */
static void device_down(void)
{
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued before the removal");
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_device_remove());
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	test_udev.addr = 0U;
}

/* Takes every event given so far. */
static void events_drain(void)
{
	while (pnp_usb_device_wait_event(K_NO_WAIT) == 0) {
	}
}

/* present() and remove() of both libraries, from an interrupt: a kernel timer's expiry. */
static void calls_in_isr(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr_seen.context = k_is_in_isr();
	isr_seen.present = pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_b, NULL);
	isr_seen.remove = pnp_usb_device_remove();
	isr_seen.keyboard_present = pnp_usb_keyboard_present(&kb_identity_b);
	isr_seen.keyboard_remove = pnp_usb_keyboard_remove();
	k_sem_give(&calls_done);
}

static K_TIMER_DEFINE(calls_timer, calls_in_isr, NULL);

/* present() and remove() of both libraries, from the system work queue. */
static void calls_in_work(struct k_work *work)
{
	ARG_UNUSED(work);

	work_seen.context = k_current_get() == k_work_queue_thread_get(&k_sys_work_q);
	work_seen.present = pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_b, NULL);
	work_seen.remove = pnp_usb_device_remove();
	work_seen.keyboard_present = pnp_usb_keyboard_present(&kb_identity_b);
	work_seen.keyboard_remove = pnp_usb_keyboard_remove();
	k_sem_give(&calls_done);
}

static K_WORK_DEFINE(calls_work, calls_in_work);

/*
 * The refusals of an interrupt and of the system work queue. Each comes
 * first, before -EALREADY and -EBUSY, whatever is presented.
 */
static void check_calls_refused(void)
{
	k_sem_reset(&calls_done);
	k_timer_start(&calls_timer, K_MSEC(1), K_NO_WAIT);
	zassert_ok(k_sem_take(&calls_done, K_SECONDS(1)), "the timer did not expire");
	zassert_true(isr_seen.context, "the timer's expiry ran outside an interrupt");
	zassert_equal(isr_seen.present, -EPERM, "present() in an interrupt: %d", isr_seen.present);
	zassert_equal(isr_seen.remove, -EPERM, "remove() in an interrupt: %d", isr_seen.remove);
	zassert_equal(isr_seen.keyboard_present, -EPERM, "keyboard present() in an interrupt: %d",
		      isr_seen.keyboard_present);
	zassert_equal(isr_seen.keyboard_remove, -EPERM, "keyboard remove() in an interrupt: %d",
		      isr_seen.keyboard_remove);

	k_sem_reset(&calls_done);
	zassert_true(k_work_submit(&calls_work) >= 0);
	zassert_ok(k_sem_take(&calls_done, K_SECONDS(1)), "the work item did not run");
	zassert_true(work_seen.context, "the work item ran outside the system work queue");
	zassert_equal(work_seen.present, -EPERM, "present() on the work queue: %d",
		      work_seen.present);
	zassert_equal(work_seen.remove, -EPERM, "remove() on the work queue: %d", work_seen.remove);
	zassert_equal(work_seen.keyboard_present, -EPERM,
		      "keyboard present() on the work queue: %d", work_seen.keyboard_present);
	zassert_equal(work_seen.keyboard_remove, -EPERM, "keyboard remove() on the work queue: %d",
		      work_seen.keyboard_remove);
}

/* Runs on the system work queue: it only records. */
static void test_listener(const struct usbd_msg *msg)
{
	if (k_current_get() != k_work_queue_thread_get(&k_sys_work_q)) {
		(void)atomic_set(&listener_elsewhere, 1);
	}

	if (msg->type == USBD_MSG_CONFIGURATION) {
		(void)atomic_set(&listener_config, msg->status);
	}

	(void)atomic_or(&listener_types, BIT(msg->type));
	(void)atomic_inc(&listener_calls);
}

static bool listener_saw(const enum usbd_msg_type type)
{
	return (atomic_get(&listener_types) & BIT(type)) != 0;
}

ZTEST(usb_device, test_01_refusals)
{
	const uint16_t too_long[PNP_USB_STR_MAX + 1U] = {'x'};
	struct pnp_usb_identity bad = identity_a;

	/* Before init nothing is presented, and nothing can be: init comes before the set. */
	zassert_equal(setup_seen.present, -EPERM);
	zassert_equal(setup_seen.present_empty, -EPERM);
	zassert_equal(setup_seen.remove, -EALREADY);
	zassert_equal(setup_seen.functions, 0U);
	zassert_ok(setup_seen.init);
	zassert_equal(setup_seen.init_again, -EALREADY);
	/* A set with the keyboard before the keyboard's init. */
	zassert_equal(setup_seen.present_keyboard, -EPERM);

	check_calls_refused();

	/* Empty and unknown sets, and, in an image without it, the drive. */
	zassert_equal(pnp_usb_device_present(0U, &identity_a, NULL), -EINVAL);
	zassert_equal(pnp_usb_device_present(FN_UNKNOWN, &identity_a, NULL), -EINVAL);
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD | FN_UNKNOWN, &identity_a, NULL),
		      -EINVAL);
	if (!IS_ENABLED(CONFIG_PNP_USB_DEVICE_DRIVE)) {
		zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, &drive_texts),
			      -ENOTSUP);
		zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE,
						     &identity_a, &drive_texts),
			      -ENOTSUP);
	}

	/* Identities that cannot be presented. */
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, NULL, NULL), -EINVAL);
	bad.product.chars = too_long;
	bad.product.len = ARRAY_SIZE(too_long);
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &bad, NULL), -EINVAL);
	bad.product = identity_a.product;
	bad.serial.chars = NULL;
	bad.serial.len = 1U;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &bad, NULL), -EINVAL);

	/* Nothing is presented. */
	zassert_equal(pnp_usb_device_remove(), -EALREADY);
	zassert_equal(pnp_usb_device_functions(), 0U);
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_a));
	zassert_false(pnp_usb_device_configured());
	zassert_false(pnp_usb_device_suspended());

	/* One set at a time, and a refusal leaves the set presented. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL));
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_b, NULL), -EBUSY);
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &bad, NULL), -EINVAL);
	check_calls_refused();
	zassert_equal(pnp_usb_device_functions(), PNP_USB_FN_KEYBOARD);
	zassert_true(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_a));
	zassert_false(
		pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE, &identity_a));
	zassert_false(pnp_usb_device_is_presented(0U, &identity_a));
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_b));
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, NULL));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");

	device_down();
	zassert_equal(pnp_usb_device_functions(), 0U);
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_a));
}

ZTEST(usb_device, test_02_keyboard_set)
{
	struct usb_device_descriptor desc;
	uint8_t rdesc[sizeof(expected_rdesc) + 8U];
	uint8_t setup[8];
	uint8_t lang[4];
	size_t len;

	device_attach(&identity_a, &desc);

	/* The class triple 0/0/0, the stack's release number and the string indexes. */
	zassert_equal(desc.bLength, sizeof(desc));
	zassert_equal(desc.bDescriptorType, USB_DESC_DEVICE);
	zassert_equal(sys_le16_to_cpu(desc.bcdDevice), USB_BCD_DRN, "bcdDevice 0x%04x",
		      sys_le16_to_cpu(desc.bcdDevice));
	zassert_equal(desc.bDeviceClass, 0U);
	zassert_equal(desc.bDeviceSubClass, 0U);
	zassert_equal(desc.bDeviceProtocol, 0U);
	zassert_equal(desc.bNumConfigurations, 1U);
	zassert_not_equal(desc.iSerialNumber, 0U, "the serial number string has no index");
	zassert_true((desc.iManufacturer != 0U) && (desc.iProduct != 0U), "a string index is 0");
	zassert_true((desc.iManufacturer != desc.iProduct) &&
			     (desc.iManufacturer != desc.iSerialNumber) &&
			     (desc.iProduct != desc.iSerialNumber),
		     "two strings share an index");

	/* String 0, the language, then the three strings, units outside 0x20 to 0x7E as '?'. */
	zassert_ok(host_get_descriptor(USB_DESC_STRING, 0U, 0U, lang, sizeof(lang), &len));
	zassert_equal(len, sizeof(lang));
	zassert_equal(sys_get_le16(&lang[2]), LANGID_EN_US);
	host_check_string(desc.iManufacturer, manufacturer_a_sent);
	host_check_string(desc.iProduct, "Test device");
	host_check_string(desc.iSerialNumber, "A0001");

	/* One configuration with one interface, the keyboard's, as interface 0. */
	len = host_read_config();
	zassert_equal(len, sizeof(expected_config), "configuration of %zu bytes", len);
	zassert_mem_equal(config_desc, expected_config, sizeof(expected_config));

	/* The report descriptor comes from the interface, which the stack serves configured. */
	host_set_configuration();
	setup_make(setup, REQTYPE_IFACE_IN, USB_SREQ_GET_DESCRIPTOR,
		   (uint16_t)(USB_DESC_HID_REPORT << 8), 0U, sizeof(rdesc));
	zassert_ok(host_control(setup, rdesc, sizeof(rdesc), &len));
	zassert_equal(len, sizeof(expected_rdesc), "report descriptor of %zu bytes", len);
	zassert_mem_equal(rdesc, expected_rdesc, sizeof(expected_rdesc));

	device_down();
}

ZTEST(usb_device, test_03_configured)
{
	struct usb_device_descriptor desc;

	/* Addressed is not configured. */
	device_attach(&identity_a, &desc);
	(void)host_read_config();
	zassert_false(pnp_usb_device_configured(), "configured before Set Configuration");
	zassert_false(pnp_usb_keyboard_ready(NULL));

	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard is not ready when configured");

	/* The stack keeps its state over a removal, the predicate does not. */
	device_down();
	zassert_false(pnp_usb_device_configured(), "configured after the removal");
	zassert_false(pnp_usb_keyboard_ready(NULL));

	/*
	 * The removal took the keyboard's interface out of the configuration, a
	 * change for pnp_usb_keyboard_wait_change(). A refused call leaves it.
	 */
	check_calls_refused();
	zassert_ok(pnp_usb_keyboard_wait_change(K_NO_WAIT), "a refused call dropped the change");

	/* The next presentation starts without the last presentation's configuration. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL));
	zassert_false(pnp_usb_device_configured(), "configured at the presentation");
	host_attach(&desc);
	(void)host_read_config();
	zassert_false(pnp_usb_device_configured(), "configured before Set Configuration");
	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");

	device_down();
	zassert_false(pnp_usb_device_configured(), "configured after the removal");
}

ZTEST(usb_device, test_04_events)
{
	struct usb_device_descriptor desc;
	atomic_val_t calls;

	(void)atomic_clear(&listener_types);
	(void)atomic_clear(&listener_config);
	(void)atomic_clear(&listener_elsewhere);
	pnp_usb_device_set_listener(test_listener);
	events_drain();

	/* A presentation is an event of its own. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL));
	zassert_ok(pnp_usb_device_wait_event(K_NO_WAIT), "the presentation gave no event");

	/* The host's bus reset reaches the listener. */
	host_attach(&desc);
	zassert_true(WAIT_MS(listener_saw(USBD_MSG_RESET), 1000), "the listener saw no reset");
	(void)host_read_config();

	/* Set Configuration: an event, the configuration's value, and the predicate. */
	events_drain();
	host_set_configuration();
	zassert_ok(pnp_usb_device_wait_event(K_SECONDS(1)), "no event after Set Configuration");
	zassert_true(WAIT_MS(listener_saw(USBD_MSG_CONFIGURATION), 1000),
		     "the listener saw no configuration");
	zassert_equal(atomic_get(&listener_config), 1, "configuration %ld",
		      (long)atomic_get(&listener_config));
	zassert_true(pnp_usb_device_configured());

	/* A removal is an event of its own. */
	events_drain();
	device_down();
	zassert_ok(pnp_usb_device_wait_event(K_NO_WAIT), "the removal gave no event");

	/* Without the listener, the messages still give events. */
	pnp_usb_device_set_listener(NULL);
	calls = atomic_get(&listener_calls);
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	events_drain();
	zassert_ok(uhc_bus_reset(uhc));
	zassert_ok(pnp_usb_device_wait_event(K_SECONDS(1)), "the bus reset gave no event");
	zassert_equal(atomic_get(&listener_calls), calls, "a removed listener was called");
	zassert_equal(atomic_get(&listener_elsewhere), 0,
		      "the listener ran outside the system work queue");
	device_down();

	/* With nothing to come, the wait ends at its timeout. */
	events_drain();
	zassert_equal(pnp_usb_device_wait_event(K_MSEC(50)), -EAGAIN);
}

ZTEST(usb_device, test_05_identity_change)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	struct usb_device_descriptor desc;
	uint16_t bcd_a;

	device_up(&identity_a, &desc);
	bcd_a = sys_le16_to_cpu(desc.bcdDevice);
	host_check_string(desc.iSerialNumber, "A0001");
	device_down();

	/* Another identity, in a stack that the presentation started afresh. */
	device_up(&identity_b, &desc);
	zassert_equal(sys_le16_to_cpu(desc.bcdDevice), bcd_a, "bcdDevice 0x%04x, was 0x%04x",
		      sys_le16_to_cpu(desc.bcdDevice), bcd_a);
	zassert_equal(desc.bDeviceClass, 0U);
	host_check_string(desc.iManufacturer, "Second maker");
	host_check_string(desc.iProduct, "Second device");
	host_check_string(desc.iSerialNumber, "B0002");
	zassert_true(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_b));
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity_a));

	/* The keyboard works with the new identity. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	device_down();
}

ZTEST(usb_device, test_06_suspended)
{
	struct usb_device_descriptor desc;

	zassert_false(pnp_usb_device_suspended());
	zassert_false(pnp_usb_keyboard_suspended());

	device_up(&identity_a, &desc);
	zassert_false(pnp_usb_device_suspended());
	zassert_ok(uhc_bus_suspend(uhc));
	bus_suspended = true;
	zassert_true(WAIT_MS(pnp_usb_device_suspended(), 1000), "no suspend seen");
	zassert_true(pnp_usb_keyboard_suspended());

	/* With no set presented nothing is suspended, whatever the stack still holds. */
	device_down();
	zassert_false(pnp_usb_device_suspended());
	zassert_false(pnp_usb_keyboard_suspended());

	/* The host's bus reset after the next presentation ends the suspension. */
	device_attach(&identity_a, &desc);
	bus_suspended = false;
	zassert_true(WAIT_MS(!pnp_usb_device_suspended(), 1000), "suspended after the bus reset");
	zassert_false(pnp_usb_keyboard_suspended());

	device_down();
}

/* The drive's cases and what only they use: an image without the drive builds none of it. */
#if defined(CONFIG_PNP_USB_DEVICE_DRIVE)

#define FN_BOTH (PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE)

/* bmRequestType of CLEAR_FEATURE to an endpoint, and of a class request from an interface. */
#define REQTYPE_ENDPOINT_OUT   0x02U
#define REQTYPE_CLASS_IFACE_IN 0xA1U

/* The mass storage class's request for its highest logical unit number. */
#define REQ_GET_MAX_LUN 0xFEU

/* The drive's interface and bulk endpoints: alone, and after the keyboard's in the set of both. */
#define DRIVE_IFACE       0U
#define DRIVE_EP_IN       0x81U
#define DRIVE_EP_OUT      0x01U
#define BOTH_DRIVE_IFACE  1U
#define BOTH_DRIVE_EP_IN  0x82U
#define BOTH_DRIVE_EP_OUT 0x02U

/*
 * The host's longest bulk transfer, a multiple of the bulk packet size. Its
 * buffers come from a heap of CONFIG_UHC_BUF_POOL_SIZE bytes that keeps its
 * own records in those bytes, so a buffer of the whole pool does not fit: the
 * host moves at most half of the pool at a time.
 */
#define HOST_XFER_MAX 512U
BUILD_ASSERT(HOST_XFER_MAX <= (CONFIG_UHC_BUF_POOL_SIZE / 2U),
	     "the host's transfers do not fit in its buffer pool");

/* A READ (10) or WRITE (10) of the whole disk fills the class's one buffer exactly. */
#define DISK_BLOCKS ((uint16_t)RAM_DISK_SECTOR_COUNT)
BUILD_ASSERT(RAM_DISK_SIZE == CONFIG_USBD_MSC_SCSI_BUFFER_SIZE,
	     "the disk is not one buffer of the class");

#if defined(CONFIG_TEST_USB_DEVICE_SECOND_LUN)
/* Beside the library's logical unit, in a class with room for one. */
BUILD_ASSERT(CONFIG_USBD_MSC_LUNS_PER_INSTANCE == 1, "the class has room for a second unit");
USBD_DEFINE_MSC_LUN(second, "SECOND", "Test", "Second", "0001");
#endif

/* identity_a as the keyboard library takes it. */
static const struct pnp_usb_keyboard_identity kb_identity_a = {
	.vid = VID_A,
	.pid = PID_A,
	.manufacturer = STR_UNITS(manufacturer_a),
	.product = STR_TEXT(product_a),
	.serial = STR_TEXT(serial_a),
};

/* drive_texts as INQUIRY returns them: each text padded with spaces to its length. */
static const char vendor_sent[] = "Test    ";
static const char product_sent[] = "Test drive      ";
static const char revision_sent[] = "0001";

/* Texts that the drive stores truncated, with '?' for a control character, and padded. */
static const struct pnp_usb_drive_texts drive_texts_b = {
	.vendor = "Second vendor",
	.product = "Drive\ttwo",
	.revision = "2",
};

static const char vendor_b_sent[] = "Second v";
static const char product_b_sent[] = "Drive?two       ";
static const char revision_b_sent[] = "2   ";

/*
 * The drive set's configuration as the host reads it: 32 bytes in all, one
 * interface, value 1, no string, bus-powered, 200 mA; interface 0 with two
 * endpoints, mass storage, SCSI transparent command set, Bulk-Only Transport,
 * no string; bulk IN 0x81 and bulk OUT 0x01 of 64 bytes.
 */
static const uint8_t expected_drive_config[] = {
	0x09, 0x02, 0x20, 0x00, 0x01, 0x01, 0x00, 0x80, 0x64, /* Configuration */
	0x09, 0x04, 0x00, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00, /* Interface 0 */
	0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,             /* Bulk IN 0x81 */
	0x07, 0x05, 0x01, 0x02, 0x40, 0x00, 0x00,             /* Bulk OUT 0x01 */
};

/*
 * The set of both: 64 bytes in all, two interfaces; the keyboard's interface
 * 0 as in the keyboard set, then the drive's as interface 1, on bulk IN 0x82
 * and bulk OUT 0x02.
 */
static const uint8_t expected_both_config[] = {
	0x09, 0x02, 0x40, 0x00, 0x02, 0x01, 0x00, 0x80, 0x64, /* Configuration */
	0x09, 0x04, 0x00, 0x00, 0x02, 0x03, 0x01, 0x01, 0x00, /* Interface 0 */
	0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, 0x41, 0x00, /* HID */
	0x07, 0x05, 0x81, 0x03, 0x08, 0x00, 0x01,             /* Interrupt IN 0x81 */
	0x07, 0x05, 0x01, 0x03, 0x08, 0x00, 0x01,             /* Interrupt OUT 0x01 */
	0x09, 0x04, 0x01, 0x00, 0x02, 0x08, 0x06, 0x50, 0x00, /* Interface 1 */
	0x07, 0x05, 0x82, 0x02, 0x40, 0x00, 0x00,             /* Bulk IN 0x82 */
	0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,             /* Bulk OUT 0x02 */
};

BUILD_ASSERT(sizeof(expected_both_config) <= sizeof(config_desc),
	     "the host's copy of the configuration is too small for the set of both");

/* The data of a READ (10) or WRITE (10) of the whole disk. */
static uint8_t drive_data[RAM_DISK_SIZE];

/* One bulk OUT transfer of the host. */
static int pipe_out(const uint8_t ep, const uint8_t *const data, const size_t len)
{
	int err;

	host_alloc(ep, len);
	net_buf_add_mem(req.buf, data, len);
	host_enqueue();
	err = host_finish();
	zassert_ok(host_free());

	return err;
}

/* One bulk IN transfer of the host. */
static int pipe_in(const uint8_t ep, uint8_t *const data, const size_t size, size_t *const len)
{
	int err;

	host_alloc(ep, size);
	host_enqueue();
	err = host_finish();
	*len = req.buf->len;
	memcpy(data, req.buf->data, req.buf->len);
	zassert_ok(host_free());

	return err;
}

static int pipe_clear_halt(const uint8_t ep)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_ENDPOINT_OUT, USB_SREQ_CLEAR_FEATURE, USB_SFS_ENDPOINT_HALT, ep,
		   0U);

	return host_control(setup, NULL, 0U, NULL);
}

static const struct bot_pipes host_pipes = {
	.out = pipe_out,
	.in = pipe_in,
	.clear_halt = pipe_clear_halt,
};

/* The drive's one logical unit; its tag runs on from command to command. */
static struct bot_lun drive_lun = {
	.pipes = &host_pipes,
	.xfer_max = HOST_XFER_MAX,
};

/* The logical unit on the bulk endpoints of the set presented. */
static struct bot_lun *drive_on(const uint8_t ep_in, const uint8_t ep_out)
{
	drive_lun.ep_in = ep_in;
	drive_lun.ep_out = ep_out;
	drive_lun.lun = 0U;

	return &drive_lun;
}

/* Presents @p functions; the host resets the bus, addresses the device and checks its ids. */
static void set_attach(const uint32_t functions, const struct pnp_usb_identity *const id,
		       const struct pnp_usb_drive_texts *const texts,
		       struct usb_device_descriptor *const desc)
{
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_present(functions, id, texts), "set 0x%x not presented",
		   (unsigned int)functions);
	host_attach(desc);
	zassert_equal(sys_le16_to_cpu(desc->idVendor), id->vid);
	zassert_equal(sys_le16_to_cpu(desc->idProduct), id->pid);
}

/*
 * What every set shows in its device descriptor: the stack's release number,
 * the class triple 0/0/0, one configuration, and the identity's strings, the
 * serial number among them.
 */
static void check_device(const struct usb_device_descriptor *const desc,
			 const char *const manufacturer, const char *const product,
			 const char *const serial)
{
	zassert_equal(sys_le16_to_cpu(desc->bcdDevice), USB_BCD_DRN, "bcdDevice 0x%04x",
		      sys_le16_to_cpu(desc->bcdDevice));
	zassert_equal(desc->bDeviceClass, 0U);
	zassert_equal(desc->bDeviceSubClass, 0U);
	zassert_equal(desc->bDeviceProtocol, 0U);
	zassert_equal(desc->bNumConfigurations, 1U);
	zassert_not_equal(desc->iSerialNumber, 0U, "the serial number string has no index");
	host_check_string(desc->iManufacturer, manufacturer);
	host_check_string(desc->iProduct, product);
	host_check_string(desc->iSerialNumber, serial);
}

/* Reads the configuration and compares it with the @p len bytes of @p expected. */
static void check_config(const uint8_t *const expected, const size_t len)
{
	const size_t got = host_read_config();

	zassert_equal(got, len, "configuration of %zu bytes", got);
	zassert_mem_equal(config_desc, expected, len);
}

/* The class's GET_MAX_LUN on the drive's interface @p iface. */
static uint8_t host_get_max_lun(const uint8_t iface)
{
	uint8_t max_lun = 0xFFU;
	uint8_t setup[8];
	size_t len;

	setup_make(setup, REQTYPE_CLASS_IFACE_IN, REQ_GET_MAX_LUN, 0U, iface, sizeof(max_lun));
	zassert_ok(host_control(setup, &max_lun, sizeof(max_lun), &len), "GET_MAX_LUN failed");
	zassert_equal(len, sizeof(max_lun), "GET_MAX_LUN of %zu bytes", len);

	return max_lun;
}

/* TEST UNIT READY, which has no data stage; returns bCSWStatus. */
static uint8_t drive_test_unit_ready(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_test_unit_ready(cb);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_NONE, NULL, 0U, &res),
		   "TEST UNIT READY: no valid status");
	zassert_equal(res.residue, 0U, "TEST UNIT READY: residue %u", (unsigned int)res.residue);

	return res.status;
}

/* REQUEST SENSE of the whole fixed-format sense data. */
static void drive_request_sense(struct bot_lun *const lun, uint8_t sense[BOT_SENSE_LEN])
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_request_sense(cb, BOT_SENSE_LEN);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, sense, BOT_SENSE_LEN, &res),
		   "REQUEST SENSE: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "REQUEST SENSE: status %u", res.status);
	zassert_equal(res.moved, BOT_SENSE_LEN, "REQUEST SENSE: %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "REQUEST SENSE: residue %u", (unsigned int)res.residue);
	zassert_equal(sense[BOT_SENSE_RESPONSE], BOT_SENSE_CURRENT, "sense response code 0x%02x",
		      sense[BOT_SENSE_RESPONSE]);
}

/* INQUIRY: a removable direct-access unit, with the texts as the drive stored them. */
static void drive_check_inquiry(struct bot_lun *const lun, const char *const vendor,
				const char *const product, const char *const revision)
{
	uint8_t data[BOT_INQUIRY_LEN];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_inquiry(cb, sizeof(data));

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, data, sizeof(data), &res),
		   "INQUIRY: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "INQUIRY: status %u", res.status);
	zassert_equal(res.moved, sizeof(data), "INQUIRY: %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "INQUIRY: residue %u", (unsigned int)res.residue);

	zassert_equal(data[0], 0x00U, "peripheral 0x%02x", data[0]);
	zassert_equal(data[1], 0x80U, "not removable: 0x%02x", data[1]);
	zassert_mem_equal(&data[BOT_INQUIRY_VENDOR], vendor, PNP_USB_DRIVE_VENDOR_LEN);
	zassert_mem_equal(&data[BOT_INQUIRY_PRODUCT], product, PNP_USB_DRIVE_PRODUCT_LEN);
	zassert_mem_equal(&data[BOT_INQUIRY_REVISION], revision, PNP_USB_DRIVE_REVISION_LEN);
}

/* READ (10) of the whole disk into drive_data: the command passes and moves every byte. */
static void drive_read(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read(cb, 0U, DISK_BLOCKS);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, drive_data, sizeof(drive_data), &res),
		   "READ (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ (10): status %u", res.status);
	zassert_equal(res.moved, sizeof(drive_data), "READ (10): %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "READ (10): residue %u", (unsigned int)res.residue);
}

/* WRITE (10) of drive_data over the whole disk: the command passes and moves every byte. */
static void drive_write(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_write(cb, 0U, DISK_BLOCKS);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_OUT, drive_data, sizeof(drive_data), &res),
		   "WRITE (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "WRITE (10): status %u", res.status);
	zassert_equal(res.moved, sizeof(drive_data), "WRITE (10): %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "WRITE (10): residue %u", (unsigned int)res.residue);
}

/*
 * READ (10), with @p dir BOT_DIR_IN, or WRITE (10) of the whole disk while it
 * has no medium: the device fails the command and halts the pipe of the data
 * stage before a byte moves, so the residue is the whole length.
 */
static void drive_check_no_medium(struct bot_lun *const lun, const enum bot_dir dir)
{
	const char *const name = (dir == BOT_DIR_IN) ? "READ (10)" : "WRITE (10)";
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = (dir == BOT_DIR_IN) ? bot_cb_read(cb, 0U, DISK_BLOCKS)
						  : bot_cb_write(cb, 0U, DISK_BLOCKS);

	zassert_ok(bot_command(lun, cb, cb_len, dir, drive_data, sizeof(drive_data), &res),
		   "%s: no valid status", name);
	zassert_equal(res.status, BOT_STATUS_FAILED, "%s: status %u", name, res.status);
	zassert_true(res.stalled, "%s: the data stage was not halted", name);
	zassert_equal(res.moved, 0U, "%s: %zu bytes", name, res.moved);
	zassert_equal(res.residue, sizeof(drive_data), "%s: residue %u", name,
		      (unsigned int)res.residue);
}

ZTEST(usb_device, test_07_drive_refusals)
{
	struct pnp_usb_drive_texts texts = drive_texts;
	struct pnp_usb_identity no_serial = identity_a;

	k_sem_reset(&host_connected);

	/* A set with the drive has a serial number, with or without the code units' array. */
	no_serial.serial.chars = NULL;
	no_serial.serial.len = 0U;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &no_serial, &drive_texts), -EINVAL);
	zassert_equal(pnp_usb_device_present(FN_BOTH, &no_serial, &drive_texts), -EINVAL);
	no_serial.serial.chars = serial_a;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &no_serial, &drive_texts), -EINVAL);
	zassert_equal(pnp_usb_device_present(FN_BOTH, &no_serial, &drive_texts), -EINVAL);

	/* And it has its three texts. */
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, NULL), -EINVAL);
	zassert_equal(pnp_usb_device_present(FN_BOTH, &identity_a, NULL), -EINVAL);
	texts.vendor = NULL;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, &texts), -EINVAL);
	texts = drive_texts;
	texts.product = NULL;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, &texts), -EINVAL);
	texts = drive_texts;
	texts.revision = NULL;
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, &texts), -EINVAL);

	/* Nothing was presented, and the device stayed off the bus. */
	zassert_equal(pnp_usb_device_functions(), 0U);
	zassert_equal(k_sem_take(&host_connected, K_MSEC(100)), -EAGAIN,
		      "the host saw a device connect");

	/* The keyboard set needs no serial number. */
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &no_serial, NULL));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	device_down();
}

ZTEST(usb_device, test_08_drive_set)
{
	struct usb_device_descriptor desc;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	set_attach(PNP_USB_FN_DRIVE, &identity_a, &drive_texts, &desc);
	check_device(&desc, manufacturer_a_sent, "Test device", "A0001");

	/* One interface, the drive's: mass storage over the Bulk-Only Transport. */
	check_config(expected_drive_config, sizeof(expected_drive_config));

	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_equal(pnp_usb_device_functions(), PNP_USB_FN_DRIVE);
	zassert_true(pnp_usb_device_is_presented(PNP_USB_FN_DRIVE, &identity_a));
	zassert_false(pnp_usb_device_is_presented(FN_BOTH, &identity_a));
	zassert_equal(host_get_max_lun(DRIVE_IFACE), 0U, "more than one logical unit");

	/* The keyboard is not in the set, and neither presents nor removes another. */
	zassert_false(pnp_usb_keyboard_is_presented(&kb_identity_a));
	zassert_false(pnp_usb_keyboard_ready(NULL));
	zassert_equal(pnp_usb_keyboard_present(&kb_identity_a), -EBUSY);
	zassert_equal(pnp_usb_keyboard_remove(), -EBUSY);
	zassert_equal(pnp_usb_device_functions(), PNP_USB_FN_DRIVE);
	zassert_true(pnp_usb_device_configured());

	device_down();
}

ZTEST(usb_device, test_09_drive_commands)
{
	uint8_t capacity[BOT_CAPACITY_LEN];
	struct usb_device_descriptor desc;
	uint8_t sense[BOT_SENSE_LEN];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	size_t cb_len;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x11U);
	set_attach(PNP_USB_FN_DRIVE, &identity_a, &drive_texts, &desc);
	(void)host_read_config();
	host_set_configuration();
	lun = drive_on(DRIVE_EP_IN, DRIVE_EP_OUT);

	drive_check_inquiry(lun, vendor_sent, product_sent, revision_sent);

	/* TEST UNIT READY follows the disk's status, and the sense tells why it failed. */
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	ram_disk_set_status(DISK_STATUS_NOMEDIA);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_FAILED, "ready without a medium");
	drive_request_sense(lun, sense);
	zassert_equal(sense[BOT_SENSE_KEY] & BOT_SENSE_KEY_MASK, BOT_SENSE_NOT_READY,
		      "sense key 0x%02x", sense[BOT_SENSE_KEY]);
	zassert_equal(sense[BOT_SENSE_ASC], BOT_ASC_NO_MEDIUM, "ASC 0x%02x", sense[BOT_SENSE_ASC]);
	zassert_equal(sense[BOT_SENSE_ASCQ], 0x00U, "ASCQ 0x%02x", sense[BOT_SENSE_ASCQ]);

	/* READ (10) and WRITE (10) fail too without a medium, and the sense tells why. */
	drive_check_no_medium(lun, BOT_DIR_IN);
	drive_request_sense(lun, sense);
	zassert_equal(sense[BOT_SENSE_ASC], BOT_ASC_NO_MEDIUM, "after READ (10): ASC 0x%02x",
		      sense[BOT_SENSE_ASC]);
	drive_check_no_medium(lun, BOT_DIR_OUT);
	drive_request_sense(lun, sense);
	zassert_equal(sense[BOT_SENSE_ASC], BOT_ASC_NO_MEDIUM, "after WRITE (10): ASC 0x%02x",
		      sense[BOT_SENSE_ASC]);
	ram_disk_set_status(DISK_STATUS_OK);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready, medium back");

	/* The capacity: the last block's address and the block length. */
	cb_len = bot_cb_read_capacity(cb);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, capacity, sizeof(capacity), &res));
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ CAPACITY (10): status %u", res.status);
	zassert_equal(res.moved, sizeof(capacity));
	zassert_equal(sys_get_be32(&capacity[0]), RAM_DISK_SECTOR_COUNT - 1U);
	zassert_equal(sys_get_be32(&capacity[4]), RAM_DISK_SECTOR_SIZE);

	/* The whole disk in each direction, in transfers of HOST_XFER_MAX bytes. */
	drive_read(lun);
	zassert_mem_equal(drive_data, ram_disk_data(), sizeof(drive_data));

	for (size_t i = 0U; i < sizeof(drive_data); i++) {
		drive_data[i] = (uint8_t)~ram_disk_data()[i];
	}

	drive_write(lun);
	zassert_mem_equal(ram_disk_data(), drive_data, sizeof(drive_data));
	memset(drive_data, 0, sizeof(drive_data));
	drive_read(lun);
	zassert_mem_equal(drive_data, ram_disk_data(), sizeof(drive_data));

	device_down();
}

ZTEST(usb_device, test_10_both_set)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	uint8_t rdesc[sizeof(expected_rdesc) + 8U];
	struct usb_device_descriptor desc;
	const size_t if_off = sizeof(struct usb_cfg_descriptor);
	struct bot_lun *lun;
	uint8_t setup[8];
	size_t len;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	set_attach(FN_BOTH, &identity_b, &drive_texts_b, &desc);
	check_device(&desc, "Second maker", "Second device", "B0002");

	/* The keyboard is interface 0, as in the keyboard set; the drive comes after it. */
	check_config(expected_both_config, sizeof(expected_both_config));
	zassert_mem_equal(&config_desc[if_off], &expected_config[if_off],
			  sizeof(expected_config) - if_off,
			  "the keyboard's interface differs from the keyboard set's");

	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard is not ready when configured");
	zassert_true(pnp_usb_device_is_presented(FN_BOTH, &identity_b));
	zassert_true(pnp_usb_keyboard_is_presented(&kb_identity_b));

	/* The same report descriptor as in the keyboard set. */
	setup_make(setup, REQTYPE_IFACE_IN, USB_SREQ_GET_DESCRIPTOR,
		   (uint16_t)(USB_DESC_HID_REPORT << 8), 0U, sizeof(rdesc));
	zassert_ok(host_control(setup, rdesc, sizeof(rdesc), &len));
	zassert_equal(len, sizeof(expected_rdesc), "report descriptor of %zu bytes", len);
	zassert_mem_equal(rdesc, expected_rdesc, sizeof(expected_rdesc));

	/* Both functions work side by side. */
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	zassert_equal(host_get_max_lun(BOTH_DRIVE_IFACE), 0U, "more than one logical unit");
	lun = drive_on(BOTH_DRIVE_EP_IN, BOTH_DRIVE_EP_OUT);
	drive_check_inquiry(lun, vendor_b_sent, product_b_sent, revision_b_sent);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");

	/* The keyboard does not remove a set that holds the drive. */
	zassert_equal(pnp_usb_keyboard_remove(), -EBUSY);
	zassert_equal(pnp_usb_device_functions(), FN_BOTH);

	device_down();
}

/* One set of the cycle: presented, enumerated, configured, and each of its functions answers. */
static void cycle_step(const uint32_t functions, const uint8_t *const config, const size_t len,
		       uint16_t *const bcd)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	const bool keyboard = (functions & PNP_USB_FN_KEYBOARD) != 0U;
	const bool drive = (functions & PNP_USB_FN_DRIVE) != 0U;
	struct usb_device_descriptor desc;

	set_attach(functions, &identity_a, drive ? &drive_texts : NULL, &desc);

	/* The first set gives the release number that every other set repeats. */
	if (*bcd == 0U) {
		*bcd = sys_le16_to_cpu(desc.bcdDevice);
	}

	zassert_equal(sys_le16_to_cpu(desc.bcdDevice), *bcd, "set 0x%x: bcdDevice 0x%04x",
		      (unsigned int)functions, sys_le16_to_cpu(desc.bcdDevice));
	host_check_string(desc.iSerialNumber, "A0001");
	check_config(config, len);

	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "set 0x%x not configured",
		     (unsigned int)functions);
	zassert_equal(pnp_usb_device_functions(), functions);
	zassert_equal(pnp_usb_keyboard_ready(NULL), keyboard);
	zassert_equal(pnp_usb_keyboard_is_presented(&kb_identity_a), keyboard);

	if (keyboard) {
		zassert_ok(pnp_usb_keyboard_send(report_press));
		host_poll_report(report);
		zassert_mem_equal(report, report_press, sizeof(report));
		zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));
	}

	if (drive) {
		struct bot_lun *const lun = keyboard ? drive_on(BOTH_DRIVE_EP_IN, BOTH_DRIVE_EP_OUT)
						     : drive_on(DRIVE_EP_IN, DRIVE_EP_OUT);

		zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED,
			      "set 0x%x: the drive is not ready", (unsigned int)functions);
	}

	device_down();
}

ZTEST(usb_device, test_11_cycle)
{
	uint16_t bcd = 0U;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	cycle_step(PNP_USB_FN_KEYBOARD, expected_config, sizeof(expected_config), &bcd);
	cycle_step(FN_BOTH, expected_both_config, sizeof(expected_both_config), &bcd);
	cycle_step(PNP_USB_FN_DRIVE, expected_drive_config, sizeof(expected_drive_config), &bcd);

	/* None: the device is off the bus, and nothing is presented or configured. */
	k_sem_reset(&host_connected);
	zassert_equal(pnp_usb_device_functions(), 0U);
	zassert_false(pnp_usb_device_configured());
	zassert_false(pnp_usb_keyboard_ready(NULL));
	zassert_equal(pnp_usb_device_remove(), -EALREADY);
	zassert_equal(k_sem_take(&host_connected, K_MSEC(100)), -EAGAIN,
		      "the host saw a device connect");

	cycle_step(PNP_USB_FN_KEYBOARD, expected_config, sizeof(expected_config), &bcd);
}

ZTEST(usb_device, test_12_drain)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	struct usb_device_descriptor desc;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	size_t cb_len;
	size_t moved;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	/*
	 * The case runs cooperatively at the class thread's priority, so the class
	 * thread runs only while the case waits.
	 */
	zassert_equal(k_thread_priority_get(k_current_get()), CONFIG_SYSTEM_WORKQUEUE_PRIORITY,
		      "the ztest thread runs at priority %d",
		      k_thread_priority_get(k_current_get()));

	ram_disk_fill(0x5AU);
	set_attach(PNP_USB_FN_DRIVE, &identity_a, &drive_texts, &desc);
	(void)host_read_config();
	host_set_configuration();
	lun = drive_on(DRIVE_EP_IN, DRIVE_EP_OUT);

	/*
	 * A READ (10) of the whole disk: the class queues its one buffer with all
	 * of it. The host reads one transfer, so that the buffer is known to be
	 * queued, and leaves the rest of the data stage unread.
	 */
	cb_len = bot_cb_read(cb, 0U, DISK_BLOCKS);
	zassert_ok(bot_send_cbw(lun, cb, cb_len, BOT_DIR_IN, sizeof(drive_data)));
	zassert_ok(bot_data_in(lun, drive_data, HOST_XFER_MAX, &moved));
	zassert_equal(moved, HOST_XFER_MAX, "%zu bytes of the data stage", moved);
	zassert_mem_equal(drive_data, ram_disk_data(), HOST_XFER_MAX);

	/*
	 * The removal cancels the buffer, which the class takes back in its own
	 * thread. The presentation comes at once, before that thread has run:
	 * only the presentation's sleep before the shutdown lets it run.
	 */
	k_sem_reset(&host_removed);
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_device_remove());
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the drive go");

	/* The run goes on: the keyboard set enumerates and types. */
	host_attach(&desc);
	check_config(expected_config, sizeof(expected_config));
	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));
	device_down();

	/* And the drive reads the whole disk again. */
	set_attach(PNP_USB_FN_DRIVE, &identity_a, &drive_texts, &desc);
	(void)host_read_config();
	host_set_configuration();
	lun = drive_on(DRIVE_EP_IN, DRIVE_EP_OUT);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	drive_read(lun);
	zassert_mem_equal(drive_data, ram_disk_data(), sizeof(drive_data));
	device_down();
}

ZTEST(usb_device, test_13_failed_presentation)
{
	uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE];
	struct usb_device_descriptor desc;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	/* The image defines two logical units, and the class has room for one. */
	k_sem_reset(&host_connected);
	zassert_equal(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity_a, &drive_texts), -ENOMEM);
	zassert_equal(pnp_usb_device_present(FN_BOTH, &identity_a, &drive_texts), -ENOMEM);

	/* Nothing is presented, and the device stayed off the bus. */
	zassert_equal(pnp_usb_device_functions(), 0U);
	zassert_false(pnp_usb_device_is_presented(PNP_USB_FN_DRIVE, &identity_a));
	zassert_false(pnp_usb_device_configured());
	zassert_equal(pnp_usb_device_remove(), -EALREADY);
	zassert_equal(k_sem_take(&host_connected, K_MSEC(100)), -EAGAIN,
		      "the host saw a device connect");

	/* The next presentation starts clean: the keyboard set enumerates and types. */
	set_attach(PNP_USB_FN_KEYBOARD, &identity_a, NULL, &desc);
	check_config(expected_config, sizeof(expected_config));
	host_set_configuration();
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_ok(pnp_usb_keyboard_send(report_press));
	host_poll_report(report);
	zassert_mem_equal(report, report_press, sizeof(report));
	zassert_ok(pnp_usb_keyboard_wait_sent(K_SECONDS(1)));

	device_down();
}

/* The class's thread, which the class defines with K_THREAD_DEFINE() under this name. */
extern const k_tid_t usbd_msc;

/*
 * What the two storage listeners heard: for each, its calls and those for a
 * READ (10) or WRITE (10). And the command count that the latest call read, and
 * whether a call ran outside the class's thread.
 */
static atomic_t storage_calls[2];
static atomic_t storage_read_writes[2];
static atomic_t storage_seen_commands;
static atomic_t storage_elsewhere;

/* Runs in the class's thread: it only records. */
static void storage_record(const size_t listener, const bool read_write)
{
	struct pnp_usb_device_storage_stats stats;

	if (k_current_get() != usbd_msc) {
		(void)atomic_set(&storage_elsewhere, 1);
	}

	pnp_usb_device_storage_stats(&stats);
	(void)atomic_set(&storage_seen_commands, (atomic_val_t)stats.commands);
	(void)atomic_inc(&storage_calls[listener]);
	if (read_write) {
		(void)atomic_inc(&storage_read_writes[listener]);
	}
}

static void storage_listener_a(bool read_write)
{
	storage_record(0U, read_write);
}

static void storage_listener_b(bool read_write)
{
	storage_record(1U, read_write);
}

/*
 * What the counts added since @p last, which then takes them: @p commands
 * command blocks, @p read_writes of them READ (10) or WRITE (10), the latest
 * between @p start and now. A step without a command block leaves the uptime of
 * the latest as it was.
 */
static void storage_check(struct pnp_usb_device_storage_stats *const last, const uint32_t commands,
			  const uint32_t read_writes, const int64_t start, const char *const step)
{
	struct pnp_usb_device_storage_stats now;
	const int64_t end = k_uptime_get();

	pnp_usb_device_storage_stats(&now);
	zassert_equal(now.commands - last->commands, commands, "%s: %u command blocks", step,
		      (unsigned int)(now.commands - last->commands));
	zassert_equal(now.read_writes - last->read_writes, read_writes, "%s: %u reads and writes",
		      step, (unsigned int)(now.read_writes - last->read_writes));

	if (commands == 0U) {
		zassert_equal(now.last_ms, last->last_ms, "%s: the uptime of the latest moved",
			      step);
	} else {
		zassert_true((now.last_ms >= start) && (now.last_ms <= end),
			     "%s: the latest command block came outside the step", step);
	}

	*last = now;
}

/* What each listener heard in all: its calls, and those for a READ (10) or WRITE (10). */
static void storage_heard(const atomic_val_t a_calls, const atomic_val_t a_read_writes,
			  const atomic_val_t b_calls, const atomic_val_t b_read_writes,
			  const char *const step)
{
	zassert_equal(atomic_get(&storage_calls[0]), a_calls, "%s: listener a called %ld times",
		      step, (long)atomic_get(&storage_calls[0]));
	zassert_equal(atomic_get(&storage_read_writes[0]), a_read_writes,
		      "%s: listener a heard %ld reads and writes", step,
		      (long)atomic_get(&storage_read_writes[0]));
	zassert_equal(atomic_get(&storage_calls[1]), b_calls, "%s: listener b called %ld times",
		      step, (long)atomic_get(&storage_calls[1]));
	zassert_equal(atomic_get(&storage_read_writes[1]), b_read_writes,
		      "%s: listener b heard %ld reads and writes", step,
		      (long)atomic_get(&storage_read_writes[1]));
}

/* SYNCHRONIZE CACHE (10), sent without a data stage: the class refuses it. */
static void drive_unknown_command(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_synchronize_cache(cb);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_NONE, NULL, 0U, &res),
		   "SYNCHRONIZE CACHE (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_FAILED, "SYNCHRONIZE CACHE (10): status %u",
		      res.status);
}

/* READ (10) cut to 6 bytes, sent without a data stage: the class refuses the block. */
static void drive_read_cut(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read_cut(cb);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_NONE, NULL, 0U, &res),
		   "READ (10) of 6 bytes: no valid status");
	zassert_equal(res.status, BOT_STATUS_FAILED, "READ (10) of 6 bytes: status %u", res.status);
}

/* READ (10) of the whole disk padded to 12 bytes: the command passes and moves every byte. */
static void drive_read_padded(struct bot_lun *const lun)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read_padded(cb, 0U, DISK_BLOCKS);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, drive_data, sizeof(drive_data), &res),
		   "READ (10) of 12 bytes: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ (10) of 12 bytes: status %u",
		      res.status);
	zassert_equal(res.moved, sizeof(drive_data), "READ (10) of 12 bytes: %zu bytes", res.moved);
}

/* Presents the drive set; the host enumerates and configures it. */
static struct bot_lun *storage_drive_up(void)
{
	struct usb_device_descriptor desc;

	set_attach(PNP_USB_FN_DRIVE, &identity_a, &drive_texts, &desc);
	(void)host_read_config();
	host_set_configuration();

	return drive_on(DRIVE_EP_IN, DRIVE_EP_OUT);
}

ZTEST(usb_device, test_14_storage_counts)
{
	struct pnp_usb_device_storage_stats last;
	struct bot_lun *lun;
	uint32_t sectors;
	int64_t before;
	int64_t start;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	/* The counts run on from the cases before: each step checks what it added. */
	pnp_usb_device_storage_stats(&last);

	/* Enumeration, configuration and the class's request count nothing. */
	start = k_uptime_get();
	lun = storage_drive_up();
	zassert_equal(host_get_max_lun(DRIVE_IFACE), 0U, "more than one logical unit");
	storage_check(&last, 0U, 0U, start, "enumeration");

	/* TEST UNIT READY moves no data: a command block, but no read or write. */
	start = k_uptime_get();
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	storage_check(&last, 1U, 0U, start, "TEST UNIT READY");

	/* READ (10) and WRITE (10) count as both. */
	start = k_uptime_get();
	drive_read(lun);
	storage_check(&last, 1U, 1U, start, "READ (10)");
	start = k_uptime_get();
	drive_write(lun);
	storage_check(&last, 1U, 1U, start, "WRITE (10)");

	/* A command that the class refuses counts too. */
	start = k_uptime_get();
	drive_unknown_command(lun);
	storage_check(&last, 1U, 0U, start, "SYNCHRONIZE CACHE (10)");

	/* So do READ (10) and WRITE (10) that find no medium, each as a read or write. */
	ram_disk_set_status(DISK_STATUS_NOMEDIA);
	start = k_uptime_get();
	drive_check_no_medium(lun, BOT_DIR_IN);
	drive_check_no_medium(lun, BOT_DIR_OUT);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_FAILED, "ready without a medium");
	storage_check(&last, 3U, 2U, start, "without a medium");
	ram_disk_set_status(DISK_STATUS_OK);

	/*
	 * The class takes READ (10) at 10 bytes, or padded to 12. Cut to 6 bytes,
	 * the block is a command that the class refuses, and no read.
	 */
	start = k_uptime_get();
	drive_read_cut(lun);
	storage_check(&last, 1U, 0U, start, "READ (10) of 6 bytes");
	start = k_uptime_get();
	drive_read_padded(lun);
	storage_check(&last, 1U, 1U, start, "READ (10) of 12 bytes");

	/* After a sleep of a tick at least, the next command block has a later uptime. */
	before = last.last_ms;
	k_msleep(1);
	start = k_uptime_get();
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready, medium back");
	storage_check(&last, 1U, 0U, start, "TEST UNIT READY after a sleep");
	zassert_true(last.last_ms > before, "the uptime of the latest did not move");

	/*
	 * The device's own calls of the disk do not pass through the class: none
	 * counts. The sector goes through drive_data, as the test's stack is small.
	 */
	start = k_uptime_get();
	zassert_equal(disk_access_status(CONFIG_PNP_USB_DEVICE_DISK), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(CONFIG_PNP_USB_DEVICE_DISK, DISK_IOCTL_GET_SECTOR_COUNT,
				     &sectors));
	zassert_ok(disk_access_read(CONFIG_PNP_USB_DEVICE_DISK, drive_data, 0U, 1U));
	zassert_ok(disk_access_write(CONFIG_PNP_USB_DEVICE_DISK, drive_data, 0U, 1U));
	zassert_ok(disk_access_ioctl(CONFIG_PNP_USB_DEVICE_DISK, DISK_IOCTL_CTRL_SYNC, NULL));
	storage_check(&last, 0U, 0U, start, "the device's calls");

	/* Nothing resets the counts: a removal and a new presentation add nothing. */
	device_down();
	lun = storage_drive_up();
	storage_check(&last, 0U, 0U, start, "a new presentation");
	start = k_uptime_get();
	drive_read(lun);
	storage_check(&last, 1U, 1U, start, "READ (10) after it");

	device_down();
}

ZTEST(usb_device, test_15_storage_listener)
{
	struct pnp_usb_device_storage_stats last;
	struct bot_lun *lun;
	int64_t start;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	for (size_t i = 0U; i < ARRAY_SIZE(storage_calls); i++) {
		(void)atomic_clear(&storage_calls[i]);
		(void)atomic_clear(&storage_read_writes[i]);
	}

	(void)atomic_clear(&storage_elsewhere);
	lun = storage_drive_up();

	/*
	 * One call for each command block, refused or not, which tells a READ (10)
	 * or WRITE (10) from the others. It comes after the counts include the
	 * block.
	 */
	pnp_usb_device_storage_listener(storage_listener_a);
	pnp_usb_device_storage_stats(&last);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	storage_heard(1, 0, 0, 0, "TEST UNIT READY");
	zassert_equal((uint32_t)atomic_get(&storage_seen_commands), last.commands + 1U,
		      "the listener read the counts without its command block");
	drive_read(lun);
	storage_heard(2, 1, 0, 0, "READ (10)");
	drive_write(lun);
	storage_heard(3, 2, 0, 0, "WRITE (10)");
	drive_unknown_command(lun);
	storage_heard(4, 2, 0, 0, "SYNCHRONIZE CACHE (10)");
	pnp_usb_device_storage_stats(&last);
	zassert_equal((uint32_t)atomic_get(&storage_seen_commands), last.commands,
		      "the listener read the counts without its command block");

	/* A second listener replaces the first. */
	pnp_usb_device_storage_listener(storage_listener_b);
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	drive_read(lun);
	storage_heard(4, 2, 2, 1, "after the replacement");

	/* Removed, no listener hears the command blocks, which still count. */
	pnp_usb_device_storage_listener(NULL);
	pnp_usb_device_storage_stats(&last);
	start = k_uptime_get();
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	drive_write(lun);
	storage_check(&last, 2U, 1U, start, "without a listener");
	storage_heard(4, 2, 2, 1, "without a listener");

	/* A listener set again hears the command blocks after it. */
	pnp_usb_device_storage_listener(storage_listener_a);
	drive_read(lun);
	storage_heard(5, 3, 2, 1, "the first listener again");

	zassert_equal(atomic_get(&storage_elsewhere), 0,
		      "a listener ran outside the class's thread");

	pnp_usb_device_storage_listener(NULL);
	device_down();
}

/*
 * The class moves the data of a READ (10) or WRITE (10) in pieces of at most
 * its one buffer, which the whole disk fills exactly (see DISK_BLOCKS): a
 * piece is RAM_DISK_SIZE bytes, and the large disk takes three.
 */
#define DATA_PIECE   RAM_DISK_SIZE
#define DATA_PIECES  (RAM_DISK_LARGE_SIZE / DATA_PIECE)
#define LARGE_BLOCKS ((uint16_t)RAM_DISK_LARGE_SECTOR_COUNT)
BUILD_ASSERT(DATA_PIECES == 3U, "the calls that the cases expect are those of three pieces");
BUILD_ASSERT(!IS_ENABLED(CONFIG_USBD_MSC_DOUBLE_BUFFERING),
	     "the paced read expects the class to read into one buffer");

/*
 * The paced read's pause before each piece: long enough for the class's
 * thread to make every call that it would make, and longer than a tick, so
 * that an uptime taken in a call would differ from its command block's.
 */
#define DATA_PAUSE_MS 20
BUILD_ASSERT(DATA_PAUSE_MS > (MSEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC),
	     "the pause is not longer than a tick");

/*
 * The calls that a data case watches, in their order, a letter each: 'C' for
 * the first listener's call of a command block, 'A' or 'B' for a data
 * listener's call, and the disk's RAM_DISK_OP_READ, RAM_DISK_OP_WRITE and
 * RAM_DISK_OP_SYNC. The calls past DATA_LOG_MAX are counted but not kept.
 */
#define DATA_LOG_MAX 32U
static char data_log[DATA_LOG_MAX + 1U];
static atomic_t data_log_len;

/*
 * What the two data listeners heard: the calls of each, the command count that
 * the latest call read, and whether a call ran outside the class's thread.
 */
static atomic_t data_calls[2];
static atomic_t data_seen_commands;
static atomic_t data_elsewhere;

/* From the class's thread, and from the test's for the device's own calls of the disk. */
static void data_log_add(const char letter)
{
	const atomic_val_t at = atomic_inc(&data_log_len);

	if (at < (atomic_val_t)DATA_LOG_MAX) {
		data_log[at] = letter;
	}
}

static void data_log_clear(void)
{
	(void)atomic_clear(&data_log_len);
	memset(data_log, 0, sizeof(data_log));
}

/* Compares the calls since the last check with @p expected, then clears the log. */
static void data_log_check(const char *const expected, const char *const step)
{
	zassert_true(atomic_get(&data_log_len) <= (atomic_val_t)DATA_LOG_MAX, "%s: %ld calls", step,
		     (long)atomic_get(&data_log_len));
	zassert_str_equal(data_log, expected, "%s: the calls were \"%s\"", step, data_log);
	data_log_clear();
}

/* Runs in the class's thread: it only records. */
static void data_record(const size_t listener, const char letter)
{
	struct pnp_usb_device_storage_stats stats;

	if (k_current_get() != usbd_msc) {
		(void)atomic_set(&data_elsewhere, 1);
	}

	pnp_usb_device_storage_stats(&stats);
	(void)atomic_set(&data_seen_commands, (atomic_val_t)stats.commands);
	(void)atomic_inc(&data_calls[listener]);
	data_log_add(letter);
}

static void data_listener_a(void)
{
	data_record(0U, 'A');
}

static void data_listener_b(void)
{
	data_record(1U, 'B');
}

/* The first listener of the data cases, which logs each command block. */
static void data_command_block(bool read_write)
{
	ARG_UNUSED(read_write);

	data_log_add('C');
}

/* The disk's observer, which logs each of its reads, writes and syncs. */
static void data_disk_call(char op)
{
	data_log_add(op);
}

/*
 * Starts a data case on a clean record: the first listener logs the command
 * blocks, @p listener hears the data, and the disk's observer logs its calls.
 */
static void data_watch(void (*const listener)(void))
{
	for (size_t i = 0U; i < ARRAY_SIZE(data_calls); i++) {
		(void)atomic_clear(&data_calls[i]);
	}

	(void)atomic_clear(&data_seen_commands);
	(void)atomic_clear(&data_elsewhere);
	data_log_clear();
	pnp_usb_device_storage_listener(data_command_block);
	pnp_usb_device_storage_data_listener(listener);
	ram_disk_set_observer(data_disk_call);
}

/* What each data listener heard in all, every call in the class's thread. */
static void data_heard(const atomic_val_t a_calls, const atomic_val_t b_calls,
		       const char *const step)
{
	zassert_equal(atomic_get(&data_calls[0]), a_calls, "%s: data listener a called %ld times",
		      step, (long)atomic_get(&data_calls[0]));
	zassert_equal(atomic_get(&data_calls[1]), b_calls, "%s: data listener b called %ld times",
		      step, (long)atomic_get(&data_calls[1]));
	zassert_equal(atomic_get(&data_elsewhere), 0,
		      "%s: a data listener ran outside the class's thread", step);
}

/* READ (10) of the block at @p lba into drive_data: the command passes with the block's bytes. */
static void data_read_block(struct bot_lun *const lun, const uint32_t lba)
{
	const uint32_t len = RAM_DISK_SECTOR_SIZE;
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read(cb, lba, 1U);

	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, drive_data, len, &res),
		   "READ (10) of one block: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ (10) of one block: status %u",
		      res.status);
	zassert_equal(res.moved, len, "READ (10) of one block: %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "READ (10) of one block: residue %u",
		      (unsigned int)res.residue);
	zassert_mem_equal(drive_data, &ram_disk_data()[lba * RAM_DISK_SECTOR_SIZE], len);
}

/* The host takes piece @p piece of a READ (10) of the large disk, and compares it with the disk. */
static void data_take_piece(struct bot_lun *const lun, const size_t piece)
{
	size_t moved;

	zassert_ok(bot_data_in(lun, drive_data, DATA_PIECE, &moved), "piece %zu not taken", piece);
	zassert_equal(moved, DATA_PIECE, "piece %zu: %zu bytes", piece, moved);
	zassert_mem_equal(drive_data, &ram_disk_data()[piece * DATA_PIECE], DATA_PIECE,
			  "piece %zu differs from the disk", piece);
}

/* The status of a command of the large disk: it passed, and moved every byte. */
static void data_check_passed(struct bot_lun *const lun, const char *const step)
{
	struct bot_result res;

	zassert_ok(bot_receive_csw(lun, &res), "%s: no valid status", step);
	zassert_equal(res.status, BOT_STATUS_PASSED, "%s: status %u", step, res.status);
	zassert_equal(res.residue, 0U, "%s: residue %u", step, (unsigned int)res.residue);
}

/* READ (10) of the whole large disk, which the host takes a piece at a time. */
static void data_read_large(struct bot_lun *const lun)
{
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read(cb, 0U, LARGE_BLOCKS);

	zassert_ok(bot_send_cbw(lun, cb, cb_len, BOT_DIR_IN, RAM_DISK_LARGE_SIZE));

	for (size_t piece = 0U; piece < DATA_PIECES; piece++) {
		data_take_piece(lun, piece);
	}

	data_check_passed(lun, "READ (10) of the large disk");
}

/* What the writes give piece @p piece: other bytes than the fill's and the other pieces'. */
static void data_fill_piece(const size_t piece)
{
	for (size_t i = 0U; i < DATA_PIECE; i++) {
		drive_data[i] = (uint8_t)((i * 3U) + (piece * 0x55U) + 0x0FU);
	}
}

/* WRITE (10) of the block at @p lba: the command passes, and the block lands on the disk. */
static void data_write_block(struct bot_lun *const lun, const uint32_t lba)
{
	const uint32_t len = RAM_DISK_SECTOR_SIZE;
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_write(cb, lba, 1U);

	data_fill_piece(0U);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_OUT, drive_data, len, &res),
		   "WRITE (10) of one block: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "WRITE (10) of one block: status %u",
		      res.status);
	zassert_equal(res.moved, len, "WRITE (10) of one block: %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "WRITE (10) of one block: residue %u",
		      (unsigned int)res.residue);
	zassert_mem_equal(&ram_disk_data()[lba * RAM_DISK_SECTOR_SIZE], drive_data, len);
}

/* WRITE (10) over the whole large disk, which the host sends a piece at a time. */
static void data_write_large(struct bot_lun *const lun)
{
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_write(cb, 0U, LARGE_BLOCKS);
	size_t moved;

	zassert_ok(bot_send_cbw(lun, cb, cb_len, BOT_DIR_OUT, RAM_DISK_LARGE_SIZE));

	for (size_t piece = 0U; piece < DATA_PIECES; piece++) {
		data_fill_piece(piece);
		zassert_ok(bot_data_out(lun, drive_data, DATA_PIECE, &moved), "piece %zu not sent",
			   piece);
		zassert_equal(moved, DATA_PIECE, "piece %zu: %zu bytes", piece, moved);
	}

	data_check_passed(lun, "WRITE (10) of the large disk");

	for (size_t piece = 0U; piece < DATA_PIECES; piece++) {
		data_fill_piece(piece);
		zassert_mem_equal(&ram_disk_data()[piece * DATA_PIECE], drive_data, DATA_PIECE,
				  "piece %zu did not land on the disk", piece);
	}
}

ZTEST(usb_device, test_16_data_read)
{
	struct pnp_usb_device_storage_stats last;
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	size_t cb_len;
	int64_t start;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x21U);
	ram_disk_set_large(true);
	lun = storage_drive_up();
	data_watch(data_listener_a);

	/*
	 * One block is one piece: one call, after the command block's and after
	 * the class has read the piece from the disk. The listener reads the
	 * counts with the command block in them, and the piece counts nothing.
	 */
	pnp_usb_device_storage_stats(&last);
	start = k_uptime_get();
	data_read_block(lun, 1U);
	data_heard(1, 0, "READ (10) of one block");
	data_log_check("CrA", "READ (10) of one block");
	storage_check(&last, 1U, 1U, start, "READ (10) of one block");
	zassert_equal((uint32_t)atomic_get(&data_seen_commands), last.commands,
		      "the data listener read the counts without the command block");

	/* The whole large disk is three pieces: a call after each is read. */
	TC_PRINT("READ (10) of %u bytes in pieces of %u bytes: %u pieces\n", RAM_DISK_LARGE_SIZE,
		 DATA_PIECE, DATA_PIECES);
	start = k_uptime_get();
	data_read_large(lun);
	data_heard((atomic_val_t)(1U + DATA_PIECES), 0, "READ (10) of three pieces");
	data_log_check("CrArArA", "READ (10) of three pieces");
	storage_check(&last, 1U, 1U, start, "READ (10) of three pieces");

	/*
	 * A piece that the disk fails to read reaches the host as no data. The
	 * class's function returns nothing for it, and the call comes all the same.
	 */
	ram_disk_set_failing(true);
	cb_len = bot_cb_read(cb, 0U, DISK_BLOCKS);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, drive_data, sizeof(drive_data), &res),
		   "READ (10) that the disk fails: no valid status");
	zassert_equal(res.moved, 0U, "READ (10) that the disk fails: %zu bytes", res.moved);
	zassert_equal(res.residue, sizeof(drive_data), "READ (10) that the disk fails: residue %u",
		      (unsigned int)res.residue);
	data_heard((atomic_val_t)(2U + DATA_PIECES), 0, "READ (10) that the disk fails");
	data_log_check("CrA", "READ (10) that the disk fails");
	ram_disk_set_failing(false);

	pnp_usb_device_storage_data_listener(NULL);
	device_down();
}

ZTEST(usb_device, test_17_data_read_paced)
{
	struct pnp_usb_device_storage_stats last;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	atomic_val_t calls;
	size_t cb_len;
	int64_t start;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x32U);
	ram_disk_set_large(true);
	lun = storage_drive_up();
	data_watch(data_listener_a);

	pnp_usb_device_storage_stats(&last);
	start = k_uptime_get();
	cb_len = bot_cb_read(cb, 0U, LARGE_BLOCKS);
	zassert_ok(bot_send_cbw(lun, cb, cb_len, BOT_DIR_IN, RAM_DISK_LARGE_SIZE));

	/*
	 * The class reads a piece into its one buffer as soon as the buffer is
	 * free: the first right after the command block, each next one once the
	 * host has taken the one before. So it is a piece ahead of the host until
	 * the last, and a call comes for each piece read. The host pauses before
	 * each piece, so that the class makes every call that it would make by
	 * then. The pieces count nothing and leave the uptime of the command
	 * block as it was.
	 */
	for (size_t taken = 0U; taken <= DATA_PIECES; taken++) {
		const atomic_val_t expected = (atomic_val_t)MIN(taken + 1U, DATA_PIECES);

		(void)WAIT_MS(atomic_get(&data_calls[0]) >= expected, 1000);
		k_msleep(DATA_PAUSE_MS);
		calls = atomic_get(&data_calls[0]);
		TC_PRINT("paced READ (10): %zu of %u pieces taken, %ld data calls\n", taken,
			 DATA_PIECES, (long)calls);
		zassert_equal(calls, expected, "%zu pieces taken: %ld data calls", taken,
			      (long)calls);

		if (taken == 0U) {
			storage_check(&last, 1U, 1U, start, "paced READ (10), its command block");
		} else {
			storage_check(&last, 0U, 0U, start, "paced READ (10), a piece");
		}

		if (taken < DATA_PIECES) {
			data_take_piece(lun, taken);
		}
	}

	data_check_passed(lun, "paced READ (10)");
	data_log_check("CrArArA", "paced READ (10)");
	storage_check(&last, 0U, 0U, start, "paced READ (10), its status");

	pnp_usb_device_storage_data_listener(NULL);
	device_down();
}

ZTEST(usb_device, test_18_data_write)
{
	struct pnp_usb_device_storage_stats last;
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	size_t cb_len;
	int64_t start;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x43U);
	ram_disk_set_large(true);
	lun = storage_drive_up();
	data_watch(data_listener_a);

	/*
	 * One block is one piece: one call, after the class has written the
	 * piece and, as it is the last, synchronised the disk.
	 */
	pnp_usb_device_storage_stats(&last);
	start = k_uptime_get();
	data_write_block(lun, 2U);
	data_heard(1, 0, "WRITE (10) of one block");
	data_log_check("CwsA", "WRITE (10) of one block");
	storage_check(&last, 1U, 1U, start, "WRITE (10) of one block");

	/* The whole large disk is three pieces: a call after each, the last after the sync. */
	TC_PRINT("WRITE (10) of %u bytes in pieces of %u bytes: %u pieces\n", RAM_DISK_LARGE_SIZE,
		 DATA_PIECE, DATA_PIECES);
	start = k_uptime_get();
	data_write_large(lun);
	data_heard((atomic_val_t)(1U + DATA_PIECES), 0, "WRITE (10) of three pieces");
	data_log_check("CwAwAwsA", "WRITE (10) of three pieces");
	storage_check(&last, 1U, 1U, start, "WRITE (10) of three pieces");

	/*
	 * A piece that the disk fails to write fails the command. The class's
	 * function returns nothing for it, and the call comes all the same, after
	 * the sync that the class makes regardless.
	 */
	ram_disk_set_failing(true);
	cb_len = bot_cb_write(cb, 0U, DISK_BLOCKS);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_OUT, drive_data, sizeof(drive_data), &res),
		   "WRITE (10) that the disk fails: no valid status");
	zassert_equal(res.status, BOT_STATUS_FAILED, "WRITE (10) that the disk fails: status %u",
		      res.status);
	data_heard((atomic_val_t)(2U + DATA_PIECES), 0, "WRITE (10) that the disk fails");
	data_log_check("CwsA", "WRITE (10) that the disk fails");
	ram_disk_set_failing(false);

	pnp_usb_device_storage_data_listener(NULL);
	device_down();
}

ZTEST(usb_device, test_19_data_none)
{
	uint8_t capacities[BOT_FORMAT_CAPACITIES_LEN];
	uint8_t capacity[BOT_CAPACITY_LEN];
	uint8_t sense[BOT_SENSE_LEN];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	struct bot_lun *lun;
	uint32_t sectors;
	size_t cb_len;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x54U);
	lun = storage_drive_up();
	data_watch(data_listener_a);

	/*
	 * A command without data, or with data that the class puts together as it
	 * handles the command block, passes neither data function: no call.
	 */
	zassert_equal(drive_test_unit_ready(lun), BOT_STATUS_PASSED, "not ready with a medium");
	drive_check_inquiry(lun, vendor_sent, product_sent, revision_sent);
	drive_request_sense(lun, sense);
	cb_len = bot_cb_read_capacity(cb);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, capacity, sizeof(capacity), &res),
		   "READ CAPACITY (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ CAPACITY (10): status %u", res.status);
	cb_len = bot_cb_read_format_capacities(cb, sizeof(capacities));
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, capacities, sizeof(capacities), &res),
		   "READ FORMAT CAPACITIES: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ FORMAT CAPACITIES: status %u",
		      res.status);
	data_heard(0, 0, "commands without a data function");
	data_log_check("CCCCC", "commands without a data function");

	/*
	 * Neither does a READ (10) that the class refuses, beyond the disk's end
	 * or without a medium, nor a WRITE (10) refused without a medium.
	 */
	cb_len = bot_cb_read(cb, RAM_DISK_SECTOR_COUNT, 1U);
	zassert_ok(bot_command(lun, cb, cb_len, BOT_DIR_IN, drive_data, RAM_DISK_SECTOR_SIZE, &res),
		   "READ (10) beyond the end: no valid status");
	zassert_equal(res.status, BOT_STATUS_FAILED, "READ (10) beyond the end: status %u",
		      res.status);
	zassert_equal(res.moved, 0U, "READ (10) beyond the end: %zu bytes", res.moved);
	ram_disk_set_status(DISK_STATUS_NOMEDIA);
	drive_check_no_medium(lun, BOT_DIR_IN);
	drive_check_no_medium(lun, BOT_DIR_OUT);
	ram_disk_set_status(DISK_STATUS_OK);
	data_heard(0, 0, "refused READ (10) and WRITE (10)");
	data_log_check("CCC", "refused READ (10) and WRITE (10)");

	/*
	 * The device's own calls of the disk do not pass through the class: no
	 * call. The sector goes through drive_data, as the test's stack is small.
	 */
	zassert_equal(disk_access_status(CONFIG_PNP_USB_DEVICE_DISK), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(CONFIG_PNP_USB_DEVICE_DISK, DISK_IOCTL_GET_SECTOR_COUNT,
				     &sectors));
	zassert_ok(disk_access_read(CONFIG_PNP_USB_DEVICE_DISK, drive_data, 0U, 1U));
	zassert_ok(disk_access_write(CONFIG_PNP_USB_DEVICE_DISK, drive_data, 0U, 1U));
	zassert_ok(disk_access_ioctl(CONFIG_PNP_USB_DEVICE_DISK, DISK_IOCTL_CTRL_SYNC, NULL));
	data_heard(0, 0, "the device's calls");
	data_log_check("rws", "the device's calls");

	pnp_usb_device_storage_data_listener(NULL);
	device_down();
}

ZTEST(usb_device, test_20_data_listener)
{
	struct bot_lun *lun;

	Z_TEST_SKIP_IFDEF(CONFIG_TEST_USB_DEVICE_SECOND_LUN);

	ram_disk_fill(0x65U);
	lun = storage_drive_up();
	data_watch(data_listener_a);

	drive_read(lun);
	data_heard(1, 0, "the first data listener");
	data_log_check("CrA", "the first data listener");

	/* A second listener replaces the first. */
	pnp_usb_device_storage_data_listener(data_listener_b);
	drive_read(lun);
	data_heard(1, 1, "after the replacement");
	data_log_check("CrB", "after the replacement");

	/* Removed, no listener hears the data, which still moves. */
	pnp_usb_device_storage_data_listener(NULL);
	memset(drive_data, 0, sizeof(drive_data));
	drive_read(lun);
	zassert_mem_equal(drive_data, ram_disk_data(), sizeof(drive_data));
	data_heard(1, 1, "without a data listener");
	data_log_check("Cr", "without a data listener");

	/* A listener set again hears the data after it. */
	pnp_usb_device_storage_data_listener(data_listener_a);
	drive_read(lun);
	data_heard(2, 1, "the first data listener again");
	data_log_check("CrA", "the first data listener again");

	pnp_usb_device_storage_data_listener(NULL);
	device_down();
}

#endif /* CONFIG_PNP_USB_DEVICE_DRIVE */

/* The host controller is on before any connect: before uhc_init() it drops the connect event. */
static void *usb_device_setup(void)
{
	zassert_ok(uhc_init(uhc, host_event, NULL));
	zassert_ok(uhc_enable(uhc));

	/* The drive's disk, whose functions only an image with the drive builds. */
#if defined(CONFIG_PNP_USB_DEVICE_DRIVE)
	ram_disk_fill(0U);
	zassert_ok(ram_disk_register());
#endif

	setup_seen.present = pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL);
	setup_seen.present_empty = pnp_usb_device_present(0U, NULL, NULL);
	setup_seen.remove = pnp_usb_device_remove();
	setup_seen.functions = pnp_usb_device_functions();
	setup_seen.init = pnp_usb_device_init();
	setup_seen.init_again = pnp_usb_device_init();
	setup_seen.present_keyboard =
		pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity_a, NULL);

	zassert_ok(pnp_usb_keyboard_init());

	return NULL;
}

/*
 * After every case. A case that failed may have left its transfer queued, a
 * set presented, the bus suspended or a report in flight. Nothing here
 * asserts: after a case, ztest takes a failed assertion for a critical error
 * and stops the run.
 */
static void usb_device_after(void *fixture)
{
	ARG_UNUSED(fixture);

	pnp_usb_device_set_listener(NULL);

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

	if (bus_suspended) {
		(void)uhc_bus_resume(uhc);
		bus_suspended = false;
	}

	/* Only a case that failed leaves a set presented: -EALREADY otherwise. */
	if (pnp_usb_device_remove() == 0) {
		(void)k_sem_take(&host_removed, K_SECONDS(1));
	}

	/* The completion of a report in flight comes once the device is off the bus. */
	(void)pnp_usb_keyboard_wait_sent(K_SECONDS(1));
	test_udev.addr = 0U;

#if defined(CONFIG_PNP_USB_DEVICE_DRIVE)
	/*
	 * A case that failed may have left a storage listener set, or the disk
	 * without its medium, large, failing or watched. Only an image with the
	 * drive builds any of them.
	 */
	pnp_usb_device_storage_listener(NULL);
	pnp_usb_device_storage_data_listener(NULL);
	ram_disk_set_status(DISK_STATUS_OK);
	ram_disk_set_large(false);
	ram_disk_set_failing(false);
	ram_disk_set_observer(NULL);
#endif
}

ZTEST_SUITE(usb_device, NULL, usb_device_setup, NULL, usb_device_after, NULL);
