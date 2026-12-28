/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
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
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbd_msg.h>
#include <zephyr/ztest.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>

#include "bot.h"
#include "host.h"
#include "start_priv.h"

/* Every wait polls once per millisecond and sleeps in between. */
#define WAIT_MS(cond, ms) WAIT_FOR((cond), (ms) * USEC_PER_MSEC, k_msleep(1))

/* The size of the virtual device's control packets. */
#define CONTROL_MPS 64U

/* The keyboard's interrupt endpoints and its input report. */
#define EP_IN       0x81U
#define EP_OUT      0x01U
#define REPORT_SIZE 8U

/* bmRequestType: direction, type and recipient. */
#define REQTYPE_DEVICE_IN       0x80U
#define REQTYPE_DEVICE_OUT      0x00U
#define REQTYPE_ENDPOINT_OUT    0x02U
#define REQTYPE_CLASS_IFACE_OUT 0x21U

/* The keyboard's interface, the only one of its configuration, as wIndex. */
#define KEYBOARD_IFACE 0U

/* The one language of the strings, English (United States), as wIndex. */
#define LANGID_EN_US 0x0409U

/* The wLength of a GET_DESCRIPTOR: the device sends no more than it has. */
#define DESC_REQUEST_LENGTH 255U

/* The longest string descriptor: its header and two bytes per code unit. */
#define STRING_DESC_MAX (2U + (2U * PNP_USB_KEYBOARD_STR_MAX))

#define REPORT_MAX 64U

/* The flow's submits that the keyboard accepts: more than any case makes. */
#define SUBMIT_MAX 64U

/* The entries of a case's list of refusals at most. */
#define REFUSAL_MAX 16U

/* No message is withheld from the flow. */
#define WITHHOLD_NONE (-1)

/* The flow's looks that the record keeps, the latest ones: more than any window of a case. */
#define LOOK_MAX 256U

/* A command block wrapper of the drive's transport, and the status wrapper that ends it. */
#define DRIVE_CBW_LEN       31U
#define DRIVE_CBW_SIGNATURE 0x43425355U
#define DRIVE_CSW_LEN       13U
#define DRIVE_CSW_SIGNATURE 0x53425355U

/* The calls of each kind that the record keeps: more than any case makes. */
#define CALL_MAX 8U

/* The name that the flow gives the card worker: the wraps record its calls too. */
#define WORKER_NAME "card"

/* The block that the host reads again and again. */
#define READ_BLOCK_SIZE 512U

BUILD_ASSERT(HOST_XFER_MAX <= (CONFIG_UHC_BUF_POOL_SIZE / 2U),
	     "the host's transfers do not fit in its buffer pool");

static const struct device *const uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
static const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));

/* The host's view of the device. Its address changes only while no transfer for it is queued. */
static struct usb_device test_udev = {
	.dev_desc = {.bMaxPacketSize0 = CONTROL_MPS},
};

/*
 * The configuration descriptor as the device sent it: the host's view of the
 * endpoints. The set of both functions takes 64 bytes.
 */
static uint8_t config_desc[128];
static size_t config_len;

static K_SEM_DEFINE(host_connected, 0, 1);
static K_SEM_DEFINE(host_removed, 0, 1);
static K_SEM_DEFINE(host_done, 0, 1);
static int host_done_err;
static int64_t connected_ms;
static int64_t removed_ms;

/* A transfer of the test, with its buffer. */
struct host_req {
	struct uhc_transfer *xfer;
	struct net_buf *buf;
};

/*
 * The test's one transfer, its enqueue, its dequeue and its release are under
 * the mutex: a wrap takes the transfer back from the flow's thread.
 */
static K_MUTEX_DEFINE(host_mutex);
static struct host_req req;
/* Set from the enqueue until the host controller gives the transfer back. */
static atomic_t req_queued;
/* Set by a wrap; the host sends nothing until the device connects again. */
static bool host_stopped;
/* The bus is suspended: the host controller sends no frames. */
static bool host_suspended;

static struct host_report reports[REPORT_MAX];
static size_t report_count;

/* The uptimes of the flow's report submits that the keyboard accepted, as far as they fit. */
static struct k_spinlock submit_lock;
static int64_t submits[SUBMIT_MAX];
static size_t submit_count;

/*
 * The errors with which the wrap refuses the flow's next submits, the next to
 * use, and whether the last one stays in use after the list.
 */
static int refusals[REFUSAL_MAX];
static size_t refusal_count;
static size_t refusal_next;
static bool refusal_repeat;

/* The flow's submits that the wrap refused: their count, and the latest of them. */
static struct host_report refused[HOST_REFUSED_MAX];
static size_t refused_count;

/* The first configuration that the host set, as host_first_config_ms() tells it, or -1. */
static int64_t first_config_ms = -1;
/* The host sent its latest SET_CONFIGURATION at this uptime. */
static int64_t config_ms = -1;

/* The latest command block that the host sent to the drive, and the status that ended it. */
static int64_t drive_sent_ms = -1;
static int64_t drive_done_ms = -1;

/* The flow's listener of the device stack's messages, and what the test withholds from it. */
static void (*flow_listener)(const struct usbd_msg *msg);
static atomic_t withhold = ATOMIC_INIT(WITHHOLD_NONE);
static atomic_t withheld;

static struct host_disconnects disconnects;

/* The flow's thread: the wraps record its looks and calls. */
static k_tid_t flow_tid;

