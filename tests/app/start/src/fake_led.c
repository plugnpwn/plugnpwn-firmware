/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/status_led.h>

#include "fake_led.h"

/* Enough for the longest case: a change every 100 ms for 40 seconds. */
#define EVENT_MAX 400U

/*
 * A change as the record keeps it: the uptime in 32 bits, which no case
 * outlasts, and the colour and the state in a byte each. The image of a case
 * fills nearly all the RAM of the test's target.
 */
struct record {
	uint32_t ms;
	uint8_t colour;
	bool on;
};

static struct k_spinlock lock;
static struct record events[EVENT_MAX];
static size_t event_count;
static uint32_t overflows;
static uint32_t violations;
static bool red_on;
static bool green_on;

static void fake_set(void *ctx, enum pnp_status_led_colour colour, bool on)
{
	const int64_t now = k_uptime_get();
	k_spinlock_key_t key;

	ARG_UNUSED(ctx);

	key = k_spin_lock(&lock);
	if (colour == PNP_STATUS_LED_RED) {
		red_on = on;
	} else {
		green_on = on;
	}

	if (red_on && green_on) {
		violations++;
	}

	if (event_count < EVENT_MAX) {
		events[event_count].ms = (uint32_t)now;
		events[event_count].colour = (uint8_t)colour;
		events[event_count].on = on;
		event_count++;
	} else {
		overflows++;
	}

	k_spin_unlock(&lock, key);
}

int fake_led_output(struct pnp_status_led_output *output)
{
	output->set = fake_set;
	output->ctx = NULL;

	return 0;
}

uint32_t fake_led_violations(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint32_t n = violations;

	k_spin_unlock(&lock, key);

	return n;
}

uint32_t fake_led_overflows(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint32_t n = overflows;

	k_spin_unlock(&lock, key);

	return n;
}

size_t fake_led_events(int64_t from_ms, struct fake_led_event *out, size_t max)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	size_t n = 0U;

	for (size_t i = 0U; (i < event_count) && (n < max); i++) {
		if (events[i].ms >= from_ms) {
			out[n] = (struct fake_led_event){
				.ms = events[i].ms,
				.colour = (enum pnp_status_led_colour)events[i].colour,
				.on = events[i].on,
			};
			n++;
		}
	}

	k_spin_unlock(&lock, key);

	return n;
}

void fake_led_state(bool *red, bool *green)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	*red = red_on;
	*green = green_on;
	k_spin_unlock(&lock, key);
}

void fake_led_state_at(int64_t ms, bool *red, bool *green)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	/* Both halves are dark until the renderer's first change. */
	*red = false;
	*green = false;
	for (size_t i = 0U; (i < event_count) && (events[i].ms <= ms); i++) {
		if (events[i].colour == (uint8_t)PNP_STATUS_LED_RED) {
			*red = events[i].on;
		} else {
			*green = events[i].on;
		}
	}

	k_spin_unlock(&lock, key);
}

int64_t fake_led_first_on(enum pnp_status_led_colour colour, int64_t from_ms)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	int64_t ms = -1;

	for (size_t i = 0U; i < event_count; i++) {
		if ((events[i].ms >= from_ms) && (events[i].colour == (uint8_t)colour) &&
		    events[i].on) {
			ms = events[i].ms;
			break;
		}
	}

	k_spin_unlock(&lock, key);

	return ms;
}
