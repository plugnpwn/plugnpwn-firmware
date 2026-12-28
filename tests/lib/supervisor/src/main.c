/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The supervisor library against the test's stand-ins: the start cause's table row by row and in
 * every order of precedence, the watchdog that the library arms and feeds, and the restart's wait
 * for the button, also while a thread holds the processor, with the raw sample of the line that
 * comes before the reboot. Scripted key events come from the system work queue, as a button's
 * driver sends them, and scripted raw samples from the test's sample step. The RP2350 port's
 * reading of the BOOTSEL button's samples is checked on its own. The scenarios choose the
 * capture, the button, its readiness and its power management.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
/* The analyzer's header needs the kernel's first. */
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/supervisor.h>

#include "fakes.h"
#include "supervisor_bootsel.h"

#define SETTLE_MS CONFIG_PNP_SUPERVISOR_SETTLE_MS

/* The latest that a wake-up may come after its time in the emulator. */
#define LATE_MS 20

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
	{"update over the fault marker",
	 {0U, 0U, PNP_START_BOOT_TYPE_FLASH_UPDATE, PNP_START_FAULT_MARKER, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_UPDATE},
	/* Row 2: the fault marker, over REASON, a debugger's reset and power. */
	{"fault, rows 4 to 6 set",
	 {PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_POR, 1U, 0,
	  PNP_START_FAULT_MARKER, 0U},
	 PNP_START_CAUSE_FAULT},
	{"fault through the watchdog",
	 {CHIP_RESET_UNREAD, 2U, 0, PNP_START_FAULT_MARKER, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_FAULT},
	{"fault, power-on kept across a soft reset",
	 {PNP_START_CHIP_RESET_POR, 0U, 0, PNP_START_FAULT_MARKER, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_FAULT},
	/* Row 3: the restart marker, over REASON, a debugger's reset and power. */
	{"restart, rows 4 to 6 set",
	 {PNP_START_CHIP_RESET_RESCUE | PNP_START_CHIP_RESET_BOR, 2U, 0, PNP_START_RESTART_MARKER,
	  0U},
	 PNP_START_CAUSE_RESTART},
	{"restart through the watchdog",
	 {CHIP_RESET_UNREAD, 2U, 0, PNP_START_RESTART_MARKER, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_RESTART},
	/* Row 4: REASON, over a debugger's reset and power. */
	{"watchdog, power-on set",
	 {PNP_START_CHIP_RESET_POR, 1U, 0, 0U, 0U},
	 PNP_START_CAUSE_WATCHDOG},
	{"watchdog after a run",
	 {CHIP_RESET_UNREAD, 1U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_WATCHDOG},
	/* A timeout after a debugger's reset, whose record the power manager keeps. */
	{"watchdog after a debugger's reset",
	 {PNP_START_CHIP_RESET_DP_RESET_REQ, 1U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_WATCHDOG},
	/* REASON with only its bit of a forced reset. */
	{"watchdog forced", {0U, 2U, 0, 0U, PNP_START_RAN_MARKER}, PNP_START_CAUSE_WATCHDOG},
	/* Row 5: each debugger's reset, over power. */
	{"Arm debugger",
	 {PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_POR, 0U, 0, 0U, 0U},
	 PNP_START_CAUSE_DEBUG},
	{"rescue",
	 {PNP_START_CHIP_RESET_RESCUE, 0U, 0, 0U, PNP_START_RAN_MARKER},
	 PNP_START_CAUSE_DEBUG},
	{"RISC-V debugger",
	 {PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ | PNP_START_CHIP_RESET_RUN_LOW, 0U, 0, 0U, 0U},
	 PNP_START_CAUSE_DEBUG},
	/* Row 6: each reset that comes with power, without the run marker. */
	{"power-on", {PNP_START_CHIP_RESET_POR, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"brown-out", {PNP_START_CHIP_RESET_BOR, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"RUN pin", {PNP_START_CHIP_RESET_RUN_LOW, 0U, 0, 0U, 0U}, PNP_START_CAUSE_POWER},
	{"power-on, other SCRATCH1",
	 {PNP_START_CHIP_RESET_POR, 0U, 0, 0U, PNP_START_RAN_MARKER ^ 1U},
	 PNP_START_CAUSE_POWER},
	/* Row 7: the rest. */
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
	{"SCRATCH0 next to the fault marker",
	 {0U, 0U, 0, PNP_START_FAULT_MARKER ^ 1U, PNP_START_RAN_MARKER},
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
	} else if ((set & SET_REASON) != 0U) {
		expected = PNP_START_CAUSE_WATCHDOG;
	} else if ((set & SET_DEBUG) != 0U) {
		expected = PNP_START_CAUSE_DEBUG;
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

/*
 * The fault marker against one combination of the other conditions, with REASON at @p reason.
 * SCRATCH0 holds one marker, so the restart marker is not among them.
 */
static void check_fault_combination(uint32_t set, uint32_t reason)
{
	struct pnp_start_records records = {
		.boot_type = ((set & SET_UPDATE) != 0U) ? PNP_START_BOOT_TYPE_FLASH_UPDATE : 0,
		.scratch0 = PNP_START_FAULT_MARKER,
		.watchdog_reason = ((set & SET_REASON) != 0U) ? reason : 0U,
		.scratch1 = ((set & SET_RAN) != 0U) ? PNP_START_RAN_MARKER : 0U,
	};
	/* Only the update's row comes before the fault's. */
	enum pnp_start_cause expected =
		((set & SET_UPDATE) != 0U) ? PNP_START_CAUSE_UPDATE : PNP_START_CAUSE_FAULT;

	if ((set & SET_DEBUG) != 0U) {
		records.chip_reset |= PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ;
	}
	if ((set & SET_POWER) != 0U) {
		records.chip_reset |= PNP_START_CHIP_RESET_POR;
	}

	zassert_equal(pnp_supervisor_classify(&records), expected,
		      "conditions 0x%02x, REASON %u: cause %d, expected %d", set, reason,
		      pnp_supervisor_classify(&records), expected);
}

ZTEST(supervisor_cause, test_fault_precedence)
{
	/* REASON's two bits, each alone, then both. */
	static const uint32_t reasons[] = {1U, 2U, 3U};

	ARRAY_FOR_EACH_PTR(reasons, reason) {
		for (uint32_t set = 0U; set <= SET_ALL; set++) {
			if ((set & SET_RESTART) == 0U) {
				check_fault_combination(set, *reason);
			}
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
	zassert_equal(fake_capture.wdt_inits, 0U, "a device started before the capture");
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

static K_THREAD_STACK_DEFINE(spin_stack, 512);
static struct k_thread spin_thread;

/* How long the spin lasts, and the feeds counted at its start and at its end. */
static struct {
	int32_t length_ms;
	uint32_t feeds_before;
	uint32_t feeds_after;
} spin;

static void spin_processor(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	spin.feeds_before = fake_wdt.feeds;
	k_busy_wait(spin.length_ms * USEC_PER_MSEC);
	spin.feeds_after = fake_wdt.feeds;
}

/* A thread at @p priority spins for @p length_ms without a pause; returns the feeds meanwhile. */
static uint32_t spin_feeds(int priority, int32_t length_ms)
{
	spin.length_ms = length_ms;

	(void)k_thread_create(&spin_thread, spin_stack, K_THREAD_STACK_SIZEOF(spin_stack),
			      spin_processor, NULL, NULL, NULL, priority, 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&spin_thread, K_SECONDS(2)));

	return spin.feeds_after - spin.feeds_before;
}

ZTEST(supervisor_watchdog, test_preemptible_spin_fed)
{
	/* The cooperative feeder preempts a preemptible thread that never blocks. */
	uint32_t fed = spin_feeds(K_PRIO_PREEMPT(0), (5 * FEED_PERIOD_MS) / 2);

	TC_PRINT("%u feeds in a preemptible spin of %d ms\n", fed, (5 * FEED_PERIOD_MS) / 2);
	zassert_true(fed >= 2U, "%u feeds in the spin", fed);
}

ZTEST(supervisor_watchdog, test_cooperative_spin_not_fed)
{
	/* No thread preempts a cooperative one, not even the feeder at the same priority. */
	uint32_t fed = spin_feeds(CONFIG_PNP_SUPERVISOR_PRIORITY, (3 * FEED_PERIOD_MS) / 2);

	TC_PRINT("%u feeds in a cooperative spin of %d ms\n", fed, (3 * FEED_PERIOD_MS) / 2);
	zassert_equal(fed, 0U, "%u feeds in the spin", fed);

	/* The feeds come again once the spin has ended. */
	k_msleep(FEED_PERIOD_MS);
	zassert_true(fake_wdt.feeds > spin.feeds_after, "no feed after the spin");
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

#if defined(CONFIG_TEST_SUPERVISOR_SETUP_FAILS)

/* The library's log source, and the errors from it that the test's log backend has seen. */
static int supervisor_source;
static atomic_t supervisor_errors;

static void count_errors(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);

	if ((log_msg_get_source_id(&msg->log) == supervisor_source) &&
	    (log_msg_get_level(&msg->log) == LOG_LEVEL_ERR)) {
		(void)atomic_inc(&supervisor_errors);
	}
}

static void count_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api count_api = {
	.process = count_errors,
	.panic = count_panic,
};

/* Enabled by the case, so that it sees only the messages that the case causes. */
LOG_BACKEND_DEFINE(count_backend, count_api, false);

ZTEST(supervisor_watchdog, test_fed_after_failed_setup)
{
	uint32_t before;

	/* The set-up failed after the test's watchdog had started: the feeds go on. */
	zassert_equal(fake_wdt.setups, 1U);
	before = fake_wdt.feeds;
	k_msleep(2 * FEED_PERIOD_MS);
	zassert_within(fake_wdt.feeds - before, 2, 1);
	zassert_equal(fake_wdt.feed_channel, FAKE_WDT_CHANNEL);

	/* What was logged so far, the failed set-up included, is processed before counting. */
	supervisor_source = log_source_id_get("pnp_supervisor");
	zassert_true(supervisor_source >= 0, "no log source of the library");
	log_flush();
	log_backend_enable(&count_backend, NULL, LOG_LEVEL_ERR);

	/* Feeds that fail do not stop the feeder, which logs only the first of them. */
	before = fake_wdt.failed_feeds;
	fake_wdt.feed_error = -EIO;
	k_msleep(3 * FEED_PERIOD_MS);
	fake_wdt.feed_error = 0;
	zassert_within(fake_wdt.failed_feeds - before, 3, 1);
	log_flush();
	zassert_equal(atomic_get(&supervisor_errors), 1, "%ld errors logged",
		      atomic_get(&supervisor_errors));

	before = fake_wdt.feeds;
	k_msleep(2 * FEED_PERIOD_MS);
	zassert_within(fake_wdt.feeds - before, 2, 1);
}
#endif

ZTEST_SUITE(supervisor_watchdog, NULL, NULL, NULL, NULL, NULL);

#endif /* CONFIG_PNP_SUPERVISOR_WATCHDOG */

static K_SEM_DEFINE(refused, 0, 1);
static int refused_ret;

static void restart_from_work(struct k_work *work)
{
	ARG_UNUSED(work);

	refused_ret = pnp_supervisor_restart(K_MSEC(100));
	k_sem_give(&refused);
}

static void restart_from_isr(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	refused_ret = pnp_supervisor_restart(K_NO_WAIT);
	k_sem_give(&refused);
}

static K_WORK_DEFINE(restart_work, restart_from_work);
static K_TIMER_DEFINE(restart_timer, restart_from_isr, NULL);

static void reset_reboot(void *fixture)
{
	ARG_UNUSED(fixture);

	fake_reboot.calls = 0U;
	fake_reboot.at_ms = 0;
	fake_reboot.marker = 0U;
	fake_reboot.locked = false;
	fake_reboot.irq_runs = 0U;
	refused_ret = 0;
}

ZTEST(supervisor_refusals, test_system_work_queue)
{
	refused_ret = 0;
	zassert_true(k_work_submit(&restart_work) >= 0);
	zassert_ok(k_sem_take(&refused, K_SECONDS(1)));

	zassert_equal(refused_ret, -EPERM);
	zassert_equal(fake_reboot.calls, 0U);
}

ZTEST(supervisor_refusals, test_interrupt)
{
	refused_ret = 0;
	k_timer_start(&restart_timer, K_MSEC(1), K_NO_WAIT);
	zassert_ok(k_sem_take(&refused, K_SECONDS(1)));

	zassert_equal(refused_ret, -EPERM);
	zassert_equal(fake_reboot.calls, 0U);
}

ZTEST_SUITE(supervisor_refusals, NULL, NULL, reset_reboot, NULL, NULL);

#if DT_HAS_CHOSEN(plugnpwn_button) && !defined(CONFIG_TEST_SUPERVISOR_BUTTON_FAILS)

/* One scripted key event: the time from the previous one, and the level. */
struct step {
	int32_t after_ms;
	bool pressed;
};

static struct {
	struct k_work_delayable work;
	const struct step *steps;
	size_t count;
	size_t next;
	int64_t last_ms;
} script;

static void script_step(struct k_work *work)
{
	ARG_UNUSED(work);

	fake_button_report(script.steps[script.next].pressed);
	script.last_ms = k_uptime_get();

	script.next++;
	if (script.next < script.count) {
		(void)k_work_schedule(&script.work, K_MSEC(script.steps[script.next].after_ms));
	}
}

static void script_run(const struct step *steps, size_t count)
{
	script.steps = steps;
	script.count = count;
	script.next = 0U;
	script.last_ms = 0;
	(void)k_work_schedule(&script.work, K_MSEC(steps[0].after_ms));
}

static void *restart_setup(void)
{
	k_work_init_delayable(&script.work, script_step);

	return NULL;
}

static void restart_before(void *fixture)
{
	fake_button_report(false);
	reset_reboot(fixture);
	/* No script: the raw sample answers -ENOTSUP, and the restart goes by the events alone. */
	fake_sample_play(NULL, 0U, -ENOTSUP);
	fake_port = (struct fake_port){0};
}

static void restart_after(void *fixture)
{
	struct k_work_sync sync;

	ARG_UNUSED(fixture);

	(void)k_work_cancel_delayable_sync(&script.work, &sync);
	fake_button_report(false);
}

/* The restart reached the test's step, the settle time after the last event and no later. */
static void assert_restart_after(int ret, int64_t event_ms)
{
	zassert_equal(ret, FAKE_REBOOT_RESULT, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 1U);
	zassert_true(fake_reboot.at_ms >= (event_ms + SETTLE_MS),
		     "restart %lld ms after the last event", fake_reboot.at_ms - event_ms);
	zassert_true(fake_reboot.at_ms <= (event_ms + SETTLE_MS + LATE_MS),
		     "restart %lld ms after the last event", fake_reboot.at_ms - event_ms);
}

ZTEST(supervisor_restart, test_restart_marker)
{
	int ret;

	/* Released: the restart reaches the step once settled, with the restart's own marker. */
	ret = pnp_supervisor_restart(K_SECONDS(1));

	zassert_equal(ret, FAKE_REBOOT_RESULT, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 1U);
	zassert_equal(fake_reboot.marker, PNP_START_RESTART_MARKER, "marker 0x%08x",
		      fake_reboot.marker);
}

ZTEST(supervisor_restart, test_waits_while_pressed)
{
	static const struct step steps[] = {{200, false}};
	int64_t start;
	int ret;

	fake_button_report(true);
	start = k_uptime_get();
	script_run(steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_true(script.last_ms >= (start + 200));
	assert_restart_after(ret, script.last_ms);
}

ZTEST(supervisor_restart, test_bounce_restarts_settle)
{
	static const struct step steps[] = {
		{100, false},
		{SETTLE_MS / 2, true},
		{SETTLE_MS / 2, false},
	};
	int ret;

	fake_button_report(true);
	script_run(steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_equal(script.next, ARRAY_SIZE(steps));
	assert_restart_after(ret, script.last_ms);
}

ZTEST(supervisor_restart, test_settle_from_call)
{
	int64_t start;
	int ret;

	/* Released long before the call: the settle time still counts from the call. */
	k_msleep(2 * SETTLE_MS);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_SECONDS(1));

	assert_restart_after(ret, start);
}

ZTEST(supervisor_restart, test_press_reported_in_settle)
{
	/* A press that its driver reports only after the call, inside the settle time. */
	static const struct step steps[] = {
		{SETTLE_MS / 2, true},
		{300, false},
	};
	int ret;

	script_run(steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_equal(script.next, ARRAY_SIZE(steps));
	assert_restart_after(ret, script.last_ms);
}

ZTEST(supervisor_restart, test_limit_while_pressed)
{
	int64_t start;
	int64_t took;
	int ret;

	fake_button_report(true);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_MSEC(300));
	took = k_uptime_get() - start;

	zassert_equal(ret, -EAGAIN);
	zassert_equal(fake_reboot.calls, 0U);
	zassert_true((took >= 300) && (took <= (300 + LATE_MS)), "took %lld ms", took);
}

ZTEST(supervisor_restart, test_limit_in_settle)
{
	/* Released in time, but not settled within the limit. */
	static const struct step steps[] = {{250, false}};
	int ret;

	fake_button_report(true);
	script_run(steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_MSEC(250 + (SETTLE_MS / 2)));

	zassert_equal(ret, -EAGAIN);
	zassert_equal(fake_reboot.calls, 0U);
}

ZTEST(supervisor_restart, test_limit_shorter_than_settle)
{
	int ret;

	ret = pnp_supervisor_restart(K_MSEC(SETTLE_MS / 2));

	zassert_equal(ret, -EAGAIN);
	zassert_equal(fake_reboot.calls, 0U);
}

ZTEST(supervisor_restart, test_no_wait)
{
	int64_t start = k_uptime_get();
	int ret;

	/* Released, but given no time to settle: refused at once. */
	ret = pnp_supervisor_restart(K_NO_WAIT);

	zassert_equal(ret, -EAGAIN);
	zassert_equal(fake_reboot.calls, 0U);
	zassert_true((k_uptime_get() - start) <= 1);
}

static K_THREAD_STACK_DEFINE(second_stack, 1024);
static struct k_thread second_thread;
static int second_ret;

static void second_restart(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	second_ret = pnp_supervisor_restart(K_MSEC(100));
}

ZTEST(supervisor_restart, test_one_waiter)
{
	/* Released at half the settle time, well within the second call's limit. */
	static const struct step steps[] = {{SETTLE_MS / 2, false}};
	int ret;

	fake_button_report(true);
	script_run(steps, ARRAY_SIZE(steps));

	/*
	 * The second call starts once the first one waits. Only the lock keeps it from a restart:
	 * it gets the lock at the first call's restart, too late to settle within its own 100 ms.
	 */
	second_ret = 0;
	(void)k_thread_create(&second_thread, second_stack, K_THREAD_STACK_SIZEOF(second_stack),
			      second_restart, NULL, NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY, 0,
			      K_NO_WAIT);

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_ok(k_thread_join(&second_thread, K_SECONDS(1)));
	zassert_equal(second_ret, -EAGAIN);
	assert_restart_after(ret, script.last_ms);
}

/*
 * The times from the call between which a cooperative thread holds the processor: across the
 * settle time and past a limit of twice the settle time.
 */
#define HOLD_FROM_MS  (SETTLE_MS / 2)
#define HOLD_UNTIL_MS ((2 * SETTLE_MS) + (SETTLE_MS / 2))

/* The time that a button's driver takes to report a press, as the board's button debounces it. */
#define DEBOUNCE_MS 20

static K_THREAD_STACK_DEFINE(hold_stack, 512);
static struct k_thread hold_thread;

/* How long the hold lasts, the key events that follow it, and when it ended. */
static struct {
	int32_t length_ms;
	const struct step *then;
	size_t count;
	int64_t end_ms;
} hold;

static void hold_processor(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Neither the test's thread nor the system work queue runs meanwhile. */
	k_busy_wait(hold.length_ms * USEC_PER_MSEC);
	hold.end_ms = k_uptime_get();

	/* A button pressed during the hold: its driver polls again only now. */
	if (hold.then != NULL) {
		script_run(hold.then, hold.count);
	}
}

/*
 * A thread above the test's priority holds the processor from @p from_ms to @p until_ms after
 * now, then key events follow as @p then gives them.
 */
static void hold_start(int32_t from_ms, int32_t until_ms, const struct step *then, size_t count)
{
	hold.length_ms = until_ms - from_ms;
	hold.then = then;
	hold.count = count;
	hold.end_ms = 0;

	(void)k_thread_create(&hold_thread, hold_stack, K_THREAD_STACK_SIZEOF(hold_stack),
			      hold_processor, NULL, NULL, NULL, CONFIG_ZTEST_THREAD_PRIORITY - 1, 0,
			      K_MSEC(from_ms));
}

ZTEST(supervisor_restart, test_hold_past_limit)
{
	int ret;

	/* Released before the call; the hold covers the end of the settle time and the limit. */
	hold_start(HOLD_FROM_MS, HOLD_UNTIL_MS, NULL, 0U);

	ret = pnp_supervisor_restart(K_MSEC(2 * SETTLE_MS));

	zassert_ok(k_thread_join(&hold_thread, K_SECONDS(1)));
	zassert_equal(ret, -EAGAIN, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 0U);
}

ZTEST(supervisor_restart, test_hold_restarts_settle)
{
	int ret;

	/* The same hold under a long limit: the settle time counts again from its end. */
	hold_start(HOLD_FROM_MS, HOLD_UNTIL_MS, NULL, 0U);

	ret = pnp_supervisor_restart(K_SECONDS(1));

	zassert_ok(k_thread_join(&hold_thread, K_SECONDS(1)));
	assert_restart_after(ret, hold.end_ms);
}

ZTEST(supervisor_restart, test_press_during_hold)
{
	/* Pressed during the hold, reported once its driver has polled and debounced after it. */
	static const struct step steps[] = {
		{DEBOUNCE_MS, true},
		{100, false},
	};
	int ret;

	hold_start(HOLD_FROM_MS, HOLD_UNTIL_MS, steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_ok(k_thread_join(&hold_thread, K_SECONDS(1)));
	zassert_equal(script.next, ARRAY_SIZE(steps), "%zu events before the restart", script.next);
	assert_restart_after(ret, script.last_ms);
}

ZTEST(supervisor_restart, test_press_after_short_hold)
{
	/* Pressed during a hold that ends inside the settle time, reported only after it. */
	static const struct step steps[] = {
		{DEBOUNCE_MS, true},
		{100, false},
	};
	int ret;

	/* One sleep to the end of the settle time would not notice this hold. */
	hold_start(SETTLE_MS / 5, (4 * SETTLE_MS) / 5, steps, ARRAY_SIZE(steps));

	ret = pnp_supervisor_restart(K_SECONDS(2));

	zassert_ok(k_thread_join(&hold_thread, K_SECONDS(1)));
	zassert_equal(script.next, ARRAY_SIZE(steps), "%zu events before the restart", script.next);
	assert_restart_after(ret, script.last_ms);
}

ZTEST(supervisor_restart, test_limit_shorter_than_settle_held)
{
	int ret;

	/* A limit shorter than the settle time, and a hold from inside it past both. */
	hold_start(SETTLE_MS / 5, HOLD_UNTIL_MS, NULL, 0U);

	ret = pnp_supervisor_restart(K_MSEC(SETTLE_MS / 2));

	zassert_ok(k_thread_join(&hold_thread, K_SECONDS(1)));
	zassert_equal(ret, -EAGAIN, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 0U);
}

/*
 * The reboot came with interrupts locked and inside the lock of the latest raw sample: the test's
 * interrupt that the sample made pending ran only after the reboot step. The restart leaves the
 * bus to the device stack and waits on the kernel's time, not on the SoC's delay.
 */
static void assert_reboot_in_sample_lock(void)
{
	zassert_true(fake_sample.locked, "sampled with interrupts unlocked");
	zassert_true(fake_reboot.locked, "restarted with interrupts unlocked");
	zassert_equal(fake_reboot.irq_runs, fake_sample.irq_runs,
		      "interrupts were unlocked between the sample and the restart step");
	zassert_equal(fake_irq_runs, fake_sample.irq_runs + 1U,
		      "the interrupt of the sample did not run after the restart step");
	zassert_equal(fake_port.bus_leaves, 0U, "the restart took the device off the bus");
	zassert_equal(fake_port.delays, 0U, "the restart used the SoC's delay");
}

ZTEST(supervisor_restart, test_raw_released)
{
	static const int levels[] = {0};
	int64_t start;
	int ret;

	/* The line reads released at its one raw sample, after one settle time. */
	fake_sample_play(levels, ARRAY_SIZE(levels), -ENOTSUP);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_SECONDS(1));

	assert_restart_after(ret, start);
	zassert_equal(fake_sample.calls, 1U, "%u raw samples", fake_sample.calls);
	zassert_equal(fake_reboot.marker, PNP_START_RESTART_MARKER);
	assert_reboot_in_sample_lock();
}

/* A raw sample of @p level, then a released one: the settle time starts again after the first. */
static void check_raw_then_released(int level)
{
	const int levels[] = {level, 0};
	int64_t start;
	int ret;

	fake_sample_play(levels, ARRAY_SIZE(levels), -ENOTSUP);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_SECONDS(1));

	zassert_equal(fake_sample.calls, 2U, "%u raw samples", fake_sample.calls);
	zassert_true(fake_sample.at_ms[0] >= (start + SETTLE_MS),
		     "first sample %lld ms after the call", fake_sample.at_ms[0] - start);
	assert_restart_after(ret, fake_sample.at_ms[0]);
	assert_reboot_in_sample_lock();
}

ZTEST(supervisor_restart, test_raw_pressed_then_released)
{
	/* A press that its driver had not reported yet. */
	check_raw_then_released(1);
}

ZTEST(supervisor_restart, test_raw_busy_then_released)
{
	/* A sample that could not be taken does not count as released. */
	check_raw_then_released(-EBUSY);
}

ZTEST(supervisor_restart, test_raw_pressed_limit)
{
	int64_t start;
	int64_t took;
	int ret;

	/*
	 * The events say released, but every raw sample reads pressed. The window is in the
	 * emulation's own time, which CONFIG_QEMU_ICOUNT drives, and not in the host's.
	 */
	fake_sample_play(NULL, 0U, 1);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_MSEC(300));
	took = k_uptime_get() - start;

	zassert_equal(ret, -EAGAIN, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 0U);
	zassert_true(fake_sample.calls >= 2U, "%u raw samples", fake_sample.calls);
	zassert_true((took >= 300) && (took <= (300 + LATE_MS)), "took %lld ms", took);
	zassert_equal(fake_port.bus_leaves, 0U, "the restart took the device off the bus");
}

#if defined(CONFIG_PM_DEVICE_RUNTIME)
ZTEST(supervisor_restart, test_button_held_resumed)
{
	enum pm_device_state state;

	/* Suspended once its run-time power management started, resumed by the library for good. */
	zassert_true(pm_device_runtime_is_enabled(fake_button()));
	zassert_equal(pm_device_runtime_usage(fake_button()), 1);
	zassert_ok(pm_device_state_get(fake_button(), &state));
	zassert_equal(state, PM_DEVICE_STATE_ACTIVE);
	zassert_equal(fake_button_pm.suspends, 1U);
	zassert_equal(fake_button_pm.resumes, 1U);
}
#endif

ZTEST_SUITE(supervisor_restart, NULL, restart_setup, restart_before, restart_after, NULL);

#endif /* DT_HAS_CHOSEN(plugnpwn_button) && !CONFIG_TEST_SUPERVISOR_BUTTON_FAILS */

#if defined(CONFIG_TEST_SUPERVISOR_BUTTON_FAILS)
ZTEST(supervisor_not_ready, test_refused)
{
	int64_t start = k_uptime_get();
	int ret;

	ret = pnp_supervisor_restart(K_SECONDS(1));

	zassert_equal(ret, -ENODEV);
	zassert_equal(fake_reboot.calls, 0U);
	zassert_true((k_uptime_get() - start) <= 1);
}

ZTEST_SUITE(supervisor_not_ready, NULL, NULL, reset_reboot, NULL, NULL);
#endif

#if !DT_HAS_CHOSEN(plugnpwn_button)
ZTEST(supervisor_no_button, test_no_wait)
{
	int64_t start;
	int ret;

	/* The button is down, but the library was given none. */
	fake_button_report(true);
	start = k_uptime_get();

	ret = pnp_supervisor_restart(K_SECONDS(1));

	zassert_equal(ret, FAKE_REBOOT_RESULT);
	zassert_equal(fake_reboot.calls, 1U);
	zassert_true((fake_reboot.at_ms - start) <= 1);
	fake_button_report(false);
}

ZTEST(supervisor_no_button, test_restart_marker)
{
	int ret;

	ret = pnp_supervisor_restart(K_NO_WAIT);

	zassert_equal(ret, FAKE_REBOOT_RESULT, "restart returned %d", ret);
	zassert_equal(fake_reboot.calls, 1U);
	zassert_equal(fake_reboot.marker, PNP_START_RESTART_MARKER, "marker 0x%08x",
		      fake_reboot.marker);
}

ZTEST_SUITE(supervisor_no_button, NULL, NULL, reset_reboot, NULL, NULL);
#endif

ZTEST(supervisor_bootsel, test_levels)
{
	/* The released button holds the line high, through the pad's pull-up. */
	zassert_equal(pnp_supervisor_bootsel_level(RPI_PICO_BOOTSEL_SAMPLE_HIGH), 0);
	zassert_equal(pnp_supervisor_bootsel_level(0), 1);

	/* A wait for a flash access before the sample says nothing about the line. */
	zassert_equal(pnp_supervisor_bootsel_level(RPI_PICO_BOOTSEL_SAMPLE_HIGH |
						   RPI_PICO_BOOTSEL_SAMPLE_WAITED),
		      0);
	zassert_equal(pnp_supervisor_bootsel_level(RPI_PICO_BOOTSEL_SAMPLE_WAITED), 1);

	/* Nothing was sampled, whatever the error. */
	zassert_equal(pnp_supervisor_bootsel_level(-EBUSY), -EBUSY);
	zassert_equal(pnp_supervisor_bootsel_level(-EIO), -EBUSY);
}

ZTEST_SUITE(supervisor_bootsel, NULL, NULL, NULL, NULL, NULL);