/* The stack that the card worker had used when its lend returned. */
static bool worker_stack_known;
static size_t worker_stack_used;
static size_t worker_stack_size;

/*
 * The flow's looks and its and the worker's calls, under the lock: those threads write them.
 * The uptime of a look takes 32 bits, which no case outlasts.
 */
static struct k_spinlock record_lock;
static uint32_t looks[LOOK_MAX];
static size_t look_count;
static struct host_call calls[HOST_CALL_KINDS][CALL_MAX];
static size_t call_counts[HOST_CALL_KINDS];
/* The host sent its latest SET_CONFIGURATION at this uptime, and the flow looked first after it. */
static int64_t configuring_ms = -1;
static int64_t configured_look_ms = -1;

/* The error with which the wrap fails the flow's next presentation, or 0. */
static atomic_t present_failure;

/* Runs on the system work queue: it only records and gives. */
static int host_event(const struct device *dev, const struct uhc_event *const event)
{
	ARG_UNUSED(dev);

	switch (event->type) {
	case UHC_EVT_DEV_CONNECTED_FS:
		connected_ms = k_uptime_get();
		k_sem_give(&host_connected);
		break;
	case UHC_EVT_DEV_REMOVED:
		removed_ms = k_uptime_get();
		/* A connect from before the removal is no longer of interest. */
		k_sem_reset(&host_connected);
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

void host_init(void)
{
	zassert_ok(uhc_init(uhc, host_event, NULL));
	zassert_ok(uhc_enable(uhc));
}

void host_flow_thread(k_tid_t thread)
{
	flow_tid = thread;
}

int host_wait_connect(k_timeout_t timeout)
{
	if (k_sem_take(&host_connected, timeout) != 0) {
		return -EAGAIN;
	}

	/*
	 * From the connect on, as the enumeration needs the control endpoint. The
	 * cases poll the keyboard only after host_configure(), so no poll is queued
	 * before the keyboard joins the configuration.
	 */
	k_mutex_lock(&host_mutex, K_FOREVER);
	host_stopped = false;
	k_mutex_unlock(&host_mutex);
	test_udev.addr = 0U;

	return 0;
}

int host_wait_removed(k_timeout_t timeout)
{
	return (k_sem_take(&host_removed, timeout) == 0) ? 0 : -EAGAIN;
}

int64_t host_connect_ms(void)
{
	return connected_ms;
}

int64_t host_removed_ms(void)
{
	return removed_ms;
}

/* Allocates the transfer for @p ep in req, with a buffer of @p size bytes unless it is 0. */
static void host_alloc(const uint8_t ep, const size_t size)
{
	k_mutex_lock(&host_mutex, K_FOREVER);
	req.buf = NULL;
	req.xfer = uhc_xfer_alloc(uhc, ep, &test_udev, NULL, NULL);
	if ((req.xfer != NULL) && (size > 0U)) {
		req.buf = uhc_xfer_buf_alloc(uhc, size);
		if (req.buf != NULL) {
			(void)uhc_xfer_buf_add(uhc, req.xfer, req.buf);
		}
	}

	k_mutex_unlock(&host_mutex);

	zassert_not_null(req.xfer, "no transfer for endpoint 0x%02x", ep);
	zassert_true((size == 0U) || (req.buf != NULL), "no buffer of %zu bytes", size);
}

/* Queues the transfer in req, unless a wrap has stopped the host. */
static int host_submit(void)
{
	int err;

	k_mutex_lock(&host_mutex, K_FOREVER);
	if (host_stopped) {
		err = -ECANCELED;
	} else {
		k_sem_reset(&host_done);
		/* Set first: the transfer may come back before uhc_ep_enqueue() returns. */
		(void)atomic_set(&req_queued, 1);
		err = uhc_ep_enqueue(uhc, req.xfer);
		if (err != 0) {
			(void)atomic_clear(&req_queued);
		}
	}

	k_mutex_unlock(&host_mutex);

	return err;
}

/* The result of the queued transfer once it comes back, or -EAGAIN. */
static int host_wait(k_timeout_t timeout)
{
	if (k_sem_take(&host_done, timeout) != 0) {
		return -EAGAIN;
	}

	return host_done_err;
}

/* Frees the transfer and its buffer, unless the host controller still holds them. */
static void host_free(void)
{
	k_mutex_lock(&host_mutex, K_FOREVER);
	if (atomic_get(&req_queued) == 0) {
		if (req.buf != NULL) {
			uhc_xfer_buf_free(uhc, req.buf);
			req.buf = NULL;
		}

		if (req.xfer != NULL) {
			(void)uhc_xfer_free(uhc, req.xfer);
			req.xfer = NULL;
		}
	}

	k_mutex_unlock(&host_mutex);
}

/*
 * Takes the queued transfer back and waits for it, @p stop set from a wrap.
 * Returns false when the transfer did not come back.
 */
static bool host_cancel(bool stop)
{
	bool queued;

	k_mutex_lock(&host_mutex, K_FOREVER);
	if (stop) {
		host_stopped = true;
	}

	queued = atomic_get(&req_queued) != 0;
	if (queued) {
		(void)uhc_ep_dequeue(uhc, req.xfer);
	}

	k_mutex_unlock(&host_mutex);

	if (!queued) {
		return true;
	}

	/* The controller gives a dequeued transfer back at the next frame. */
	if (!WAIT_MS(atomic_get(&req_queued) == 0, 1000)) {
		return false;
	}

	/* A packet of the cancelled transfer may still be on the bus: the device answers it. */
	k_msleep(20);

	return true;
}

void host_take_back(void)
{
	zassert_true(host_cancel(false), "the transfer did not come back");
	host_free();
}

void host_reset(void)
{
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued");
	/* A reset ends a suspend: the controller sends frames again. */
	zassert_ok(uhc_bus_reset(uhc));
	host_suspended = false;
	test_udev.addr = 0U;
}

void host_suspend(void)
{
	zassert_equal(atomic_get(&req_queued), 0, "a transfer is queued");
	zassert_ok(uhc_bus_suspend(uhc));
	host_suspended = true;
	zassert_true(WAIT_MS(pnp_usb_device_suspended(), 1000), "the device did not suspend");
}

void host_resume(void)
{
	zassert_ok(uhc_bus_resume(uhc));
	host_suspended = false;
	zassert_true(WAIT_MS(!pnp_usb_device_suspended(), 1000), "the device did not resume");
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
 * Queues a control request with a buffer of wLength bytes for its data stage,
 * if it has one. A data stage to the device sends wLength bytes from @p out.
 */
static int host_queue_control(const uint8_t setup[8], const uint8_t *out)
{
	const uint16_t length = sys_get_le16(&setup[6]);
	const bool in = (setup[0] & USB_EP_DIR_IN) != 0U;

	host_alloc((in && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT, length);
	memcpy(req.xfer->setup_pkt, setup, 8U);
	if (!in && (length > 0U)) {
		net_buf_add_mem(req.buf, out, length);
	}

	return host_submit();
}

/*
 * Runs a control request to the address in test_udev. Up to @p size bytes of
 * a data stage to the host go to @p data, their number to @p len; a data stage
 * to the device sends wLength bytes from @p data.
 */
static int host_control(const uint8_t setup[8], uint8_t *data, size_t size, size_t *len)
{
	const bool in = (setup[0] & USB_EP_DIR_IN) != 0U;
	int err = host_queue_control(setup, in ? NULL : data);

	if (err == 0) {
		err = host_wait(K_SECONDS(1));
		zassert_not_equal(err, -EAGAIN, "the control transfer did not come back");
	}

	if (len != NULL) {
		*len = 0U;
	}

	if ((err == 0) && in && (req.buf != NULL) && (data != NULL)) {
		memcpy(data, req.buf->data, MIN(size, (size_t)req.buf->len));
		if (len != NULL) {
			*len = req.buf->len;
		}
	}

	host_free();

	return err;
}

static int host_get_descriptor(const uint8_t type, const uint8_t index, const uint16_t langid,
			       uint8_t *data, size_t size, size_t *len)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_IN, USB_SREQ_GET_DESCRIPTOR,
		   (uint16_t)((type << 8) | index), langid, DESC_REQUEST_LENGTH);

	return host_control(setup, data, size, len);
}

static void host_set_address(void)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_ADDRESS, HOST_ADDRESS, 0U, 0U);
	zassert_ok(host_control(setup, NULL, 0U, NULL), "Set Address failed");
	test_udev.addr = HOST_ADDRESS;
}

