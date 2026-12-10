/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Connects the device early, waits as the firmware waits for slow work, then
 * starts the device stack with the loopback function. If the start fails, the
 * device gives up as the firmware would: the stack lets the controller go, and
 * the device leaves the bus. One line reports what the library saw before the
 * stack started, and the result of the start.
 */

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/usb/usbd.h>

#include <plugnpwn/usb_early.h>

#include "test_device.h"

/*
 * Stands for the slow work. A host sends its first request at least about
 * 120 ms after the connect, so the stack answers a request that was kept for a
 * while.
 */
#define SLOW_WORK_MS 300

static int start_stack(void)
{
	int err;

	err = test_device_register();
	if (err != 0) {
		return err;
	}

	err = usbd_init(test_device_usbd());
	if (err != 0) {
		return err;
	}

	err = usbd_enable(test_device_usbd());
	if (err != 0) {
		/* Its error is returned; the shutdown only undoes the init. */
		(void)usbd_shutdown(test_device_usbd());
	}

	return err;
}

int main(void)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	struct pnp_usb_early_status early;
	struct pnp_usb_early_status after;
	int connect_err;
	int start_err;

	connect_err = pnp_usb_early_connect(udc);
	k_msleep(SLOW_WORK_MS);

	/* Read before the stack starts: the line goes out after it, so as not to delay it. */
	pnp_usb_early_status(&early);
	start_err = start_stack();
	if (start_err != 0) {
		/* The start's error is the one reported; in OFF there is nothing to disconnect. */
		(void)pnp_usb_early_disconnect(udc);
	}

	pnp_usb_early_status(&after);

	printk("usb_early: connect=%d resets=%u kept=%d request=%02x%02x start=%d handovers=%u\n",
	       connect_err, early.resets, early.kept ? 1 : 0, early.kept_setup[0],
	       early.kept_setup[1], start_err, after.handovers);

	return 0;
}
