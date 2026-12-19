/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Cases A, B and R, with Zephyr's host stack on the virtual host controller as
 * the host. The host stack enumerates a device on its own, and its first
 * request is always the device descriptor.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/ztest.h>

#include <plugnpwn/usb_early.h>

/* A private header of the host stack: the host's view of the device. */
#include <usbh_device.h>

#include "test_device.h"

USBH_CONTROLLER_DEFINE(test_uhs, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

/* The host's first request: GET_DESCRIPTOR of the device, 8 bytes. */
static const uint8_t first_request[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00};

/* Every wait polls once per millisecond and sleeps in between. */
#define WAIT_MS(cond, ms) WAIT_FOR((cond), (ms) * USEC_PER_MSEC, k_msleep(1))

static bool request_kept(void)
{
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&status);

	return status.kept;
}

/* The host has read the full device descriptor: the IDs are past its first 8 bytes. */
static bool host_has_ids(void)
{
	const struct usb_device *udev = usbh_device_get_any(&test_uhs);

	return (udev != NULL) && (udev->dev_desc.idVendor == TEST_DEVICE_VID) &&
	       (udev->dev_desc.idProduct == TEST_DEVICE_PID);
}

static bool host_configured(void)
{
	const struct usb_device *udev = usbh_device_get_any(&test_uhs);

	return (udev != NULL) && (udev->state == USB_STATE_CONFIGURED);
}

static bool host_has_device(void)
{
	return usbh_device_get_any(&test_uhs) != NULL;
}

ZTEST(usb_early_host_stack, test_a_kept_request)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;
	const struct usb_device *udev;
	int64_t kept_at;
	int64_t enabled_at;
	int64_t ids_at;
	int64_t configured_at;

	pnp_usb_early_status(&base);

	/* 1. The host. */
	zassert_ok(usbh_init(&test_uhs));
	zassert_ok(usbh_enable(&test_uhs));

	/* 2. The device connects before its stack exists. */
	zassert_ok(pnp_usb_early_connect(udc));

	/* 3. The host's first request is kept. */
	zassert_true(WAIT_MS(request_kept(), 1000), "no request kept within 1 s");
	kept_at = k_uptime_get();
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_EARLY);
	zassert_mem_equal(status.kept_setup, first_request, sizeof(first_request));
	zassert_true(status.resets > base.resets, "no reset counted");
	zassert_equal(status.foreign_transfers, base.foreign_transfers);

	/* 4. The host waits, with the device at the default address. */
	k_msleep(300);
	pnp_usb_early_status(&status);
	zassert_true(status.kept, "the request is no longer kept");
	zassert_mem_equal(status.kept_setup, first_request, sizeof(first_request));
	udev = usbh_device_get_any(&test_uhs);
	zassert_not_null(udev, "the host has no device");
	zassert_equal(udev->state, USB_STATE_DEFAULT);
	zassert_equal(udev->addr, 0U);

	/* 5. The identity becomes known, and the stack starts. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	enabled_at = k_uptime_get();
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.kept_inits, base.kept_inits + 1U);
	zassert_equal(status.handovers, base.handovers + 1U);
	zassert_equal(status.foreign_transfers, base.foreign_transfers);

	/* 6. The host reads the descriptor with the new IDs and configures the device. */
	zassert_true(WAIT_MS(host_has_ids(), 2000), "no device descriptor with the IDs");
	ids_at = k_uptime_get();
	zassert_true(WAIT_MS(host_configured(), 2000), "the device is not configured");
	configured_at = k_uptime_get();
	zassert_true(configured_at - enabled_at <= 2000, "configured %u ms after usbd_enable()",
		     (uint32_t)(configured_at - enabled_at));

	TC_PRINT("request kept from its first sight to usbd_enable(): %u ms\n",
		 (uint32_t)(enabled_at - kept_at));
	TC_PRINT("after usbd_enable(): device descriptor read in %u ms, configured in %u ms\n",
		 (uint32_t)(ids_at - enabled_at), (uint32_t)(configured_at - enabled_at));
}

ZTEST(usb_early_host_stack, test_b_pass_through)
{
	struct pnp_usb_early_status base;
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&base);

	/* 1. The host sees the device go. */
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_true(WAIT_MS(!host_has_device(), 1000), "the host still has the device");

	/* 2. The real enable runs, and the host enumerates again. */
	zassert_ok(usbd_enable(test_device_usbd()));
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF);
	zassert_equal(status.passed_enables, base.passed_enables + 1U);
	zassert_equal(status.handovers, base.handovers);
	zassert_true(WAIT_MS(host_configured(), 2000), "the device is not configured within 2 s");
	zassert_true(host_has_ids(), "the device descriptor does not carry the IDs");
}

ZTEST(usb_early_host_stack, test_r_count_one_enumeration)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	struct pnp_usb_early_status status;
	uint32_t before;
	uint32_t counted;

	/* 1. The device leaves the bus, and the stack lets the controller go. */
	zassert_ok(usbd_disable(test_device_usbd()));
	zassert_true(WAIT_MS(!host_has_device(), 1000), "the host still has the device");
	zassert_ok(usbd_shutdown(test_device_usbd()));
	before = pnp_usb_early_request_count();

	/* 2. The device connects early: the host's first request is kept, and not counted. */
	zassert_ok(pnp_usb_early_connect(udc));
	zassert_true(WAIT_MS(request_kept(), 1000), "no request kept within 1 s");
	pnp_usb_early_status(&status);
	zassert_mem_equal(status.kept_setup, first_request, sizeof(first_request));
	zassert_equal(pnp_usb_early_request_count(), before, "the first request was counted");

	/* 3. The stack starts, and the host configures the device. */
	zassert_ok(test_device_register());
	zassert_ok(usbd_init(test_device_usbd()));
	zassert_ok(usbd_enable(test_device_usbd()));
	zassert_true(WAIT_MS(host_configured(), 2000), "the device is not configured within 2 s");
	/* A request that the host stack sent after the configuration would come in this time. */
	k_msleep(100);

	/*
	 * 4. The host stack reads the descriptor of a configuration twice as it
	 * sets the configuration, 9 bytes and then wTotalLength, and it sets each
	 * configuration of a device at most once. The test device has one.
	 */
	counted = pnp_usb_early_request_count() - before;
	TC_PRINT("the host stack's enumeration: %u requests for the configuration descriptor\n",
		 counted);
	zassert_equal(counted, 2U, "%u requests for the configuration descriptor", counted);
}

ZTEST_SUITE(usb_early_host_stack, NULL, NULL, NULL, NULL, NULL);