static bool early_kept(void)
{
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&status);

	return status.kept;
}

void host_keep_request(void)
{
	uint8_t setup[8];

	zassert_ok(host_wait_connect(K_SECONDS(1)), "the device did not connect early");
	zassert_ok(uhc_bus_reset(uhc));
	host_set_address();

	setup_make(setup, REQTYPE_DEVICE_IN, USB_SREQ_GET_DESCRIPTOR,
		   (uint16_t)(USB_DESC_DEVICE << 8), 0U, sizeof(struct usb_device_descriptor));
	zassert_ok(host_queue_control(setup, NULL));
	zassert_true(WAIT_MS(early_kept(), 1000), "the device kept no request");
}

int host_kept_result(struct usb_device_descriptor *desc, k_timeout_t timeout)
{
	const int err = host_wait(timeout);

	if (err == -EAGAIN) {
		/* Still queued: the after hook takes it back. */
		return err;
	}

	if (err == 0) {
		zassert_equal(req.buf->len, sizeof(*desc), "device descriptor of %u bytes",
			      req.buf->len);
		memcpy(desc, req.buf->data, sizeof(*desc));
	}

	host_free();

	return err;
}

void host_enumerate(struct usb_device_descriptor *desc)
{
	size_t len;

	host_reset();
	zassert_ok(
		host_get_descriptor(USB_DESC_DEVICE, 0U, 0U, (uint8_t *)desc, sizeof(*desc), &len));
	zassert_equal(len, sizeof(*desc), "device descriptor of %zu bytes", len);
	host_set_address();
}

void host_attach(struct usb_device_descriptor *desc)
{
	zassert_ok(host_wait_connect(K_SECONDS(2)), "the device did not connect");
	host_enumerate(desc);
}

static void host_check_string(const uint8_t index, const char *text)
{
	const size_t n = strlen(text);
	uint8_t desc[STRING_DESC_MAX];
	size_t len;

	zassert_not_equal(index, 0U, "no string for \"%s\"", text);
	zassert_ok(host_get_descriptor(USB_DESC_STRING, index, LANGID_EN_US, desc, sizeof(desc),
				       &len));
	zassert_equal(len, 2U + (2U * n), "string %u of %zu bytes", index, len);

	for (size_t i = 0U; i < n; i++) {
		zassert_equal(sys_get_le16(&desc[2U + (2U * i)]), (uint16_t)text[i],
			      "string %u, unit %zu", index, i);
	}
}

