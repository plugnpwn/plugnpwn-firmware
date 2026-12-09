/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Cases C and D, with the test as the host: it drives the virtual host
 * controller through the controller interface and sends only the requests
 * that a case needs. The virtual bus has few packets, and a transfer that gets
 * no reply uses them up. So the test never sends to an address that the
 * device does not listen on, and it dequeues a pending transfer before the
 * device leaves the bus. When a case fails with its transfer queued, the after
 * hook takes the transfer back.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/ztest.h>

#include <plugnpwn/usb_early.h>

#include "test_device.h"

/* Every wait polls once per millisecond and sleeps in between. */
#define WAIT_MS(cond, ms) WAIT_FOR((cond), (ms) * USEC_PER_MSEC, k_msleep(1))

/* The size of the virtual device's control packets. */
#define CONTROL_MPS 64U

static const struct device *const uhc = DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0));
static const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
/* A high-speed controller on the same bus, never enabled: there to be refused. */
static const struct device *const udc_hs = DEVICE_DT_GET(DT_NODELABEL(test_udc_hs));

/* GET_DESCRIPTOR of the device, 8 bytes. */
static const uint8_t get_device_desc_8[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00};

/* The host's view of the device. Its address changes only while no transfer for it is queued. */
static struct usb_device test_udev = {
	.dev_desc = {.bMaxPacketSize0 = CONTROL_MPS},
};

/* Given by the host controller's events. */
static K_SEM_DEFINE(host_connected, 0, 1);
static K_SEM_DEFINE(host_removed, 0, 1);
static K_SEM_DEFINE(host_done, 0, 1);
static int host_done_err;

/* A control transfer of the test, with the buffer of its data stage. */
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

/* A handler for the test's direct calls of udc_init(). */
static int test_udc_event(const struct device *dev, const struct udc_event *const event)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(event);

	return 0;
}

static struct pnp_usb_early_status status_now(void)
{
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&status);

	return status;
}

/*
 * Queues a control request, without a data stage or with an IN data stage,
 * to the address in test_udev. The data stage gets a buffer of wLength bytes.
 */
