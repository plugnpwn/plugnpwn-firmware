/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_SUPERVISOR_FAKES_H_
#define TEST_SUPERVISOR_FAKES_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plugnpwn/supervisor.h>

#include "devices.h"

/* What the test's restart step returns where the SoC would reset. */
#define FAKE_REBOOT_RESULT (-ECANCELED)

/* The first calls of the test's sample step, whose times are kept. */
#define FAKE_SAMPLE_TIMES 8

/* What reached the test's restart step. */
struct fake_reboot {
	uint32_t calls;
	int64_t at_ms;
	/* The marker of the latest call. */
	uint32_t marker;
	/* At the latest call: whether interrupts were locked, and the test interrupt's runs. */
	bool locked;
	uint32_t irq_runs;
};

/* What reached the test's capture of the records. */
struct fake_capture {
	uint32_t calls;
	bool pre_kernel;
	/* The starts of the test's watchdog, a device of the first priority, before the call. */
	uint32_t wdt_inits;
};

/*
 * The test's sample step: the results that it gives, in order, then the one that it gives once
 * they have run out, and what reached it. At every call it also makes the test's interrupt
 * pending, which runs only once the caller unlocks interrupts.
 */
struct fake_sample {
	const int *script;
	size_t count;
	int after;
	uint32_t calls;
	int64_t at_ms[FAKE_SAMPLE_TIMES];
	/* At the latest call: whether interrupts were locked, and the test interrupt's runs. */
	bool locked;
	uint32_t irq_runs;
};

/* The calls of the test's delay and of its step that takes the device off the bus. */
struct fake_port {
	uint32_t delays;
	uint32_t bus_leaves;
};

extern struct fake_reboot fake_reboot;
extern struct fake_capture fake_capture;
extern struct fake_sample fake_sample;
extern struct fake_port fake_port;

/* The runs of the test's interrupt. */
extern volatile uint32_t fake_irq_runs;

/* The records that the test's capture gives. */
extern const struct pnp_start_records fake_records;

/*
 * Give @p count results of @p script at the next calls of the sample step, then @p after. With
 * no script the step answers -ENOTSUP, as on a SoC without a direct sample.
 */
void fake_sample_play(const int *script, size_t count, int after);

#endif /* TEST_SUPERVISOR_FAKES_H_ */