void host_check_strings(const struct usb_device_descriptor *desc, const char *manufacturer,
			const char *product, const char *serial)
{
	host_check_string(desc->iManufacturer, manufacturer);
	host_check_string(desc->iProduct, product);
	host_check_string(desc->iSerialNumber, serial);
}

/* The configuration that host_configure() read has an interface of @p class. */
static bool config_has_class(const uint8_t class)
{
	uint8_t classes[4];
	const size_t n = host_interface_classes(classes, ARRAY_SIZE(classes));

	for (size_t i = 0U; i < MIN(n, ARRAY_SIZE(classes)); i++) {
		if (classes[i] == class) {
			return true;
		}
	}

	return false;
}

void host_configure(void)
{
	k_spinlock_key_t key;
	uint8_t setup[8];
	int64_t sent;
	size_t len;

	zassert_ok(host_get_descriptor(USB_DESC_CONFIGURATION, 0U, 0U, config_desc,
				       sizeof(config_desc), &len));
	zassert_true(len <= sizeof(config_desc), "configuration of %zu bytes", len);
	config_len = len;

	for (size_t off = 0U; (off + 2U) <= len; off += config_desc[off]) {
		struct usb_ep_descriptor *const ep = (void *)&config_desc[off];

		zassert_true(config_desc[off] >= 2U, "descriptor of %u bytes", config_desc[off]);
		if ((config_desc[off + 1U] == USB_DESC_ENDPOINT) && ((off + sizeof(*ep)) <= len)) {
			if (USB_EP_DIR_IS_IN(ep->bEndpointAddress)) {
				test_udev.ep_in[USB_EP_GET_IDX(ep->bEndpointAddress) & 0xFU].desc =
					ep;
			} else {
				test_udev.ep_out[USB_EP_GET_IDX(ep->bEndpointAddress) & 0xFU].desc =
					ep;
			}
		}
	}

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_CONFIGURATION, 1U, 0U, 0U);
	key = k_spin_lock(&record_lock);
	sent = k_uptime_get();
	configuring_ms = sent;
	configured_look_ms = -1;
	k_spin_unlock(&record_lock, key);
	zassert_ok(host_control(setup, NULL, 0U, NULL), "Set Configuration failed");
	config_ms = sent;

	if (first_config_ms < 0) {
		if (config_has_class(USB_BCC_HID)) {
			zassert_true(pnp_usb_keyboard_ready(&first_config_ms),
				     "the keyboard did not join");
		} else {
			/* No device is configured before the host asks. */
			first_config_ms = sent;
		}
	}
}

void host_request_config(void)
{
	zassert_ok(host_get_descriptor(USB_DESC_CONFIGURATION, 0U, 0U, NULL, 0U, NULL),
		   "the request for the configuration descriptor failed");
}

int64_t host_first_config_ms(void)
{
	return first_config_ms;
}

int64_t host_config_ms(void)
{
	return config_ms;
}

int64_t host_configured_look_ms(void)
{
	k_spinlock_key_t key = k_spin_lock(&record_lock);
	const int64_t at = configured_look_ms;

	k_spin_unlock(&record_lock, key);

	return at;
}

size_t host_interface_classes(uint8_t *classes, size_t max)
{
	size_t n = 0U;

	/* host_configure() has checked the length of every descriptor. */
	for (size_t off = 0U; (off + 2U) <= config_len; off += config_desc[off]) {
		const struct usb_if_descriptor *const ifd = (const void *)&config_desc[off];

		if ((config_desc[off + 1U] != USB_DESC_INTERFACE) ||
		    ((off + sizeof(*ifd)) > config_len)) {
			continue;
		}

		if (n < max) {
			classes[n] = ifd->bInterfaceClass;
		}

		n++;
	}

	return n;
}

void host_set_leds(uint8_t leds)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_CLASS_IFACE_OUT, USB_HID_SET_REPORT,
		   (uint16_t)(HID_REPORT_TYPE_OUTPUT << 8), KEYBOARD_IFACE, sizeof(leds));
	zassert_ok(host_control(setup, &leds, sizeof(leds), NULL), "SET_REPORT failed");
}

void host_send_leds(uint8_t leds)
{
	int err;

	host_alloc(EP_OUT, sizeof(leds));
	net_buf_add_u8(req.buf, leds);
	err = host_submit();
	if (err == 0) {
		err = host_wait(K_SECONDS(1));
		zassert_not_equal(err, -EAGAIN, "the output report did not come back");
	}

	host_free();
	zassert_ok(err, "the output report failed");
}

void host_clear_reports(void)
{
	report_count = 0U;
}

