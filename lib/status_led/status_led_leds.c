/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#include <zephyr/drivers/led.h>
#include <zephyr/sys/check.h>

#include <plugnpwn/status_led.h>

static void status_led_leds_set(void *ctx, enum pnp_status_led_colour colour, bool on)
{
	struct pnp_status_led_leds *leds = ctx;
	const struct led_dt_spec *spec;

	/* The renderer names only the two halves. */
	if (colour != PNP_STATUS_LED_RED && colour != PNP_STATUS_LED_GREEN) {
		return;
	}

	spec = (colour == PNP_STATUS_LED_RED) ? &leds->red : &leds->green;

	/*
	 * The output has no way to report a failure. Before it lights a half,
	 * it darkens the other one, and it does not light the new half when
	 * that fails: a failed call can show the wrong colour until a later
	 * call changes it, but never both halves.
	 */
	if (on) {
		const struct led_dt_spec *other = (spec == &leds->red) ? &leds->green : &leds->red;

		if (led_off_dt(other) != 0) {
			return;
		}
		(void)led_on_dt(spec);
	} else {
		(void)led_off_dt(spec);
	}
}

int pnp_status_led_leds_output(struct pnp_status_led_leds *leds,
			       struct pnp_status_led_output *output)
{
	CHECKIF(leds == NULL || output == NULL) {
		return -EINVAL;
	}

	if (!led_is_ready_dt(&leds->red) || !led_is_ready_dt(&leds->green)) {
		return -ENODEV;
	}

	output->set = status_led_leds_set;
	output->ctx = leds;

	return 0;
}
