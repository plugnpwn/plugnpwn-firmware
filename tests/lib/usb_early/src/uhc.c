/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Cases C to Q, with the test as the host: it drives the virtual host
 * controller through the controller interface and sends only the requests
 * that a case needs, Set Address before any descriptor request in E to M.
 * The virtual bus has few packets, and a transfer that gets no reply uses
 * them up. So the test never sends to an address that the device does not
 * listen on, and it dequeues a pending transfer before the device leaves the
 * bus. When a case fails with its transfer queued, the after hook takes the
 * transfer back.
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

/* GET_DESCRIPTOR of the device, all 18 bytes. */
static const uint8_t get_device_desc_18[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x12, 0x00};

/* SET_CONFIGURATION 1, and GET_CONFIGURATION. */
static const uint8_t set_configuration_1[8] = {0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t get_configuration[8] = {0x80, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00};

/* GET_DESCRIPTOR of configuration 0, 9 bytes and 255 bytes: the requests that count. */
static const uint8_t get_config_desc_9[8] = {0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 0x09, 0x00};
static const uint8_t get_config_desc_255[8] = {0x80, 0x06, 0x00, 0x02, 0x00, 0x00, 0xff, 0x00};

/* GET_DESCRIPTOR of configuration index 1, 9 bytes: the test device has only index 0. */
static const uint8_t get_config_desc_index_1[8] = {0x80, 0x06, 0x01, 0x02, 0x00, 0x00, 0x09, 0x00};

/* GET_DESCRIPTOR of string 0, the language IDs, 255 bytes. */
static const uint8_t get_string_desc_0[8] = {0x80, 0x06, 0x00, 0x03, 0x00, 0x00, 0xff, 0x00};

/* The request for configuration 0, sent to interface 0: bmRequestType 0x81. */
static const uint8_t get_config_desc_iface[8] = {0x81, 0x06, 0x00, 0x02, 0x00, 0x00, 0x09, 0x00};

/* GET_DESCRIPTOR of the other-speed configuration, descriptor type 7. */
static const uint8_t get_other_speed_desc[8] = {0x80, 0x06, 0x00, 0x07, 0x00, 0x00, 0x09, 0x00};

/* GET_STATUS of the device, with the wValue of the request for configuration 0. */
static const uint8_t get_status_cfg_wvalue[8] = {0x80, 0x00, 0x00, 0x02, 0x00, 0x00, 0x02, 0x00};

/* The request for configuration 0 as a vendor and as a class request: 0xc0 and 0xa0. */
static const uint8_t get_config_desc_vendor[8] = {0xc0, 0x06, 0x00, 0x02, 0x00, 0x00, 0x09, 0x00};
static const uint8_t get_config_desc_class[8] = {0xa0, 0x06, 0x00, 0x02, 0x00, 0x00, 0x09, 0x00};

/* The request for configuration 0, sent to the device without data: bmRequestType 0x00. */
static const uint8_t get_config_desc_to_dev[8] = {0x00, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00};

/*
 * Requests that leave the count, with the result that the stack gives each
 * when they come in this order from the Address state. The last six differ
 * from the request for 9 bytes in one field that the rule looks at: the
 * recipient, the descriptor type, the request, the type (vendor, class)
 * and the direction. The rule does not look at wLength: GET_STATUS asks for
 * the 2 bytes that the stack answers, and the request to the device has no
 * data stage. All of the six but GET_STATUS end in a stall: the function of
 * interface 0 answers no request to the interface, the stack has an
 * other-speed configuration only on a high-speed controller, neither a class
 * nor a vendor handler of the device takes request 6, and the stack takes no
 * GET_DESCRIPTOR sent to the device.
 */
static const struct {
	const char *what;
	const uint8_t *setup;
	int result;
} uncounted_requests[] = {
	{"the device descriptor", get_device_desc_18, 0},
	{"string descriptor 0", get_string_desc_0, 0},
	{"SET_CONFIGURATION 1", set_configuration_1, 0},
	{"GET_CONFIGURATION", get_configuration, 0},
	{"bmRequestType 0x81", get_config_desc_iface, -EPIPE},
	{"the other-speed configuration", get_other_speed_desc, -EPIPE},
	{"GET_STATUS", get_status_cfg_wvalue, 0},
	{"bmRequestType 0xc0", get_config_desc_vendor, -EPIPE},
	{"bmRequestType 0xa0", get_config_desc_class, -EPIPE},
	{"bmRequestType 0x00", get_config_desc_to_dev, -EPIPE},
};

/*
 * Requests that differ from the standard form of SET_ADDRESS 6 in one field
 * each: the direction, the type or the recipient in bmRequestType, the
 * request, the address, wLength or wIndex. The standard form has
 * bmRequestType 0, bRequest 5, an address of at most 127, wIndex 0 and
 * wLength 0. Case I sends them in this order and leaves the last one to the
 * stack.
 */
static const struct {
	const char *what;
	uint8_t setup[8];
} set_address_other_forms[] = {
	{"to the host", {0x80, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00}},
	{"a vendor request", {0x40, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00}},
	{"to an interface", {0x01, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00}},
	{"another request", {0x00, 0x09, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00}},
	{"address 128", {0x00, 0x05, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00}},
	/* The test gives the transfer no buffer, so the host leaves the data stage out. */
	{"wLength 1", {0x00, 0x05, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00}},
	{"wIndex 1", {0x00, 0x05, 0x06, 0x00, 0x01, 0x00, 0x00, 0x00}},
};

/* The time that Set Address has to complete in. */
#define SET_ADDRESS_LIMIT_US (50U * USEC_PER_MSEC)

/* How long the hand-over waits for a status stage of the library that is still queued. */
#define HANDOVER_WAIT_US (50U * USEC_PER_MSEC)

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
/* Read just before the enqueue, and as soon as the transfer has come back. */
static uint32_t req_sent_ms;
static uint32_t req_sent_cyc;
static uint32_t req_done_cyc;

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

/* Queues the transfer in req, which comes back through host_event(). */
static void host_enqueue(void)
{
	int ret;

	k_sem_reset(&host_done);
	/* Set first: the transfer may come back before uhc_ep_enqueue() returns. */
	(void)atomic_set(&req_queued, 1);
	req_sent_ms = k_uptime_get_32();
	req_sent_cyc = k_cycle_get_32();
	ret = uhc_ep_enqueue(uhc, req.xfer);
	if (ret != 0) {
		(void)atomic_clear(&req_queued);
	}

	zassert_ok(ret);
}

/*
 * Queues a control request, without a data stage or with an IN data stage,
 * to the address in test_udev. The data stage gets a buffer of wLength bytes.
 * With no_status, the host ends a request without a data stage after its
 * SETUP and leaves out the status stage.
 */
static void host_queue(const uint8_t setup[8], bool no_status)
{
	/* Bit 7 of bmRequestType: the data stage goes to the host. */
	const bool in = (setup[0] & 0x80U) != 0U;
	const uint16_t length = sys_get_le16(&setup[6]);
	const uint8_t ep = (in && (length > 0U)) ? USB_CONTROL_EP_IN : USB_CONTROL_EP_OUT;

	req.buf = NULL;
	req.xfer = uhc_xfer_alloc(uhc, ep, &test_udev, NULL, NULL);
	zassert_not_null(req.xfer, "no transfer");
	memcpy(req.xfer->setup_pkt, setup, 8U);
	req.xfer->no_status = no_status ? 1U : 0U;

	if (ep == USB_CONTROL_EP_IN) {
		req.buf = uhc_xfer_buf_alloc(uhc, length);
		zassert_not_null(req.buf, "no buffer");
		zassert_ok(uhc_xfer_buf_add(uhc, req.xfer, req.buf));
	}

	host_enqueue();
}

/*
 * Queues only the status stage of a request without a data stage, to the
 * address in test_udev: the host collects the status stage of a request whose
 * SETUP it sent before. A use for tests only: the controller interface leaves
 * the transfer's stage member to the driver, and the virtual host controller
 * starts a control transfer at the stage it finds there.
 */
static void host_queue_status(void)
{
	req.buf = NULL;
	req.xfer = uhc_xfer_alloc(uhc, USB_CONTROL_EP_OUT, &test_udev, NULL, NULL);
	zassert_not_null(req.xfer, "no transfer");
	req.xfer->stage = UHC_CONTROL_STAGE_STATUS;

	host_enqueue();
}

static void host_submit(const uint8_t setup[8])
{
	host_queue(setup, false);
}

/* SET_ADDRESS to @p address, sent to the address in test_udev. */
static void host_submit_set_address(uint8_t address, bool no_status)
{
	const uint8_t setup[8] = {0x00, 0x05, address, 0x00, 0x00, 0x00, 0x00, 0x00};

	host_queue(setup, no_status);
}

/* The result of the queued transfer once it comes back, or -EAGAIN. */
static int host_wait(k_timeout_t timeout)
{
	if (k_sem_take(&host_done, timeout) != 0) {
		return -EAGAIN;
	}

	req_done_cyc = k_cycle_get_32();

	return host_done_err;
}

/* From the enqueue of the latest transfer until it came back. */
static uint32_t host_duration_us(void)
{
	return k_cyc_to_us_floor32(req_done_cyc - req_sent_cyc);
}

/*
 * Polls the status after each sleep of at least 1 ms, for at most 1 s, until
 * it shows a kept request. Returns the uptime of the poll that showed it, or 0.
 */
static uint32_t poll_kept(struct pnp_usb_early_status *const status)
{
	const k_timepoint_t end = sys_timepoint_calc(K_SECONDS(1));

	do {
		k_msleep(1);
		pnp_usb_early_status(status);
		if (status->kept) {
			return k_uptime_get_32();
		}
	} while (!sys_timepoint_expired(end));

	return 0U;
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
	int ret;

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
	 * So is a controller that expects its address before the status stage.
	 * The virtual controller does not: the test sets the capability for one
	 * call and clears it before it asserts.
	 */
	udc_data->caps.addr_before_status = 1U;
	ret = pnp_usb_early_connect(udc);
	udc_data->caps.addr_before_status = 0U;
	zassert_equal(ret, -ENOTSUP);
	zassert_false(udc_is_initialized(udc), "the refused controller was initialised");
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);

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

ZTEST(usb_early_uhc, test_e_set_address_early)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	struct usb_device_descriptor desc;
	uint32_t set_address_us;
	uint32_t kept_at;

	/* E starts from OFF, with nothing on the bus. */
	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "E does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));

	/* 2. Set Address 5, sent to address 0, completes in time without the stack. */
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address failed");
	set_address_us = host_duration_us();
	zassert_ok(host_free());
	TC_PRINT("early Set Address completed in %u us\n", set_address_us);
	zassert_true(set_address_us < SET_ADDRESS_LIMIT_US, "Set Address took %u us",
		     set_address_us);
	zassert_false(test_device_usbd()->status.initialized, "the device stack is initialised");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	zassert_equal(status.early_address, 5U);
	zassert_equal(status.early_set_addresses, base.early_set_addresses + 1U);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.foreign_transfers, base.foreign_transfers);
	zassert_equal(status.errors, base.errors);
	zassert_false(status.kept, "a request is kept");
	test_udev.addr = 5U;

	/* 3. The device keeps the request at its new address, and notes when it came. */
	host_submit(get_device_desc_8);
	kept_at = poll_kept(&status);
	zassert_not_equal(kept_at, 0U, "no request kept within 1 s");
	zassert_mem_equal(status.kept_setup, get_device_desc_8, sizeof(get_device_desc_8));
	zassert_true((status.kept_ms >= req_sent_ms) && (status.kept_ms <= kept_at),
		     "kept at %u ms, not within %u to %u ms", status.kept_ms, req_sent_ms, kept_at);
	k_msleep(300);
	zassert_equal(k_sem_count_get(&host_done), 0U, "the request was answered");
	pnp_usb_early_status(&status);
	zassert_true(status.kept, "the request is no longer kept");

	/* 4. The stack starts at address 5 and answers the kept request. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 5U);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());

	/* 5. The full device descriptor carries the IDs of step 4. */
	host_submit(get_device_desc_18);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, sizeof(desc));
	memcpy(&desc, req.buf->data, sizeof(desc));
	zassert_ok(host_free());
	zassert_equal(sys_le16_to_cpu(desc.idVendor), TEST_DEVICE_VID);
	zassert_equal(sys_le16_to_cpu(desc.idProduct), TEST_DEVICE_PID);

	/* 6. No stall: the stack is in the Address state. */
	host_submit(set_configuration_1);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Configuration failed");
	zassert_ok(host_free());

	/* 7. The configuration is 1. */
	host_submit(get_configuration);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 1U);
	zassert_equal(req.buf->data[0], 1U);
	zassert_ok(host_free());

	/* Between E and F: nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
}

ZTEST(usb_early_uhc, test_f_resets_around_set_address)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	uint32_t resets;
	uint32_t set_addresses;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "F does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));

	/* 2. Set Address 5 completes. */
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 5 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 5U);
	test_udev.addr = 5U;

	/* 3. A reset takes the address away. */
	resets = status.resets;
	zassert_ok(uhc_bus_reset(uhc));
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 0U);
	zassert_equal(status.resets, resets + 1U);
	test_udev.addr = 0U;

	/* 4. The device listens on address 0 again: Set Address 7 completes. */
	host_submit_set_address(7U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 7 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 7U);
	test_udev.addr = 7U;

	/*
	 * 5. Set Address 9 without its status stage: the library's status
	 * buffer stays queued, across a reset.
	 */
	host_submit_set_address(9U, true);
	zassert_ok(host_wait(K_SECONDS(1)), "the SETUP of Set Address 9 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 1U);
	zassert_equal(status.early_address, 7U);
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 0U);
	zassert_equal(status.buffers_in_use, 1U);

	/*
	 * 6. Set Address 3 completes. Its SETUP returned the abandoned status
	 * buffer, which the library freed without counting a Set Address.
	 */
	set_addresses = status.early_set_addresses;
	host_submit_set_address(3U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 3 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 3U);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.early_set_addresses, set_addresses + 1U);
	zassert_equal(status.early_set_addresses, base.early_set_addresses + 3U);
	zassert_equal(status.foreign_transfers, base.foreign_transfers);
	zassert_equal(status.errors, base.errors);
	test_udev.addr = 3U;

	/* 7. Kept at address 3; the stack takes over there and answers. */
	host_submit(get_device_desc_8);
	zassert_not_equal(poll_kept(&status), 0U, "no request kept within 1 s");
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.handed_address, 3U);
	host_submit(set_configuration_1);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Configuration failed at address 3");
	zassert_ok(host_free());

	/* Between F and G: nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
}

ZTEST(usb_early_uhc, test_g_queued_status_stage)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status before;
	struct pnp_usb_early_status status;
	uint32_t enable_cyc;
	uint32_t enable_us;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "G does not start from OFF");

	/* 1. The device connects early, the host resets the bus, and Set Address 5 completes. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 5 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 5U);
	test_udev.addr = 5U;

	/*
	 * 2. Set Address 7 without its status stage: the host ends the transfer
	 * after the SETUP, and the library's status buffer stays queued.
	 */
	host_submit_set_address(7U, true);
	zassert_ok(host_wait(K_SECONDS(1)), "the SETUP of Set Address 7 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 1U);
	zassert_equal(status.early_address, 5U);

	/*
	 * 3. The hand-over waits for the status stage, then dequeues it and
	 * frees it. The stack starts at address 5, in the Address state.
	 */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	enable_cyc = k_cycle_get_32();
	zassert_ok(usbd_enable(test_device_usbd()));
	enable_us = k_cyc_to_us_floor32(k_cycle_get_32() - enable_cyc);
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_ADDRESS,
		      "the stack is not in the Address state");
	TC_PRINT("hand-over with a queued status stage: usbd_enable() returned after %u us\n",
		 enable_us);
	zassert_true(enable_us >= HANDOVER_WAIT_US, "usbd_enable() returned after %u us",
		     enable_us);
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.errors, base.errors);
	zassert_equal(status.handed_address, 5U);
	/* Set Address 5; Set Address 7 never reached its status stage. */
	zassert_equal(status.early_set_addresses, base.early_set_addresses + 1U);

	/* The stack answers at address 5, and Set Configuration finds the Address state. */
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());
	host_submit(set_configuration_1);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Configuration failed at address 5");
	zassert_ok(host_free());

	/* 4. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;

	/* 5. Connected early again, Set Address 9 leaves the library's status buffer queued. */
	pnp_usb_early_status(&before);
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	host_submit_set_address(9U, true);
	zassert_ok(host_wait(K_SECONDS(1)), "the SETUP of Set Address 9 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 1U);
	zassert_equal(status.early_address, 0U);

	/* 6. The disconnect dequeues the status buffer, and the library frees it. */
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_early_disconnect(udc));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.errors, before.errors);
	zassert_equal(status.early_set_addresses, before.early_set_addresses);

	/*
	 * 7. The stack starts again by itself. The hand-over of step 3, at
	 * address 5, does not carry over: the stack is in its default state.
	 */
	pnp_usb_early_status(&before);
	zassert_equal(before.handed_address, 5U);
	zassert_ok(test_device_register());
	k_sem_reset(&host_connected);
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_DEFAULT,
		      "the stack is not in its default state");
	pnp_usb_early_status(&status);
	zassert_equal(status.handovers, before.handovers);
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
}

