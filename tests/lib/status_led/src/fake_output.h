/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * An output for the status LED that records its calls and checks every one:
 * a colour other than red or green, or both halves lit, is a violation.
 */

#ifndef PLUGNPWN_TESTS_LIB_STATUS_LED_FAKE_OUTPUT_H_
#define PLUGNPWN_TESTS_LIB_STATUS_LED_FAKE_OUTPUT_H_

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <plugnpwn/status_led.h>

/* Number of calls that the record keeps. */
#define FAKE_OUTPUT_CALLS 8

/* One call of the output. */
struct fake_call {
	enum pnp_status_led_colour colour;
	bool on;
};

struct fake_output {
	/*
	 * Fail the running test at the first violation. Only for an output
	 * that the test thread calls: a failure that ztest sees in another
	 * thread ends that thread.
	 */
	bool strict;
	/* The halves that are lit. */
	bool red;
	bool green;
	/* The first FAKE_OUTPUT_CALLS calls since the last clear. */
	struct fake_call calls[FAKE_OUTPUT_CALLS];
	/* Number of calls since the last clear. */
	size_t count;
	/* Number of violations since the initialisation. */
	atomic_t violations;
	/* The thread of the last call. */
	k_tid_t thread;
	/* Given at every call. */
	struct k_sem called;
};

/* Start with both halves dark and nothing recorded. */
void fake_output_init(struct fake_output *fake, bool strict);

/* The output to give to pnp_status_led_init(). */
struct pnp_status_led_output fake_output_get(struct fake_output *fake);

/* The set function of the output; ctx is the fake. */
void fake_output_set(void *ctx, enum pnp_status_led_colour colour, bool on);

/* Forget the calls recorded so far; the halves keep their state. */
void fake_output_clear(struct fake_output *fake);

/* The colour that the halves show. */
enum pnp_status_led_colour fake_output_colour(const struct fake_output *fake);

#endif /* PLUGNPWN_TESTS_LIB_STATUS_LED_FAKE_OUTPUT_H_ */