int host_poll(size_t count, int64_t until_ms)
{
	int err;

	while (report_count < count) {
		host_alloc(EP_IN, REPORT_SIZE);
		err = host_submit();
		if (err == -ECANCELED) {
			host_free();
			return err;
		}

		zassert_ok(err, "the poll was not queued");
		err = host_wait(K_TIMEOUT_ABS_MS(until_ms));
		if (err == -EAGAIN) {
			/* The host's own time is up: it takes the poll back. */
			zassert_true(host_cancel(false), "the poll did not come back");
			host_free();
			return -ETIMEDOUT;
		}

		if (err == -ECONNRESET) {
			/* A wrap took the poll back: the device is leaving. */
			host_free();
			return -ECANCELED;
		}

		zassert_ok(err, "the poll failed");
		zassert_equal(req.buf->len, REPORT_SIZE, "a report of %u bytes", req.buf->len);
		zassert_true(report_count < REPORT_MAX, "too many reports");
		reports[report_count].ms = k_uptime_get();
		memcpy(reports[report_count].data, req.buf->data, REPORT_SIZE);
		report_count++;
		host_free();
	}

	return 0;
}

size_t host_reports(const struct host_report **out)
{
	*out = reports;

	return report_count;
}

void host_disconnects(struct host_disconnects *out)
{
	k_mutex_lock(&host_mutex, K_FOREVER);
	*out = disconnects;
	k_mutex_unlock(&host_mutex);
}

/* Queues the transfer in req and waits for it: -ECANCELED once a wrap has stopped the host. */
static int pipe_run(void)
{
	int err = host_submit();

	if (err == 0) {
		err = host_wait(K_SECONDS(1));
		zassert_not_equal(err, -EAGAIN, "the bulk transfer did not come back");
	}

	return err;
}

/* One bulk OUT transfer. */
static int pipe_out(const uint8_t ep, const uint8_t *const data, const size_t len)
{
	int err;

	if ((len == DRIVE_CBW_LEN) && (sys_get_le32(data) == DRIVE_CBW_SIGNATURE)) {
		drive_sent_ms = k_uptime_get();
	}

	host_alloc(ep, len);
	net_buf_add_mem(req.buf, data, len);
	err = pipe_run();
	host_free();

	return err;
}