ZTEST(usb_early_uhc, test_h_reset_overtakes_set_address)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	uint32_t set_addresses;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "H does not start from OFF");

	/* 1. The device connects early, the host resets the bus, and Set Address 5 completes. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 5 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 5U);
	test_udev.addr = 5U;

	/*
	 * 2. Set Address 11 without its status stage: the host ends the transfer
	 * after the SETUP, and the library's status buffer stays queued.
	 */
	host_submit_set_address(11U, true);
	zassert_ok(host_wait(K_SECONDS(1)), "the SETUP of Set Address 11 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 1U);
	zassert_equal(status.early_address, 5U);

	/*
	 * 3. A reset overtakes it. The library's reset path takes the early
	 * address away, and the status buffer stays queued: a bus reset returns
	 * no buffer on the virtual controller.
	 */
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 0U);
	zassert_equal(status.buffers_in_use, 1U);
	set_addresses = status.early_set_addresses;

	/* 4. The host collects only the status stage of the abandoned request, at address 0. */
	host_queue_status();
	zassert_ok(host_wait(K_SECONDS(1)), "the status stage of Set Address 11 failed");
	zassert_ok(host_free());

	/* 5. The buffer came back, and the device stayed at address 0. */
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.early_address, 0U, "the device took address %u", status.early_address);
	zassert_equal(status.errors, base.errors);
	zassert_equal(status.early_set_addresses, set_addresses);
	host_submit_set_address(3U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 3 failed at address 0");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.early_address, 3U);
	test_udev.addr = 3U;

	/* 6. Nothing is pending, and the device leaves the bus. */
	k_sem_reset(&host_removed);
	zassert_ok(pnp_usb_early_disconnect(udc));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_i_nonstandard_set_address)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "I does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/*
	 * 2. Each of the other forms, sent to address 0: the library queues
	 * nothing, and the request stays kept for the stack. The host gives up
	 * each request but the last before it sends the next.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(set_address_other_forms); i++) {
		const char *const what = set_address_other_forms[i].what;
		const uint8_t *const setup = set_address_other_forms[i].setup;

		host_submit(setup);
		k_msleep(100);
		pnp_usb_early_status(&status);
		zassert_equal(status.buffers_in_use, 0U, "%s: the library queued a buffer", what);
		zassert_equal(status.early_address, 0U, "%s: the device took address %u", what,
			      status.early_address);
		zassert_equal(status.early_set_addresses, base.early_set_addresses,
			      "%s: an early Set Address was counted", what);
		/* The library saw the request arrive and left it in the cache. */
		zassert_true(status.kept_ms >= req_sent_ms, "%s: kept at %u ms, sent at %u ms",
			     what, status.kept_ms, req_sent_ms);
		zassert_mem_equal(status.kept_setup, setup, 8U, "%s: the request is not kept",
				  what);
		zassert_equal(k_sem_count_get(&host_done), 0U, "%s: the request was answered",
			      what);

		if ((i + 1U) < ARRAY_SIZE(set_address_other_forms)) {
			zassert_ok(uhc_ep_dequeue(uhc, req.xfer));
			zassert_equal(host_wait(K_SECONDS(1)), -ECONNRESET, "%s: not given up",
				      what);
			zassert_ok(host_free());
			/*
			 * A packet of the cancelled transfer may still be on the
			 * bus: the device answers it.
			 */
			k_msleep(20);
		}
	}

	/*
	 * 3. The stack takes the controller over, without an early address and
	 * so in its default state, and refuses the kept request with a stall.
	 */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_DEFAULT,
		      "the stack is not in its default state");
	zassert_equal(host_wait(K_SECONDS(1)), -EPIPE, "the stack did not refuse the request");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 0U);

	/* 4. The device stayed at address 0; the next SETUP clears the stall. */
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());

	/* 5. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_j_set_address_claimed)
{
	static const uint8_t set_address_6[8] = {0x00, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00};
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "J does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/* 2. usbd_init(): the library keeps the controller for the stack. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_CLAIMED);

	/*
	 * 3. Set Address 6 in its standard form, sent to address 0 between
	 * usbd_init() and usbd_enable(): the library queues nothing, and the
	 * request stays kept for the stack.
	 */
	host_submit(set_address_6);
	k_msleep(100);
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 0U, "the library queued a buffer");
	zassert_equal(status.early_address, 0U, "the device took address %u", status.early_address);
	zassert_equal(status.early_set_addresses, base.early_set_addresses,
		      "an early Set Address was counted");
	zassert_true(status.kept_ms >= req_sent_ms, "kept at %u ms, sent at %u ms", status.kept_ms,
		     req_sent_ms);
	zassert_mem_equal(status.kept_setup, set_address_6, 8U, "the request is not kept");
	zassert_equal(k_sem_count_get(&host_done), 0U, "the request was answered");

	/* 4. The stack takes the controller over and completes the kept Set Address. */
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)), "the stack did not complete Set Address");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 0U);
	zassert_equal(status.early_set_addresses, base.early_set_addresses);

	/* 5. The device answers at address 6. */
	test_udev.addr = 6U;
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());

	/* 6. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

/* Case K starts the stack from a thread at a preemptible priority, the main thread's default. */
#define CALLER_PRIORITY K_PRIO_PREEMPT(0)

