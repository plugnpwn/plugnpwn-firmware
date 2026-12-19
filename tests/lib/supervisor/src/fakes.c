/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's stand-ins: a watchdog and a button of its own, and the library's two SoC steps, the
 * capture of the reset records and the restart. Each records what reached it.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/supervisor.h>

#include "fakes.h"
#include "supervisor_arch.h"

struct fake_wdt fake_wdt;
struct fake_reboot fake_reboot;
struct fake_capture fake_capture;
struct fake_button_pm fake_button_pm;

#define DT_DRV_COMPAT vnd_test_watchdog

/*
 * A watchdog's registers hold some of the records, so its driver could touch them. This one
 * starts as early as a device can and notes whether the capture ran before it.
 */
static int fake_wdt_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	fake_capture.calls_at_device_init = fake_capture.calls;

	return 0;
}

static int fake_wdt_setup(const struct device *dev, uint8_t options)
{
	ARG_UNUSED(dev);

	fake_wdt.setups++;
	fake_wdt.options = options;
	fake_wdt.setup_ms = k_uptime_get();

	/* Started either way: a driver may start the watchdog before a later step fails. */
	return IS_ENABLED(CONFIG_TEST_SUPERVISOR_SETUP_FAILS) ? -EIO : 0;
}

static int fake_wdt_disable(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Like most watchdogs, once started it cannot be stopped. */
	return -EPERM;
}

static int fake_wdt_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	ARG_UNUSED(dev);

	fake_wdt.installs++;
	fake_wdt.cfg = *cfg;

	return FAKE_WDT_CHANNEL;
}

static int fake_wdt_feed(const struct device *dev, int channel_id)
{
	ARG_UNUSED(dev);

	if (fake_wdt.setups == 0U) {
		fake_wdt.feeds_unarmed++;
		return -EINVAL;
	}

	if (fake_wdt.feed_error != 0) {
		fake_wdt.failed_feeds++;
		return fake_wdt.feed_error;
	}

	if (fake_wdt.feeds == 0U) {
		fake_wdt.first_feed_ms = k_uptime_get();
	}
	fake_wdt.feeds++;
	fake_wdt.feed_channel = channel_id;

	return 0;
}

static DEVICE_API(wdt, fake_wdt_api) = {
	.setup = fake_wdt_setup,
	.disable = fake_wdt_disable,
	.install_timeout = fake_wdt_install_timeout,
	.feed = fake_wdt_feed,
};

/* The first level and priority of the devices; its ordinal puts it before a system init there. */
DEVICE_DT_INST_DEFINE(0, fake_wdt_init, NULL, NULL, NULL, PRE_KERNEL_1, 0, &fake_wdt_api);

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT vnd_test_button

static int fake_button_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return IS_ENABLED(CONFIG_TEST_SUPERVISOR_BUTTON_FAILS) ? -EIO : 0;
}

#if defined(CONFIG_PM_DEVICE)
static int fake_button_pm_action(const struct device *dev, enum pm_device_action action)
{
	ARG_UNUSED(dev);

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		fake_button_pm.suspends++;
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		fake_button_pm.resumes++;
		return 0;
	default:
		return -ENOTSUP;
	}
}
#endif

PM_DEVICE_DT_INST_DEFINE(0, fake_button_pm_action);

DEVICE_DT_INST_DEFINE(0, fake_button_init, PM_DEVICE_DT_INST_GET(0), NULL, NULL, POST_KERNEL,
		      CONFIG_INPUT_INIT_PRIORITY, NULL);

const struct device *fake_button(void)
{
	return DEVICE_DT_INST_GET(0);
}

void fake_button_report(bool pressed)
{
	(void)input_report_key(DEVICE_DT_INST_GET(0), INPUT_KEY_0, pressed ? 1 : 0, true,
			       K_FOREVER);
}

int pnp_supervisor_arch_reboot(uint32_t marker)
{
	fake_reboot.calls++;
	fake_reboot.at_ms = k_uptime_get();
	fake_reboot.marker = marker;

	return FAKE_REBOOT_RESULT;
}

#if defined(CONFIG_TEST_SUPERVISOR_CAPTURE)
/* A watchdog timeout after the firmware ran: a power-on bit beside REASON does not count. */
const struct pnp_start_records fake_records = {
	.chip_reset = PNP_START_CHIP_RESET_POR,
	.watchdog_reason = 1U,
	.boot_type = 0,
	.scratch0 = 0U,
	.scratch1 = PNP_START_RAN_MARKER,
};

int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	fake_capture.calls++;
	fake_capture.pre_kernel = k_is_pre_kernel();
	*records = fake_records;

	return 0;
}
#endif