/* One bulk IN transfer, which a short packet ends. */
static int pipe_in(const uint8_t ep, uint8_t *const data, const size_t size, size_t *const len)
{
	int err;

	host_alloc(ep, size);
	err = pipe_run();
	*len = 0U;
	if (err == 0) {
		*len = req.buf->len;
		memcpy(data, req.buf->data, req.buf->len);
	}

	host_free();
	if ((*len == DRIVE_CSW_LEN) && (sys_get_le32(data) == DRIVE_CSW_SIGNATURE)) {
		drive_done_ms = k_uptime_get();
	}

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

void host_drive_lun(struct bot_lun *lun)
{
	bool drive = false;
	uint8_t in = 0U;
	uint8_t out = 0U;

	/* host_configure() has checked the length of every descriptor. */
	for (size_t off = 0U; (off + 2U) <= config_len; off += config_desc[off]) {
		const struct usb_if_descriptor *const ifd = (const void *)&config_desc[off];
		const struct usb_ep_descriptor *const ep = (const void *)&config_desc[off];

		if ((config_desc[off + 1U] == USB_DESC_INTERFACE) &&
		    ((off + sizeof(*ifd)) <= config_len)) {
			drive = ifd->bInterfaceClass == USB_BCC_MASS_STORAGE;
		} else if (drive && (config_desc[off + 1U] == USB_DESC_ENDPOINT) &&
			   ((off + sizeof(*ep)) <= config_len)) {
			if (USB_EP_DIR_IS_IN(ep->bEndpointAddress)) {
				in = ep->bEndpointAddress;
			} else {
				out = ep->bEndpointAddress;
			}
		}
	}

	zassert_true((in != 0U) && (out != 0U), "no mass storage interface with two endpoints");
	*lun = (struct bot_lun){
		.pipes = &host_pipes,
		.xfer_max = HOST_XFER_MAX,
		.ep_in = in,
		.ep_out = out,
		.lun = 0U,
	};
}

int64_t host_drive_sent_ms(void)
{
	return drive_sent_ms;
}

int64_t host_drive_done_ms(void)
{
	return drive_done_ms;
}

uint32_t host_drive_read_on(struct bot_lun *lun)
{
	static uint8_t block[READ_BLOCK_SIZE];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read(cb, 0U, 1U);
	uint32_t passed = 0U;

	while ((bot_command(lun, cb, cb_len, BOT_DIR_IN, block, sizeof(block), &res) == 0) &&
	       (res.status == BOT_STATUS_PASSED)) {
		passed++;
	}

	return passed;
}

/* The flow's thread is the caller. */
static bool flow_calls(void)
{
	return (flow_tid != NULL) && (k_current_get() == flow_tid);
}

/* The caller is the flow's thread or the card worker: the threads whose calls are recorded. */
static bool caller_get(enum host_caller *caller)
{
	if (flow_calls()) {
		*caller = HOST_CALLER_FLOW;
		return true;
	}

	if (strcmp(k_thread_name_get(k_current_get()), WORKER_NAME) == 0) {
		*caller = HOST_CALLER_WORKER;
		return true;
	}

	return false;
}

static void call_begin(struct host_call *call, enum host_caller caller)
{
	call->called_ms = k_uptime_get();
	call->functions = pnp_usb_device_functions();
	call->lent = pnp_drive_is_lent();
	call->active = start_storage_active();
	call->file = HOST_FILE_NONE;
	call->marked = false;
	call->caller = caller;
}

/* The file of a card call's path. */
static uint8_t call_file(const char *path)
{
	if (strcmp(path, CARD_PATH) == 0) {
		return HOST_FILE_PAYLOAD;
	}

	if (strcmp(path, SEED_PATH) == 0) {
		return HOST_FILE_SEED;
	}

	if (strcmp(path, LOOT_PATH) == 0) {
		return HOST_FILE_LOOT;
	}

	return HOST_FILE_NONE;
}

static void call_end(enum host_call_kind kind, struct host_call *call, int ret)
{
	k_spinlock_key_t key;

	call->returned_ms = k_uptime_get();
	call->ret = ret;

	key = k_spin_lock(&record_lock);
	if (call_counts[kind] < CALL_MAX) {
		calls[kind][call_counts[kind]] = *call;
	}

	call_counts[kind]++;
	k_spin_unlock(&record_lock, key);
}

size_t host_calls(enum host_call_kind kind, struct host_call *out, size_t max)
{
	k_spinlock_key_t key;
	size_t count;

	key = k_spin_lock(&record_lock);
	count = call_counts[kind];
	for (size_t i = 0U; i < MIN(MIN(count, (size_t)CALL_MAX), max); i++) {
		out[i] = calls[kind][i];
	}

	k_spin_unlock(&record_lock, key);

	return count;
}

size_t host_looks(int64_t from_ms, int64_t to_ms, int64_t *gap_max)
{
	k_spinlock_key_t key;
	int64_t last = from_ms;
	size_t first;
	size_t n = 0U;
	bool whole;

	*gap_max = 0;

	key = k_spin_lock(&record_lock);
	first = (look_count > LOOK_MAX) ? (look_count - LOOK_MAX) : 0U;
	/* The record reaches back to the window, or holds every look. */
	whole = (first == 0U) || (looks[first % LOOK_MAX] <= from_ms);
	for (size_t i = first; i < look_count; i++) {
		const int64_t at = looks[i % LOOK_MAX];

		if ((at < from_ms) || (at > to_ms)) {
			continue;
		}

		*gap_max = MAX(*gap_max, at - last);
		last = at;
		n++;
	}

	*gap_max = MAX(*gap_max, to_ms - last);
	k_spin_unlock(&record_lock, key);

	zassert_true(whole, "the record of the looks does not reach back to %lld ms", from_ms);

	return n;
}

bool __real_pnp_usb_keyboard_suspended(void);

/* Every look of the flow calls this once, in every set: the record holds the time of each. */
bool __wrap_pnp_usb_keyboard_suspended(void)
{
	k_spinlock_key_t key;
	int64_t now;

	if (flow_calls()) {
		key = k_spin_lock(&record_lock);
		now = k_uptime_get();
		looks[look_count % LOOK_MAX] = (uint32_t)now;
		look_count++;
		if ((configuring_ms >= 0) && (configured_look_ms < 0)) {
			configured_look_ms = now;
		}

		k_spin_unlock(&record_lock, key);
	}

	return __real_pnp_usb_keyboard_suspended();
}

int __real_pnp_drive_lend(k_timeout_t take);

/* The worker's peak so far: its lend is its last call, and the read came before it. */
static void worker_stack_note(void)
{
	const struct k_thread *const thread = k_current_get();
	size_t unused;

	if (k_thread_stack_space_get(thread, &unused) == 0) {
		worker_stack_used = thread->stack_info.size - unused;
		worker_stack_size = thread->stack_info.size;
		worker_stack_known = true;
	}
}

bool host_worker_stack(size_t *used, size_t *size)
{
	*used = worker_stack_used;
	*size = worker_stack_size;

	return worker_stack_known;
}

int __wrap_pnp_drive_lend(k_timeout_t take)
{
	enum host_caller caller;
	struct host_call call;
	int ret;

	if (!caller_get(&caller)) {
		return __real_pnp_drive_lend(take);
	}

	call_begin(&call, caller);
	ret = __real_pnp_drive_lend(take);
	if (caller == HOST_CALLER_WORKER) {
		worker_stack_note();
	}

	call_end(HOST_CALL_LEND, &call, ret);

	return ret;
}

int __real_pnp_drive_withdraw(void);

int __wrap_pnp_drive_withdraw(void)
{
	enum host_caller caller;
	struct host_call call;
	int ret;

	if (!caller_get(&caller)) {
		return __real_pnp_drive_withdraw();
	}

	call_begin(&call, caller);
	ret = __real_pnp_drive_withdraw();
	call_end(HOST_CALL_WITHDRAW, &call, ret);

	return ret;
}

int __real_pnp_drive_wait_quiet(k_timeout_t quiet, k_timeout_t limit);

int __wrap_pnp_drive_wait_quiet(k_timeout_t quiet, k_timeout_t limit)
{
	enum host_caller caller;
	struct host_call call;
	int ret;

	if (!caller_get(&caller)) {
		return __real_pnp_drive_wait_quiet(quiet, limit);
	}

	call_begin(&call, caller);
	ret = __real_pnp_drive_wait_quiet(quiet, limit);
	call_end(HOST_CALL_QUIET, &call, ret);

	return ret;
}

int __real_pnp_usb_device_remove(void);

int __wrap_pnp_usb_device_remove(void)
{
	enum host_caller caller;
	struct host_call call;
	int ret;

	if (!caller_get(&caller)) {
		return __real_pnp_usb_device_remove();
	}

	call_begin(&call, caller);
	ret = __real_pnp_usb_device_remove();
	call_end(HOST_CALL_REMOVE, &call, ret);

	return ret;
}

int __real_pnp_usb_device_present(uint32_t functions, const struct pnp_usb_identity *id,
				  const struct pnp_usb_drive_texts *texts);

/* A presentation that the test fails returns its error before the device library sees it. */
int __wrap_pnp_usb_device_present(uint32_t functions, const struct pnp_usb_identity *id,
				  const struct pnp_usb_drive_texts *texts)
{
	enum host_caller caller;
	struct host_call call;
	int ret;

	if (!caller_get(&caller)) {
		return __real_pnp_usb_device_present(functions, id, texts);
	}

	call_begin(&call, caller);
	ret = (int)atomic_set(&present_failure, 0);
	if (ret == 0) {
		ret = __real_pnp_usb_device_present(functions, id, texts);
	}

	call_end(HOST_CALL_PRESENT, &call, ret);

	return ret;
}

void host_fail_present(int err)
{
	(void)atomic_set(&present_failure, (atomic_val_t)err);
}

void __real_pnp_card_write(const char *disk, const char *mount_point, const char *path,
			   const void *data, size_t len, enum pnp_card_write_mode mode,
			   k_timeout_t timeout, struct pnp_card_result *res);

void __wrap_pnp_card_write(const char *disk, const char *mount_point, const char *path,
			   const void *data, size_t len, enum pnp_card_write_mode mode,
			   k_timeout_t timeout, struct pnp_card_result *res)
{
	enum host_caller caller;
	struct host_call call;

	if (!caller_get(&caller)) {
		__real_pnp_card_write(disk, mount_point, path, data, len, mode, timeout, res);
		return;
	}

	call_begin(&call, caller);
	call.file = call_file(path);
	__real_pnp_card_write(disk, mount_point, path, data, len, mode, timeout, res);
	call_end(HOST_CALL_CARD_WRITE, &call, (int)res->status);
}

void __real_pnp_card_remove(const char *disk, const char *mount_point, const char *path,
			    k_timeout_t timeout, struct pnp_card_result *res);

void __wrap_pnp_card_remove(const char *disk, const char *mount_point, const char *path,
			    k_timeout_t timeout, struct pnp_card_result *res)
{
	enum host_caller caller;
	struct host_call call;

	if (!caller_get(&caller)) {
		__real_pnp_card_remove(disk, mount_point, path, timeout, res);
		return;
	}

	call_begin(&call, caller);
	call.file = call_file(path);
	__real_pnp_card_remove(disk, mount_point, path, timeout, res);
	call_end(HOST_CALL_CARD_REMOVE, &call, (int)res->status);
}

void __real_pnp_card_read_head(const char *disk, const char *mount_point, const char *path,
			       void *buf, size_t size, struct pnp_card_result *res);

void __wrap_pnp_card_read_head(const char *disk, const char *mount_point, const char *path,
			       void *buf, size_t size, struct pnp_card_result *res)
{
	enum host_caller caller;
	struct host_call call;

	if (!caller_get(&caller)) {
		__real_pnp_card_read_head(disk, mount_point, path, buf, size, res);
		return;
	}

	call_begin(&call, caller);
	call.file = call_file(path);
	call.marked =
		(start_mark.word == START_MARK_WORD) && (start_mark.check == ~START_MARK_WORD);
	__real_pnp_card_read_head(disk, mount_point, path, buf, size, res);
	call_end(HOST_CALL_CARD_READ_HEAD, &call, (int)res->status);
}

/* Called by both wraps: stops the host and takes its transfer back. */
static void host_wrap(bool early)
{
	const int64_t called = k_uptime_get();
	const bool back = host_cancel(true);

	k_mutex_lock(&host_mutex, K_FOREVER);
	if (early) {
		disconnects.early++;
	} else {
		disconnects.disables++;
	}

	disconnects.called_ms = called;
	disconnects.real_ms = k_uptime_get();
	disconnects.stuck = disconnects.stuck || !back;
	k_mutex_unlock(&host_mutex);
}

int __real_usbd_disable(struct usbd_context *const uds_ctx);

int __wrap_usbd_disable(struct usbd_context *const uds_ctx)
{
	host_wrap(false);

	return __real_usbd_disable(uds_ctx);
}

int __real_pnp_usb_early_disconnect(const struct device *dev);

int __wrap_pnp_usb_early_disconnect(const struct device *dev)
{
	host_wrap(true);

	return __real_pnp_usb_early_disconnect(dev);
}

int __real_pnp_usb_keyboard_send(const uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE]);

