/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The supervisor library against the test's stand-ins: the start cause's table row by row and in
 * every order of precedence, and the watchdog that the library arms and feeds. The scenarios
 * choose the capture.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
/* The analyzer's header needs the kernel's first. */
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/supervisor.h>

#include "fakes.h"

/*
 * Every bit of the reset record that no row reads: the watchdog's resets, a power-down of the
 * switched core, a supply glitch, and the flags of a double tap of RUN and of a rescue.
 */
#define CHIP_RESET_UNREAD                                                                          \
	(BIT(0) | BIT(4) | BIT(22) | BIT(23) | BIT(24) | BIT(25) | BIT(26) | BIT(28))

/* The boot ROM's type of a boot into the USB boot loader. */
#define BOOT_TYPE_BOOTSEL 2

/* The boot ROM's type of a reboot to a given PC and SP: it shares a bit with an update's type. */
#define BOOT_TYPE_PC_SP 0xd

struct table_case {
	const char *name;
	struct pnp_start_records records;
	enum pnp_start_cause cause;
};

/* Records in the order of the structure: CHIP_RESET, REASON, boot type, SCRATCH0, SCRATCH1. */
static const struct table_case table_cases[] = {
	/* Row 1: a boot after an update, whatever else the records hold. */
	{"update, all else set",
	 {PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_POR, 1U,
	  PNP_START_BOOT_TYPE_FLASH_UPDATE, PNP_START_RESTART_MARKER, 0U},
	 PNP_START_CAUSE_UPDATE},
	{"update after a run",
	 {0U, 0U, PNP_START_BOOT_TYPE_FLASH_UPDATE, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_UPDATE},
	/* Row 2: the restart marker, over a debugger's reset, REASON and power. */
	{"restart, rows 3 to 5 set",
	 {PNP_START_CHIP_RESET_RESCUE | PNP_START_CHIP_RESET_BOR, 2U, 0, PNP_START_RESTART_MARKER,
	  0U},
	 PNP_START_CAUSE_RESTART},
	{"restart through the watchdog",
	 {CHIP_RESET_UNREAD, 2U, 0, PNP_START_RESTART_MARKER, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_RESTART},
	/* Row 3: each debugger's reset, over REASON and power. */
	{"Arm debugger",
	 {PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_POR, 1U, 0, 0U, 0U},
	 PNP_START_CAUSE_DEBUG},
	{"rescue",
	 {PNP_START_CHIP_RESET_RESCUE, 0U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_DEBUG},
	{"RISC-V debugger",
	 {PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ | PNP_START_CHIP_RESET_RUN_LOW, 1U, 0, 0U, 0U},
	 PNP_START_CAUSE_DEBUG},
	/* Row 4: REASON, over power. */
	{"watchdog, power-on set",
	 {PNP_START_CHIP_RESET_POR, 1U, 0, 0U, 0U},
	 PNP_START_CAUSE_WATCHDOG},
	{"watchdog after a run",
	 {CHIP_RESET_UNREAD, 1U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_WATCHDOG},
	/* REASON with only its bit of a forced reset. */
	{"watchdog forced", {0U, 2U, 0, 0U, PNP_START_RAN_MARKER}, PNP_START_CAUSE_WATCHDOG},
	/* Row 5: each reset that comes with power, without the run marker. */
	{"power-on", {PNP_START_CHIP_RESET_POR, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"brown-out", {PNP_START_CHIP_RESET_BOR, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"RUN pin", {PNP_START_CHIP_RESET_RUN_LOW, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"power-on, other SCRATCH1",
	 {PNP_START_CHIP_RESET_POR, 0U, 0, 0U, PNP_START_RAN_MARKER ^ 1U},
	 PNP_START_CAUSE_POWER},
	/* Row 6: the rest. */
	{"power-on kept across a soft reset",
	 {PNP_START_CHIP_RESET_POR, 0U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_OTHER},
	{"nothing", {0U, 0U, 0, 0U, 0U}, PNP_START_CAUSE_OTHER},
	{"unread bits", {CHIP_RESET_UNREAD, 0U, 0, 0U, 0U}, PNP_START_CAUSE_OTHER},
	{"USB boot loader's boot",
	 {0U, 0U, BOOT_TYPE_BOOTSEL, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_OTHER},
	{"boot from a PC and SP",
	 {0U, 0U, BOOT_TYPE_PC_SP, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_OTHER},
	{"no boot type", {0U, 0U, -16, 0U, PNP_START_RAN_MARKER}, PNP_START_CAUSE_OTHER},
	{"other SCRATCH0",
	 {0U, 0U, 0, PNP_START_RESTART_MARKER ^ 1U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_OTHER},
};

ZTEST(supervisor_cause, test_rows)
{
	ARRAY_FOR_EACH_PTR(table_cases, tc) {
		zassert_equal(pnp_supervisor_classify(&tc->records), tc->cause,
			      "%s: cause %d, expected %d", tc->name,
			      pnp_supervisor_classify(&tc->records), tc->cause);
	}
}

/* Each condition of the table on its own bit of a combination. */
enum {
	SET_UPDATE = BIT(0),
	SET_RESTART = BIT(1),
	SET_DEBUG = BIT(2),
	SET_REASON = BIT(3),
	SET_POWER = BIT(4),
	SET_RAN = BIT(5),
	SET_ALL = BIT(6) - 1,
};

/* One combination of conditions against the order of the table, with REASON at @p reason. */
static void check_combination(uint32_t set, uint32_t reason)
{
	struct pnp_start_records records = {
		.boot_type = ((set & SET_UPDATE) != 0U) ? PNP_START_BOOT_TYPE_FLASH_UPDATE : 0,
		.scratch0 = ((set & SET_RESTART) != 0U) ? PNP_START_RESTART_MARKER : 0U,
		.watchdog_reason = ((set & SET_REASON) != 0U) ? reason : 0U,
		.scratch1 = ((set & SET_RAN) != 0U) ? PNP_START_RAN_MARKER : 0U,
	};
	enum pnp_start_cause expected;

	if ((set & SET_DEBUG) != 0U) {
		records.chip_reset |= PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ;
	}
	if ((set & SET_POWER) != 0U) {
		records.chip_reset |= PNP_START_CHIP_RESET_POR;
	}

	/* The order of the table, written out. */
	if ((set & SET_UPDATE) != 0U) {
		expected = PNP_START_CAUSE_UPDATE;
	} else if ((set & SET_RESTART) != 0U) {
		expected = PNP_START_CAUSE_RESTART;
	} else if ((set & SET_DEBUG) != 0U) {
		expected = PNP_START_CAUSE_DEBUG;
	} else if ((set & SET_REASON) != 0U) {
		expected = PNP_START_CAUSE_WATCHDOG;
	} else if (((set & SET_POWER) != 0U) && ((set & SET_RAN) == 0U)) {
		expected = PNP_START_CAUSE_POWER;
	} else {
		expected = PNP_START_CAUSE_OTHER;
	}

	zassert_equal(pnp_supervisor_classify(&records), expected,
		      "conditions 0x%02x, REASON %u: cause %d, expected %d", set, reason,
		      pnp_supervisor_classify(&records), expected);
}

ZTEST(supervisor_cause, test_precedence)
{
	/* REASON's two bits, the watchdog's timer and a forced reset: each alone, then both. */
	static const uint32_t reasons[] = {1U, 2U, 3U};

	ARRAY_FOR_EACH_PTR(reasons, reason) {
		for (uint32_t set = 0U; set <= SET_ALL; set++) {
			check_combination(set, *reason);
		}
	}
}

ZTEST(supervisor_cause, test_classify_null)
{
	zassert_equal(pnp_supervisor_classify(NULL), PNP_START_CAUSE_OTHER);
}

ZTEST(supervisor_cause, test_start_cause)
{
#if defined(CONFIG_TEST_SUPERVISOR_CAPTURE)
	const struct pnp_start_records *records = pnp_supervisor_start_records();

	zassert_equal(fake_capture.calls, 1U);
	zassert_true(fake_capture.pre_kernel, "the capture ran after the kernel started");
	zassert_equal(fake_capture.calls_at_device_init, 1U, "a device started before the capture");
	zassert_not_null(records);
	zassert_mem_equal(records, &fake_records, sizeof(fake_records));
	zassert_equal(pnp_supervisor_start_cause(), PNP_START_CAUSE_WATCHDOG);
#else
	/* A SoC without a port: no records, and the cause that starts nothing by itself. */
	zassert_is_null(pnp_supervisor_start_records());
	zassert_equal(pnp_supervisor_start_cause(), PNP_START_CAUSE_OTHER);
#endif
}

ZTEST_SUITE(supervisor_cause, NULL, NULL, NULL, NULL, NULL);

#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)

#define FEED_PERIOD_MS (CONFIG_PNP_SUPERVISOR_TIMEOUT_MS / 4)
#define FEED_PERIODS   10

ZTEST(supervisor_watchdog, test_armed)
{
	zassert_equal(fake_wdt.installs, 1U);
	zassert_equal(fake_wdt.cfg.window.min, 0U);
	zassert_equal(fake_wdt.cfg.window.max, CONFIG_PNP_SUPERVISOR_TIMEOUT_MS);
	zassert_is_null(fake_wdt.cfg.callback);
	zassert_equal(fake_wdt.cfg.flags, WDT_FLAG_RESET_SOC);
	zassert_equal(fake_wdt.setups, 1U);
	zassert_equal(fake_wdt.options, WDT_OPT_PAUSE_HALTED_BY_DBG);

	/*
	 * Fed on the channel that the timeout got, never before the start, at once after it: within
	 * a tick for the timer and one more for a tick boundary between the two.
	 */
	zassert_equal(fake_wdt.feeds_unarmed, 0U);
	zassert_true(fake_wdt.feeds > 0U);
	zassert_equal(fake_wdt.feed_channel, FAKE_WDT_CHANNEL);
	zassert_true((fake_wdt.first_feed_ms - fake_wdt.setup_ms) <= 2,
		     "first feed %lld ms after the start",
		     fake_wdt.first_feed_ms - fake_wdt.setup_ms);
}

ZTEST(supervisor_watchdog, test_fed_every_quarter)
{
	uint32_t before = fake_wdt.feeds;
	uint32_t fed;

	k_msleep(FEED_PERIODS * FEED_PERIOD_MS);
	fed = fake_wdt.feeds - before;

	TC_PRINT("%u feeds in %d ms\n", fed, FEED_PERIODS * FEED_PERIOD_MS);
	zassert_within(fed, FEED_PERIODS, 1);
}

static struct thread_analyzer_info feeder_info;
static bool feeder_found;

static void find_feeder(struct thread_analyzer_info *info)
{
	if (strcmp(info->name, "pnp_supervisor") == 0) {
		feeder_info = *info;
		feeder_found = true;
	}
}

ZTEST(supervisor_watchdog, test_feeder_stack)
{
	thread_analyzer_run(find_feeder, 0U);

	zassert_true(feeder_found, "no feeder thread");
	TC_PRINT("feeder stack: %zu of %zu bytes used\n", feeder_info.stack_used,
		 feeder_info.stack_size);
	zassert_true(feeder_info.stack_used < feeder_info.stack_size);
}

ZTEST_SUITE(supervisor_watchdog, NULL, NULL, NULL, NULL, NULL);

#endif /* CONFIG_PNP_SUPERVISOR_WATCHDOG */