/* usbd_init() and usbd_enable() used 368 bytes of it in QEMU. */
#define CALLER_STACK_SIZE 1024

static K_THREAD_STACK_DEFINE(caller_stack, CALLER_STACK_SIZE);
static struct k_thread caller_thread;
/* What usbd_init() and usbd_enable() returned in that thread. */
static int caller_init_ret;
static int caller_enable_ret;

/* Starts the stack, as an application does from its main thread. */
static void caller_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	caller_init_ret = usbd_init(test_device_usbd());
	if (caller_init_ret == 0) {
		caller_enable_ret = usbd_enable(test_device_usbd());
	}
}

ZTEST(usb_early_uhc, test_k_enable_from_preemptible_thread)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	k_tid_t caller;
	int ret;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "K does not start from OFF");

	/* 1. The device connects early, the host resets the bus, and Set Address 5 completes. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 5 failed");
	zassert_ok(host_free());
	zassert_equal(status_now().early_address, 5U);
	test_udev.addr = 5U;

	/* 2. Get Configuration is kept. In its default state the stack refuses it with a stall. */
	host_submit(get_configuration);
	zassert_not_equal(poll_kept(&status), 0U, "no request kept within 1 s");
	zassert_mem_equal(status.kept_setup, get_configuration, sizeof(get_configuration));

	/*
	 * 3. usbd_init() and usbd_enable() in a preemptible thread, which the test
	 * joins. The stack's thread is cooperative: it would run as soon as
	 * usbd_enable() unlocks the scheduler, before the Address state is set,
	 * if the wrap of usbd_enable() did not keep the scheduler locked.
	 */
	zassert_ok(test_device_register());
	caller_init_ret = -EINPROGRESS;
	caller_enable_ret = -EINPROGRESS;
	caller = k_thread_create(&caller_thread, caller_stack, K_THREAD_STACK_SIZEOF(caller_stack),
				 caller_entry, NULL, NULL, NULL, CALLER_PRIORITY, 0, K_NO_WAIT);
	ret = k_thread_join(caller, K_SECONDS(1));
	if (ret != 0) {
		/* It must not run on into the next case. */
		k_thread_abort(caller);
	}

	zassert_ok(ret, "the thread did not end within 1 s");
	zassert_ok(caller_init_ret);
	zassert_ok(caller_enable_ret);

	/* 4. The stack answers the kept request in the Address state: configuration 0. */
	zassert_ok(host_wait(K_SECONDS(1)), "the stack refused Get Configuration");
	zassert_equal(req.buf->len, 1U);
	zassert_equal(req.buf->data[0], 0U);
	zassert_ok(host_free());
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_ADDRESS,
		      "the stack is not in the Address state");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 5U);
	zassert_equal(status.errors, base.errors);

	/* 5. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_l_status_stage_ends_wait)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	uint32_t enable_cyc;
	uint32_t enable_us;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "L does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/*
	 * 2. Set Address 7 without its status stage, sent to address 0: the host
	 * ends the transfer after the SETUP, and the library's status buffer
	 * stays queued.
	 */
	host_submit_set_address(7U, true);
	zassert_ok(host_wait(K_SECONDS(1)), "the SETUP of Set Address 7 failed");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.buffers_in_use, 1U);
	zassert_equal(status.early_address, 0U);

	/*
	 * 3. After usbd_init(), the host collects the status stage at address 0
	 * while the hand-over waits for it. The test's thread is cooperative, so
	 * the host controller sends nothing before usbd_enable() starts to wait.
	 */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	host_queue_status();
	enable_cyc = k_cycle_get_32();
	zassert_ok(usbd_enable(test_device_usbd()));
	enable_us = k_cyc_to_us_floor32(k_cycle_get_32() - enable_cyc);
	TC_PRINT("hand-over with the status stage collected: usbd_enable() returned after %u us\n",
		 enable_us);
	zassert_true(enable_us < HANDOVER_WAIT_US, "usbd_enable() returned after %u us", enable_us);
	zassert_ok(host_wait(K_SECONDS(1)), "the status stage of Set Address 7 failed");
	zassert_ok(host_free());

	/* 4. The library applied address 7 before the hand-over, and the stack starts there. */
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_ADDRESS,
		      "the stack is not in the Address state");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 7U);
	zassert_equal(status.early_set_addresses, base.early_set_addresses + 1U);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.errors, base.errors);

	/* 5. The stack answers at address 7. */
	test_udev.addr = 7U;
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());

	/* 6. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_m_set_address_without_buffers)
{
	static const uint8_t set_address_9[8] = {0x00, 0x05, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00};
	/* Room for the whole pool of the controller layer. */
	struct net_buf *bufs[CONFIG_UDC_BUF_COUNT];
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	uint32_t kept_at;
	size_t not_freed = 0U;
	size_t taken;

	pnp_usb_early_status(&base);
	zassert_equal(base.state, PNP_USB_EARLY_STATE_OFF, "M does not start from OFF");

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/* 2. The test takes every buffer of the pool; one without data takes no memory of it. */
	for (taken = 0U; taken < ARRAY_SIZE(bufs); taken++) {
		bufs[taken] = udc_ep_buf_alloc(udc, USB_CONTROL_EP_OUT, 0U);
		if (bufs[taken] == NULL) {
			break;
		}
	}

	/*
	 * 3. Set Address 9, sent to address 0: the library finds no buffer, counts
	 * an error and leaves the request kept for the stack. The controller layer
	 * logs the failed allocation, "Failed to allocate net_buf": that is
	 * expected. The buffers go back before the case checks the outcome, so
	 * that a failed check leaves the pool whole.
	 */
	host_submit(set_address_9);
	kept_at = poll_kept(&status);
	for (size_t i = 0U; i < taken; i++) {
		if (udc_ep_buf_free(udc, bufs[i]) != 0) {
			not_freed++;
		}
	}

	zassert_equal(not_freed, 0U, "%zu buffers did not go back", not_freed);
	zassert_not_equal(kept_at, 0U, "no request kept within 1 s");
	pnp_usb_early_status(&status);
	zassert_true(status.kept, "the request is no longer kept");
	zassert_mem_equal(status.kept_setup, set_address_9, 8U, "the request is not kept");
	zassert_equal(status.errors, base.errors + 1U);
	zassert_equal(status.buffers_in_use, 0U);
	zassert_equal(status.early_address, 0U, "the device took address %u", status.early_address);
	zassert_equal(status.early_set_addresses, base.early_set_addresses);
	zassert_equal(k_sem_count_get(&host_done), 0U, "the request was answered");

	/* 4. The stack takes the controller over and completes the kept Set Address. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)), "the stack did not complete Set Address");
	zassert_ok(host_free());
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.handed_address, 0U);
	zassert_equal(status.early_set_addresses, base.early_set_addresses);
	zassert_equal(status.errors, base.errors + 1U);

	/* 5. The device answers at address 9. */
	test_udev.addr = 9U;
	host_submit(get_device_desc_8);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());

	/* 6. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_n_count_kept_request)
{
	struct pnp_usb_early_status status;
	uint32_t base;

	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF, "N does not start from OFF");
	base = pnp_usb_early_request_count();

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/* 2. The host's first request is for the configuration descriptor: kept, and counted. */
	host_submit(get_config_desc_9);
	zassert_not_equal(poll_kept(&status), 0U, "no request kept within 1 s");
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	zassert_mem_equal(status.kept_setup, get_config_desc_9, sizeof(get_config_desc_9));
	zassert_equal(pnp_usb_early_request_count(), base + 1U);

	/* 3. usbd_init(): the library keeps the controller, and the count stays. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_CLAIMED);
	zassert_equal(pnp_usb_early_request_count(), base + 1U);

	/* 4. The stack answers the kept request, which does not count again. */
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 9U);
	zassert_equal(req.buf->data[1], USB_DESC_CONFIGURATION);
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 1U, "the answer was counted");

	/* 5. The device leaves the bus, connects early again, and the host resets the bus. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	zassert_equal(pnp_usb_early_request_count(), base + 1U,
		      "a disconnect, a connect or a reset changed the count");

	/* 6. A first request that comes after usbd_init() is kept and counted once as well. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	host_submit(get_config_desc_9);
	zassert_not_equal(poll_kept(&status), 0U, "no request kept within 1 s");
	zassert_equal(status.state, PNP_USB_EARLY_STATE_CLAIMED);
	zassert_mem_equal(status.kept_setup, get_config_desc_9, sizeof(get_config_desc_9));
	zassert_equal(pnp_usb_early_request_count(), base + 2U);
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 9U);
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 2U, "the answer was counted");

	/* 7. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_o_count_kept_other_request)
{
	struct pnp_usb_early_status status;
	uint32_t base;

	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF, "O does not start from OFF");
	base = pnp_usb_early_request_count();

	/* 1. The device connects early, and the host resets the bus. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/* 2. The host's first request is for the device descriptor: kept, and not counted. */
	host_submit(get_device_desc_8);
	zassert_not_equal(poll_kept(&status), 0U, "no request kept within 1 s");
	zassert_mem_equal(status.kept_setup, get_device_desc_8, sizeof(get_device_desc_8));
	zassert_equal(pnp_usb_early_request_count(), base, "the request was counted");

	/* 3. The stack answers it, and the count stays. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, 8U);
	zassert_mem_equal(req.buf->data, test_device_usbd()->fs_desc, 8U);
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base, "the answer was counted");

	/* 4. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_p_count_by_the_rule)
{
	uint8_t get_config_desc_full[8];
	struct usb_cfg_descriptor cfg;
	uint32_t base;
	uint16_t total;

	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF, "P does not start from OFF");
	base = pnp_usb_early_request_count();

	/* 1. The device connects early, the host resets the bus, and Set Address 5 completes. */
	k_sem_reset(&host_connected);
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;
	host_submit_set_address(5U, false);
	zassert_ok(host_wait(K_SECONDS(1)), "Set Address 5 failed");
	zassert_ok(host_free());
	test_udev.addr = 5U;

	/* 2. The stack takes the controller over at address 5, in the Address state. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_equal(test_device_usbd()->ch9_data.state, USBD_STATE_ADDRESS,
		      "the stack is not in the Address state");
	zassert_equal(pnp_usb_early_request_count(), base);

	/* 3. The configuration descriptor, 9 bytes: counted once. */
	host_submit(get_config_desc_9);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, sizeof(cfg));
	memcpy(&cfg, req.buf->data, sizeof(cfg));
	zassert_ok(host_free());
	zassert_equal(cfg.bDescriptorType, USB_DESC_CONFIGURATION);
	total = sys_le16_to_cpu(cfg.wTotalLength);
	zassert_true(total > sizeof(cfg), "wTotalLength %u", total);
	zassert_equal(pnp_usb_early_request_count(), base + 1U);

	/* 4. 255 bytes, more than the descriptor has: counted once. */
	host_submit(get_config_desc_255);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, MIN(total, 255U));
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 2U);

	/* 5. The full length: counted once. */
	memcpy(get_config_desc_full, get_config_desc_9, sizeof(get_config_desc_full));
	sys_put_le16(total, &get_config_desc_full[6]);
	host_submit(get_config_desc_full);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_equal(req.buf->len, total);
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 3U);

	/*
	 * 6. Configuration index 1, which the test device does not have: the
	 * stack refuses the request with a stall, and it counts once all the
	 * same, as neither the index nor the answer matters. The stack logs
	 * "Configuration descriptor 2 not found": that is expected.
	 */
	host_submit(get_config_desc_index_1);
	zassert_equal(host_wait(K_SECONDS(1)), -EPIPE, "index 1 was not refused");
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 4U, "index 1 was not counted");

	/* 7. The other requests get their answers and leave the count. */
	for (size_t i = 0; i < ARRAY_SIZE(uncounted_requests); i++) {
		const char *const what = uncounted_requests[i].what;

		host_submit(uncounted_requests[i].setup);
		zassert_equal(host_wait(K_SECONDS(1)), uncounted_requests[i].result,
			      "%s: another result", what);
		zassert_ok(host_free());
		zassert_equal(pnp_usb_early_request_count(), base + 4U, "%s was counted", what);
	}

	/* 8. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	test_udev.addr = 0U;
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
}

ZTEST(usb_early_uhc, test_q_count_goes_on)
{
	uint32_t base;

	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF, "Q does not start from OFF");
	base = pnp_usb_early_request_count();

	/* 1. The stack starts by itself, without an early connect, and the host resets the bus. */
	zassert_ok(test_device_register());
	k_sem_reset(&host_connected);
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	test_udev.addr = 0U;

	/* 2. A request for the configuration descriptor counts with the library in OFF. */
	host_submit(get_config_desc_9);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 1U);

	/* 3. A bus reset leaves the count, and it goes on. */
	zassert_ok(uhc_bus_reset(uhc));
	zassert_equal(pnp_usb_early_request_count(), base + 1U, "the reset changed the count");
	host_submit(get_config_desc_9);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 2U);

	/* 4. The device is presented anew: the count stays, and it goes on. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	zassert_ok(test_device_register());
	k_sem_reset(&host_connected);
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_connected, K_SECONDS(1)), "the host saw no device connect");
	zassert_ok(uhc_bus_reset(uhc));
	zassert_equal(pnp_usb_early_request_count(), base + 2U,
		      "the new presentation changed the count");
	host_submit(get_config_desc_9);
	zassert_ok(host_wait(K_SECONDS(1)));
	zassert_ok(host_free());
	zassert_equal(pnp_usb_early_request_count(), base + 3U);

	/* 5. Nothing is pending, and the stack lets the controller go. */
	k_sem_reset(&host_removed);
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_ok(k_sem_take(&host_removed, K_SECONDS(1)), "the host did not see the device go");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	zassert_equal(status_now().state, PNP_USB_EARLY_STATE_OFF);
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
