/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The keyboard's speed guard, on a high-speed virtual device controller. With
 * CONFIG_USBD_MAX_SPEED_HIGH the device stack supports high speed, for which
 * the keyboard has no configuration, so init() refuses. With
 * CONFIG_USBD_MAX_SPEED_FULL the stack has no high-speed support and offers no
 * high-speed descriptors, so init() completes. The virtual controller takes its
 * speed from the devicetree and would still connect at high speed, so the test
 * never initialises the device stack and sends no transfers.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/usb_keyboard.h>

static const uint16_t manufacturer[] = u"Test maker";
static const uint16_t product[] = u"Test keyboard";
static const uint16_t serial[] = u"0001";

/* A valid identity, with a test pair of pid.codes, for private, in-house testing only. */
static const struct pnp_usb_keyboard_identity identity = {
	.vid = 0x1209U,
	.pid = 0x0001U,
	.manufacturer = {.chars = manufacturer, .len = ARRAY_SIZE(manufacturer) - 1U},
	.product = {.chars = product, .len = ARRAY_SIZE(product) - 1U},
	.serial = {.chars = serial, .len = ARRAY_SIZE(serial) - 1U},
};

ZTEST(usb_keyboard_speed, test_init_follows_max_speed)
{
	if (IS_ENABLED(CONFIG_USBD_MAX_SPEED_HIGH)) {
		zassert_equal(pnp_usb_keyboard_init(), -ENOTSUP, "init() accepted high speed");
		/* The refused call did not mark a started init. */
		zassert_equal(pnp_usb_keyboard_init(), -ENOTSUP, "a second init() was accepted");
		zassert_equal(pnp_usb_keyboard_present(&identity), -EPERM);
	} else {
		zassert_ok(pnp_usb_keyboard_init(), "init() refused full speed");
		zassert_equal(pnp_usb_keyboard_init(), -EALREADY);
	}
}

ZTEST_SUITE(usb_keyboard_speed, NULL, NULL, NULL, NULL, NULL);
