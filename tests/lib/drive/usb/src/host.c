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
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/ztest.h>

#include "bot.h"
#include "host.h"

/* The packet size of the default control pipe, and the address that the host gives the device. */
#define CONTROL_MPS  64U
#define TEST_ADDRESS 4U

/* bmRequestType of a standard request: to the device either way, and to an endpoint. */
#define REQTYPE_DEVICE_IN    0x80U
#define REQTYPE_DEVICE_OUT   0x00U
#define REQTYPE_ENDPOINT_OUT 0x02U

/* wLength of a GET_DESCRIPTOR: the device sends what it has, up to this. */
#define DESC_REQUEST_LENGTH 255U

BUILD_ASSERT(HOST_XFER_MAX <= (CONFIG_UHC_BUF_POOL_SIZE / 2U),
	     "the host's transfers do not fit in its buffer pool");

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

/*
 * The host's one transfer, with its buffer. It lives here and not in a
 * function, so that host_recover() can still take it back and free it.
 */
static struct uhc_transfer *req_xfer;
static struct net_buf *req_buf;
/* Set from the enqueue until the host controller gives the transfer back. */
static atomic_t req_queued;

/* The transfers that the device answered with a stall. */
static atomic_t stalls;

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
		if (host_done_err == -EPIPE) {
			(void)atomic_inc(&stalls);
		}
		(void)atomic_clear(&req_queued);
		k_sem_give(&host_done);
		break;
	default:
		/* Nothing else concerns the cases. */
		break;
	}

	return 0;
}

/* Allocates the transfer for @p ep, with a buffer of @p size bytes unless it is 0. */
static void xfer_alloc(const uint8_t ep, const size_t size)
{
	req_buf = NULL;
	req_xfer = uhc_xfer_alloc(uhc, ep, &test_udev, NULL, NULL);
	zassert_not_null(req_xfer, "no transfer for endpoint 0x%02x", ep);

	if (size > 0U) {
		req_buf = uhc_xfer_buf_alloc(uhc, size);
		zassert_not_null(req_buf, "no buffer of %zu bytes", size);
		zassert_ok(uhc_xfer_buf_add(uhc, req_xfer, req_buf));
	}
}

/* Frees the transfer and its buffer; host_recover() calls it too, so it asserts nothing. */
static int xfer_free(void)
{
	int ret = 0;

	if (req_buf != NULL) {
		uhc_xfer_buf_free(uhc, req_buf);
		req_buf = NULL;
	}

	if (req_xfer != NULL) {
		ret = uhc_xfer_free(uhc, req_xfer);
		req_xfer = NULL;
	}

	return ret;
}

/*
 * Queues the transfer and waits for it to come back: its result, -EPIPE for a
 * stall. A transfer that does not come back stays queued for host_recover().
 */
static int xfer_run(void)
{
	int ret;

	k_sem_reset(&host_done);
	/* Set first: the transfer may come back before uhc_ep_enqueue() returns. */
	(void)atomic_set(&req_queued, 1);
	ret = uhc_ep_enqueue(uhc, req_xfer);
	if (ret != 0) {
		(void)atomic_clear(&req_queued);
	}

	zassert_ok(ret, "the transfer was not queued");
	zassert_ok(k_sem_take(&host_done, K_SECONDS(1)), "the transfer did not come back");

	return host_done_err;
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
 * bmRequestType set, the data stage goes to the host into a buffer of wLength
 * bytes, and up to @p size of its bytes go to @p data and their number to
 * @p len. Otherwise the request has no data stage. Returns the transfer's
 * result.
 */
static int control(const uint8_t setup[8], uint8_t *const data, const size_t size,
		   size_t *const len)
{
	/* Bit 7 of bmRequestType: the data stage goes to the host. */
	const bool to_host = (setup[0] & 0x80U) != 0U;
	const uint16_t length = sys_get_le16(&setup[6]);
	int err;

	xfer_alloc((to_host && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT,
		   to_host ? length : 0U);
	memcpy(req_xfer->setup_pkt, setup, 8U);
	err = xfer_run();

	if (len != NULL) {
		*len = 0U;
	}

	if (to_host && (req_buf != NULL)) {
		memcpy(data, req_buf->data, MIN(size, (size_t)req_buf->len));
		if (len != NULL) {
			*len = req_buf->len;
		}
	}

	zassert_ok(xfer_free());

	return err;
}

/* GET_DESCRIPTOR of the device's descriptor @p type. */
static int get_descriptor(const uint8_t type, uint8_t *const data, const size_t size,
			  size_t *const len)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_DEVICE_IN, USB_SREQ_GET_DESCRIPTOR, (uint16_t)(type << 8), 0U,
		   DESC_REQUEST_LENGTH);

	return control(setup, data, size, len);
}

