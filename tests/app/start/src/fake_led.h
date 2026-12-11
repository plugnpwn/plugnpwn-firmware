/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The status LED of the test: an output that records each change of a half
 * with its time, and counts the changes that left both halves lit.
 */

#ifndef TEST_APP_START_FAKE_LED_H_
#define TEST_APP_START_FAKE_LED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plugnpwn/status_led.h>

/* One change of a half. */
struct fake_led_event {
	int64_t ms;
	enum pnp_status_led_colour colour;
	bool on;
};

/* The flow's LED output: it drives the fake. */
int fake_led_output(struct pnp_status_led_output *output);

/* Changes that left both halves lit. */
uint32_t fake_led_violations(void);

/* Changes lost because the record was full. */
uint32_t fake_led_overflows(void);

/* Copies up to @p max changes made at or after @p from_ms; returns their number. */
size_t fake_led_events(int64_t from_ms, struct fake_led_event *out, size_t max);

/* The halves that are lit now. */
void fake_led_state(bool *red, bool *green);

/* The halves that were lit once every change made up to @p ms had been made. */
void fake_led_state_at(int64_t ms, bool *red, bool *green);

/* The time of the first change at or after @p from_ms that lit @p colour, or -1. */
int64_t fake_led_first_on(enum pnp_status_led_colour colour, int64_t from_ms);

#endif /* TEST_APP_START_FAKE_LED_H_ */