static void host_submit(const uint8_t setup[8])
{
	/* Bit 7 of bmRequestType: the data stage goes to the host. */
	const bool in = (setup[0] & 0x80U) != 0U;
	const uint16_t length = sys_get_le16(&setup[6]);
	const uint8_t ep = (in && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT;
	int ret;

	req.buf = NULL;
	req.xfer = uhc_xfer_alloc(uhc, ep, &test_udev, NULL, NULL);
	zassert_not_null(req.xfer, "no transfer");
	memcpy(req.xfer->setup_pkt, setup, 8U);

	if (ep == USB_CONTROL_EP_IN) {
		req.buf = uhc_xfer_buf_alloc(uhc, length);
		zassert_not_null(req.buf, "no buffer");
		zassert_ok(uhc_xfer_buf_add(uhc, req.xfer, req.buf));
	}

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

ZTEST(usb_early_uhc, test_c_stack_gives_back)
{
	const struct udc_data *const data = udc->data;
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status before;
	struct pnp_usb_early_status status;
	uint32_t reset_from;
	uint32_t reset_to;

	pnp_usb_early_status(&base);

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	reset_from = k_uptime_get_32();
	zassert_ok(uhc_bus_reset(uhc));
	reset_to = k_uptime_get_32();
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	zassert_equal(status.resets, base.resets + 1U);
	/* The uptime of this reset, stored as at least 1: 0 means that none has come. */
	zassert_true((status.last_reset_ms != 0U) && (status.last_reset_ms >= reset_from) &&
			     (status.last_reset_ms <= reset_to),
		     "last reset at %u ms, not within %u to %u ms", status.last_reset_ms,
		     reset_from, reset_to);
	zassert_true((status.first_reset_ms != 0U) &&
			     (status.first_reset_ms <= status.last_reset_ms),
		     "first reset at %u ms", status.first_reset_ms);

	/* 2. Suspend and resume: counted, and the device stays connected. */
	zassert_ok(uhc_bus_suspend(uhc));
	k_msleep(20);
	zassert_ok(uhc_bus_resume(uhc));
	zassert_true(WAIT_MS(status_now().resumes == base.resumes + 1U, 1000), "no resume counted");
	pnp_usb_early_status(&status);
	zassert_equal(status.suspends, base.suspends + 1U);
	zassert_equal(status.resumes, base.resumes + 1U);
	zassert_equal(k_sem_count_get(&host_removed), 0U, "the device left the bus");

	/* 3. The device keeps the host's request and answers NAK to its data stage. */
	test_udev.addr = 0U;
	host_submit(get_device_desc_8);
	zassert_true(WAIT_MS(status_now().kept, 1000), "no request kept within 1 s");
	pnp_usb_early_status(&status);
	zassert_mem_equal(status.kept_setup, get_device_desc_8, sizeof(get_device_desc_8));
	zassert_equal(k_sem_count_get(&host_done), 0U, "the request was answered");

	/* 4. usbd_init(): the library keeps the controller. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_CLAIMED);
	zassert_equal(status.kept_inits, base.kept_inits + 1U);

	/*
	 * 5. usbd_shutdown() gives the controller back; it stays on the bus. As the
	 * controller stays initialised, the stack logs "Failed to purge endpoint
	 * queues", here and in D: that is expected.
	 */
	zassert_ok(usbd_shutdown(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	zassert_equal(k_sem_take(&host_removed, K_MSEC(100)), -EAGAIN,
		      "the host saw the device go");
	zassert_equal(k_sem_count_get(&host_done), 0U, "the request was answered");
	pnp_usb_early_status(&status);
	zassert_true(status.kept, "the request was lost across usbd_init() and usbd_shutdown()");
	zassert_mem_equal(status.kept_setup, get_device_desc_8, sizeof(get_device_desc_8));

	/* 6. The host gives its request up. */
	zassert_ok(uhc_ep_dequeue(uhc, req.xfer));
	zassert_equal(host_wait(K_SECONDS(1)), -ECONNRESET);
	zassert_ok(host_free());
	/* A packet of the cancelled transfer may still be on the bus: the device answers it. */
	k_msleep(20);

	/* 7. The device leaves the bus, and the controller forgets the request. */
	zassert_true(data->setup_pending, "no request kept before the disconnect");
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_early_disconnect(udc));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_false(status.kept, "the status still shows a kept request");
	zassert_false(data->setup_pending, "the controller still keeps the request");
	zassert_false(data->setup_valid, "the controller still holds the request's bytes");

	/* 8. The stack starts by itself, through the library, and works as without it. */
	pnp_usb_early_status(&before);
	zassert_ok(test_device_register());
	k_sem_reset(&host_connected);
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.passed_inits, before.passed_inits + 1U);
	zassert_equal(status.passed_enables, before.passed_enables + 1U);
	zassert_equal(status.kept_inits, before.kept_inits);
	zassert_equal(status.handovers, before.handovers);
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());
}

ZTEST(usb_early_uhc, test_d_refusals)
{
	struct udc_data *const udc_data = udc->data;
	struct pnp_usb_early_status before;
	struct pnp_usb_early_status status;

	/* 1. The stack owns the controller after C: the real udc_init() refuses it. */
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF, "D does not start from OFF");
	zassert_equal(pnp_usb_early_connect(udc), -EALREADY);

	/* 2. The stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;

	/* 3. High speed is refused; nothing is connected to take off the bus. */
	zassert_equal(pnp_usb_early_connect(udc_hs), -ENOTSUP);
	zassert_equal(pnp_usb_early_disconnect(udc_hs), -EALREADY);

	/*
	 * 4. Connected early. The test sends nothing. A request that the controller
	 * layer still caches from an earlier session, planted while the controller is
	 * shut down, does not survive the connect.
	 */
	udc_data->setup_pending = true;
	udc_data->setup_valid = true;
	memcpy(udc_data->setup, get_device_desc_8, sizeof(get_device_desc_8));
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_false(udc_data->setup_pending, "the connect kept a request of an earlier session");
	zassert_false(status_now().kept, "the status shows a request of an earlier session");
	zassert_equal(pnp_usb_early_connect(udc), -EALREADY);
	zassert_equal(pnp_usb_early_disconnect(udc_hs), -EINVAL);
	zassert_equal(udc_init(udc, NULL, udc), -EINVAL);
	pnp_usb_early_status(&before);
	zassert_ok(udc_init(udc_hs, test_udc_event, udc_hs));
	zassert_ok(udc_shutdown(udc_hs));
	pnp_usb_early_status(&status);
	zassert_equal(status.passed_inits, before.passed_inits + 1U);
	zassert_equal(status.passed_shutdowns, before.passed_shutdowns + 1U);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);

	/* 5. usbd_init(): CLAIMED. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_CLAIMED);
	zassert_equal(pnp_usb_early_disconnect(udc), -EBUSY);
	zassert_equal(udc_init(udc, test_udc_event, udc), -EALREADY);

	/* 6. usbd_shutdown(): EARLY, and the device can leave the bus. */
	zassert_ok(usbd_shutdown(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_early_disconnect(udc));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
}

/* The host controller is on before any connect: before uhc_init() it drops the connect event. */
static void *uhc_setup(void)
{
	zassert_ok(uhc_init(uhc, host_event, NULL));
	zassert_ok(uhc_enable(uhc));

	return NULL;
}

/*
 * After every case. A case that failed may have left its transfer queued, and
 * the host would send it again in every frame, even to a device that has left
 * the bus. Nothing here asserts: after a case, ztest takes a failed assertion
 * for a critical error and stops the run.
 */
static void uhc_after(void *fixture)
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
}

ZTEST_SUITE(usb_early_uhc, NULL, uhc_setup, NULL, uhc_after, NULL);
