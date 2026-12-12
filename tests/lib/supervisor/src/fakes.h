/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_SUPERVISOR_FAKES_H_
#define TEST_SUPERVISOR_FAKES_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/watchdog.h>

#include <plugnpwn/supervisor.h>

/* The channel that the test's watchdog gives for the timeout: not the usual 0. */
#define FAKE_WDT_CHANNEL 3

/* What reached the test's watchdog. */
struct fake_wdt {
	uint32_t installs;
	struct wdt_timeout_cfg cfg;
	uint32_t setups;
	uint8_t options;
	int64_t setup_ms;
	uint32_t feeds;
	uint32_t feeds_unarmed;
	int feed_channel;
	int64_t first_feed_ms;
};

/* What reached the test's capture of the records. */
struct fake_capture {
	uint32_t calls;
	bool pre_kernel;
	/* The calls made when the test's watchdog, a device of the first priority, started. */
	uint32_t calls_at_device_init;
};

extern struct fake_wdt fake_wdt;
extern struct fake_capture fake_capture;

/* The records that the test's capture gives. */
extern const struct pnp_start_records fake_records;

#endif /* TEST_SUPERVISOR_FAKES_H_ */
