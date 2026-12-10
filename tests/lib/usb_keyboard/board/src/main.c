/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Presents the keyboard with a test identity, waits for the host to configure
 * it, presses and releases Left Shift, which types nothing on the host, and
 * reports the results on one line.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_keyboard.h>

/* A test pair of pid.codes, for private, in-house testing only. */
#define TEST_VID 0x1209U
#define TEST_PID 0x0001U

/* How long the host has for each step of its enumeration. */
#define CHANGE_TIMEOUT K_SECONDS(10)

/* How long the host has to take a report. */
#define SENT_TIMEOUT K_MSEC(100)

static const uint16_t manufacturer[] = u"PlugnPwn";
static const uint16_t product[] = u"Keyboard build test";
static const uint16_t serial[] = u"0001";

static int send_report(const uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE])
{
	int err;

	err = pnp_usb_keyboard_send(report);
	if (err != 0) {
		return err;
	}

	return pnp_usb_keyboard_wait_sent(SENT_TIMEOUT);
}

/* Left Shift, pressed and released: a modifier alone, with no key usage. */
static int tap_left_shift(void)
{
	const uint8_t press[PNP_USB_KEYBOARD_REPORT_SIZE] = {0x02U};
	const uint8_t release[PNP_USB_KEYBOARD_REPORT_SIZE] = {0};
	int err;

	err = send_report(press);
	if (err != 0) {
		return err;
	}

	return send_report(release);
}

int main(void)
{
	const struct pnp_usb_keyboard_identity id = {
		.vid = TEST_VID,
		.pid = TEST_PID,
		.manufacturer = {.chars = manufacturer, .len = ARRAY_SIZE(manufacturer) - 1U},
		.product = {.chars = product, .len = ARRAY_SIZE(product) - 1U},
		.serial = {.chars = serial, .len = ARRAY_SIZE(serial) - 1U},
	};
	int init_err;
	int present_err;
	int tap_err = -EAGAIN;

	init_err = pnp_usb_keyboard_init();
	present_err = pnp_usb_keyboard_present(&id);

	/* Each change of the configuration state gives one take. */
	while (!pnp_usb_keyboard_ready(NULL)) {
		if (pnp_usb_keyboard_wait_change(CHANGE_TIMEOUT) != 0) {
			break;
		}
	}

	if (pnp_usb_keyboard_ready(NULL)) {
		tap_err = tap_left_shift();
	}

	printk("usb_keyboard: init=%d present=%d tap=%d leds=0x%02x\n", init_err, present_err,
	       tap_err, pnp_usb_keyboard_leds());

	return 0;
}