/* Reads the configuration descriptor and points the host's view of the endpoints into it. */
static void read_config(void)
{
	size_t len;

	zassert_ok(get_descriptor(USB_DESC_CONFIGURATION, config_desc, sizeof(config_desc), &len));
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
}

/* One bulk OUT transfer. */
static int pipe_out(const uint8_t ep, const uint8_t *const data, const size_t len)
{
	int err;

	xfer_alloc(ep, len);
	net_buf_add_mem(req_buf, data, len);
	err = xfer_run();
	zassert_ok(xfer_free());

	return err;
}

/* One bulk IN transfer, which a short packet ends. */
static int pipe_in(const uint8_t ep, uint8_t *const data, const size_t size, size_t *const len)
{
	int err;

	xfer_alloc(ep, size);
	err = xfer_run();
	*len = req_buf->len;
	memcpy(data, req_buf->data, req_buf->len);
	zassert_ok(xfer_free());

	return err;
}

static int pipe_clear_halt(const uint8_t ep)
{
	uint8_t setup[8];

	setup_make(setup, REQTYPE_ENDPOINT_OUT, USB_SREQ_CLEAR_FEATURE, USB_SFS_ENDPOINT_HALT, ep,
		   0U);

	return control(setup, NULL, 0U, NULL);
}

const struct bot_pipes host_pipes = {
	.out = pipe_out,
	.in = pipe_in,
	.clear_halt = pipe_clear_halt,
};

int host_init(void)
{
	int err;

	err = uhc_init(uhc, host_event, NULL);
	if (err == 0) {
		err = uhc_enable(uhc);
	}

	return err;
}

void host_events_reset(void)
{
	k_sem_reset(&host_connected);
	k_sem_reset(&host_removed);
}

int host_wait_removed(k_timeout_t timeout)
{
	return (k_sem_take(&host_removed, timeout) == 0) ? 0 : -EAGAIN;
}

void host_enumerate(struct usb_device_descriptor *desc)
{
	uint8_t setup[8];
	size_t len;

	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_false(host_busy(), "a transfer is queued before the bus reset");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	zassert_ok(get_descriptor(USB_DESC_DEVICE, (uint8_t *)desc, sizeof(*desc), &len));
	zassert_equal(len, sizeof(*desc), "device descriptor of %zu bytes", len);

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_ADDRESS, TEST_ADDRESS, 0U, 0U);
	zassert_ok(control(setup, NULL, 0U, NULL), "Set Address failed");
	test_udev.addr = TEST_ADDRESS;

	read_config();

	setup_make(setup, REQTYPE_DEVICE_OUT, USB_SREQ_SET_CONFIGURATION, 1U, 0U, 0U);
	zassert_ok(control(setup, NULL, 0U, NULL), "Set Configuration failed");
}

uint32_t host_stalls(void)
{
	return (uint32_t)atomic_get(&stalls);
}

bool host_busy(void)
{
	return atomic_get(&req_queued) != 0;
}

void host_recover(void)
{
	if (host_busy()) {
		/* Whether the transfer came back shows in req_queued below. */
		(void)uhc_ep_dequeue(uhc, req_xfer);
		(void)k_sem_take(&host_done, K_SECONDS(1));
	}

	/* A transfer that the host controller still holds is not freed under it. */
	if (!host_busy()) {
		/* Freeing reports nothing that a hook could act on. */
		(void)xfer_free();
	}

	test_udev.addr = 0U;
}
