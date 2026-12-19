/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_SUPERVISOR_FAKES_H_
#define TEST_SUPERVISOR_FAKES_H_

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>

#include <plugnpwn/supervisor.h>

/* The channel that the test's watchdog gives for the timeout: not the usual 0. */
#define FAKE_WDT_CHANNEL 3

/* What the test's restart step returns where the SoC would reset. */
#define FAKE_REBOOT_RESULT (-ECANCELED)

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
	/* What a feed after the set-up returns when not 0, and the feeds that returned it. */
	int feed_error;
	uint32_t failed_feeds;
};

/* What reached the test's restart step. */
struct fake_reboot {
	uint32_t calls;
	int64_t at_ms;
	/* The marker of the latest call. */
	uint32_t marker;
};

/* What reached the test's capture of the records. */
struct fake_capture {
	uint32_t calls;
	bool pre_kernel;
	/* The calls made when the test's watchdog, a device of the first priority, started. */
	uint32_t calls_at_device_init;
};

/* The power management actions that reached the test's button. */
struct fake_button_pm {
	uint32_t suspends;
	uint32_t resumes;
};

extern struct fake_wdt fake_wdt;
extern struct fake_reboot fake_reboot;
extern struct fake_capture fake_capture;
extern struct fake_button_pm fake_button_pm;

/* The records that the test's capture gives. */
extern const struct pnp_start_records fake_records;

/* The test's button. */
const struct device *fake_button(void);

/* Report the test's button pressed or released, as a button's driver does. */
void fake_button_report(bool pressed);

#endif /* TEST_SUPERVISOR_FAKES_H_ */
