/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's watchdog and button, which the library's suites share. Each records what reached
 * it.
 */

#ifndef TEST_SUPERVISOR_DEVICES_H_
#define TEST_SUPERVISOR_DEVICES_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>

/* The channel that the test's watchdog gives for the timeout: not the usual 0. */
#define FAKE_WDT_CHANNEL 3

/* What reached the test's watchdog. */
struct fake_wdt {
	/* The initialisations of its device. */
	uint32_t inits;
	uint32_t installs;
	struct wdt_timeout_cfg cfg;
	uint32_t setups;
	uint8_t options;
	int64_t setup_ms;
	uint32_t feeds;
	uint32_t feeds_unarmed;
	int feed_channel;
	int64_t first_feed_ms;
	/* What a feed after the set-up returns when not 0, and the feeds that returned it. */
	int feed_error;
	uint32_t failed_feeds;
};

/* The power management actions that reached the test's button. */
struct fake_button_pm {
	uint32_t suspends;
	uint32_t resumes;
};

extern struct fake_wdt fake_wdt;
extern struct fake_button_pm fake_button_pm;

/* The test's button. */
const struct device *fake_button(void);

/* Report the test's button pressed or released, as a button's driver does. */
void fake_button_report(bool pressed);

#endif /* TEST_SUPERVISOR_DEVICES_H_ */