/*
 * Records when the flow submits a report that the keyboard accepts: the host
 * receives it only when it polls. A refusal returns its error before the
 * keyboard sees the report, as the keyboard does when it refuses one, and its
 * call goes to the record of the refused submits instead.
 */
int __wrap_pnp_usb_keyboard_send(const uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE])
{
	const int64_t called = k_uptime_get();
	k_spinlock_key_t key;
	int refusal = 0;
	int err;

	key = k_spin_lock(&submit_lock);
	if (refusal_next < refusal_count) {
		refusal = refusals[refusal_next];
		refusal_next++;
	} else if (refusal_repeat && (refusal_count > 0U)) {
		refusal = refusals[refusal_count - 1U];
	}

	if (refusal != 0) {
		struct host_report *const entry = &refused[refused_count % HOST_REFUSED_MAX];

		entry->ms = called;
		memcpy(entry->data, report, REPORT_SIZE);
		refused_count++;
	}

	k_spin_unlock(&submit_lock, key);

	if (refusal != 0) {
		return refusal;
	}

	err = __real_pnp_usb_keyboard_send(report);
	if (err == 0) {
		key = k_spin_lock(&submit_lock);
		if (submit_count < SUBMIT_MAX) {
			submits[submit_count] = called;
			submit_count++;
		}

		k_spin_unlock(&submit_lock, key);
	}

	return err;
}

