/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include <plugnpwn/status_led.h>

#include "fake_output.h"

void fake_output_init(struct fake_output *fake, bool strict)
{
	*fake = (struct fake_output){.strict = strict};
	zassert_ok(k_sem_init(&fake->called, 0, K_SEM_MAX_LIMIT));
}

struct pnp_status_led_output fake_output_get(struct fake_output *fake)
{
	return (struct pnp_status_led_output){.set = fake_output_set, .ctx = fake};
}

void fake_output_set(void *ctx, enum pnp_status_led_colour colour, bool on)
{
	struct fake_output *fake = ctx;
	bool valid = true;
	bool both;

	if (colour == PNP_STATUS_LED_RED) {
		fake->red = on;
	} else if (colour == PNP_STATUS_LED_GREEN) {
		fake->green = on;
	} else {
		valid = false;
	}
	both = fake->red && fake->green;

	if (fake->count < FAKE_OUTPUT_CALLS) {
		fake->calls[fake->count] = (struct fake_call){.colour = colour, .on = on};
	}
	fake->count++;
	fake->thread = k_current_get();

	if (!valid || both) {
		(void)atomic_inc(&fake->violations);
	}
	k_sem_give(&fake->called);

	if (fake->strict) {
		zassert_true(valid, "set() for colour %d", colour);
		zassert_false(both, "both halves lit by set(%d, %d)", colour, on);
	}
}

void fake_output_clear(struct fake_output *fake)
{
	fake->count = 0;
}

enum pnp_status_led_colour fake_output_colour(const struct fake_output *fake)
{
	enum pnp_status_led_colour colour;

	if (fake->red) {
		colour = PNP_STATUS_LED_RED;
	} else if (fake->green) {
		colour = PNP_STATUS_LED_GREEN;
	} else {
		colour = PNP_STATUS_LED_OFF;
	}

	return colour;
}