size_t host_submit_count(void)
{
	k_spinlock_key_t key;
	size_t count;

	key = k_spin_lock(&submit_lock);
	count = submit_count;
	k_spin_unlock(&submit_lock, key);

	return count;
}

void host_refuse_submits(const int *errs, size_t count)
{
	k_spinlock_key_t key;

	zassert_true(count <= REFUSAL_MAX, "%zu refusals", count);

	key = k_spin_lock(&submit_lock);
	for (size_t i = 0U; i < count; i++) {
		refusals[i] = errs[i];
	}

	refusal_count = count;
	refusal_next = 0U;
	k_spin_unlock(&submit_lock, key);
}

void host_refuse_repeat(void)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&submit_lock);
	refusal_repeat = true;
	k_spin_unlock(&submit_lock, key);
}

size_t host_refused(struct host_report *out, size_t max)
{
	k_spinlock_key_t key;
	size_t count;
	size_t n;

	key = k_spin_lock(&submit_lock);
	count = refused_count;
	n = MIN(MIN(count, (size_t)HOST_REFUSED_MAX), max);
	for (size_t i = 0U; i < n; i++) {
		out[i] = refused[(count - n + i) % HOST_REFUSED_MAX];
	}

	k_spin_unlock(&submit_lock, key);

	return count;
}

/* Runs on the system work queue, as the flow's listener does. */
static void host_listener(const struct usbd_msg *msg)
{
	if (atomic_cas(&withhold, (atomic_val_t)msg->type, WITHHOLD_NONE)) {
		(void)atomic_inc(&withheld);
		return;
	}

	if (flow_listener != NULL) {
		flow_listener(msg);
	}
}

void __real_pnp_usb_device_set_listener(void (*cb)(const struct usbd_msg *msg));

/* The flow's listener hears the stack through the test's. */
void __wrap_pnp_usb_device_set_listener(void (*cb)(const struct usbd_msg *msg))
{
	flow_listener = cb;
	__real_pnp_usb_device_set_listener((cb != NULL) ? host_listener : NULL);
}

void host_withhold_message(enum usbd_msg_type type)
{
	(void)atomic_set(&withhold, (atomic_val_t)type);
}

uint32_t host_withheld(void)
{
	return (uint32_t)atomic_get(&withheld);
}

/* Runs on the system work queue, where the device stack calls the flow's listener. */
static void udc_error_handler(struct k_work *work)
{
	static const struct usbd_msg msg = {
		.type = USBD_MSG_UDC_ERROR,
		.status = -EIO,
	};

	ARG_UNUSED(work);

	if (flow_listener != NULL) {
		flow_listener(&msg);
	}
}

static K_WORK_DEFINE(udc_error_work, udc_error_handler);

void host_udc_error(void)
{
	struct k_work_sync sync;

	(void)k_work_submit(&udc_error_work);
	(void)k_work_flush(&udc_error_work, &sync);
}

int64_t host_first_submit_ms(int64_t from_ms)
{
	int64_t first = -1;
	k_spinlock_key_t key;

	key = k_spin_lock(&submit_lock);
	for (size_t i = 0U; i < submit_count; i++) {
		if (submits[i] >= from_ms) {
			first = submits[i];
			break;
		}
	}

	k_spin_unlock(&submit_lock, key);

	return first;
}

int64_t host_submit_ms(size_t index)
{
	int64_t submitted = -1;
	k_spinlock_key_t key;

	key = k_spin_lock(&submit_lock);
	if (index < submit_count) {
		submitted = submits[index];
	}

	k_spin_unlock(&submit_lock, key);

	return submitted;
}

void host_down(void)
{
	zassert_true(host_cancel(true), "the poll did not come back");
	host_free();
	k_sem_reset(&host_removed);
	if (pnp_drive_is_lent()) {
		/* The device library removes no set whose drive holds the card. */
		zassert_ok(pnp_drive_withdraw());
	}

	zassert_ok(pnp_usb_device_remove());
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the host did not see the device go");
}

void host_cleanup(void)
{
	struct pnp_usb_early_status status;

	/* A case that failed may leave the bus suspended: nothing comes back without frames. */
	if (host_suspended) {
		(void)uhc_bus_resume(uhc);
		host_suspended = false;
	}

	(void)host_cancel(true);
	host_free();

	if (pnp_drive_is_lent()) {
		(void)pnp_drive_withdraw();
	}

	/* -EALREADY when nothing is presented. */
	if (pnp_usb_device_remove() == 0) {
		(void)host_wait_removed(K_SECONDS(1));
	}

	pnp_usb_early_status(&status);
	if (status.state == PNP_USB_EARLY_STATE_EARLY) {
		(void)pnp_usb_early_disconnect(udc);
	}

	/* A report in flight completes once the keyboard is off the bus. */
	(void)pnp_usb_keyboard_wait_sent(K_SECONDS(1));
}
