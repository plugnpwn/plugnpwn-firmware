/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The SoC's port reads the reset records once, before any driver starts, and one ordered table
 * maps them to the cause of the start. Once every device has started, the watchdog is armed; a
 * cooperative thread feeds it from a periodic timer, so no preemptible thread can delay a feed,
 * however long it runs. The button chosen as plugnpwn,button is tracked from its key events,
 * which its driver delivers synchronously, and a restart waits until it has been released for
 * the settle time, counted only while the wait wakes on time; where the SoC's port samples the
 * line, one raw sample then confirms the release right before the reset.
 *
 * With CONFIG_PNP_SUPERVISOR_FAULT_RESTART the library's handler of fatal errors takes the device
 * off the USB bus at once, and restarts the chip with a marker of its own once the button's line
 * has read released across the settle time. It restarts at once without a chosen button, after a
 * fault before the library's start-up step, with a button that failed to start and where the port
 * gives no direct sample of the line, and without a release run after 20 samples that could not
 * be taken with no pressed sample between them. In a start that followed such a restart the
 * handler halts instead, and only the watchdog, when armed, restarts the chip. The handler's wait
 * feeds the watchdog once as it starts and then at every sample that reads pressed, and the halt
 * at every pressed sample. With interrupts locked the handler can neither sleep nor receive the
 * button's events, so it samples the line and waits through the SoC's port.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <plugnpwn/supervisor.h>

#include "supervisor_arch.h"

LOG_MODULE_REGISTER(pnp_supervisor, CONFIG_PNP_SUPERVISOR_LOG_LEVEL);

/* A debugger's resets: a reset request from the Arm debugger, a rescue reset, the RISC-V one. */
#define CHIP_RESET_DEBUG                                                                           \
	(PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_RESCUE |                         \
	 PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ)

/* The resets that come with power: power-on, brown-out and the RUN pin. */
#define CHIP_RESET_POWER                                                                           \
	(PNP_START_CHIP_RESET_POR | PNP_START_CHIP_RESET_BOR | PNP_START_CHIP_RESET_RUN_LOW)

/* One row of the table: a test of the records and the cause that it gives. */
struct start_row {
	bool (*matches)(const struct pnp_start_records *records);
	enum pnp_start_cause cause;
};

static bool after_update(const struct pnp_start_records *records)
{
	return records->boot_type == PNP_START_BOOT_TYPE_FLASH_UPDATE;
}

static bool after_fault(const struct pnp_start_records *records)
{
	return records->scratch0 == PNP_START_FAULT_MARKER;
}

static bool after_restart(const struct pnp_start_records *records)
{
	return records->scratch0 == PNP_START_RESTART_MARKER;
}

static bool after_debug_reset(const struct pnp_start_records *records)
{
	return (records->chip_reset & CHIP_RESET_DEBUG) != 0U;
}

static bool after_watchdog_reset(const struct pnp_start_records *records)
{
	return records->watchdog_reason != 0U;
}

static bool after_power_on(const struct pnp_start_records *records)
{
	/*
	 * The power manager keeps its last record across a soft reset; only a hard reset also
	 * clears the run marker.
	 */
	return ((records->chip_reset & CHIP_RESET_POWER) != 0U) &&
	       (records->scratch1 != PNP_START_RAN_MARKER);
}

/*
 * The first row that matches gives the cause. A restart, after a request or after a fatal error,
 * and an update reset the chip through the watchdog, so their rows come before the watchdog's.
 * The watchdog's row comes before the debugger's: REASON is the fresh record of the reset that
 * just happened, while the power manager keeps its record of a debugger's reset across a reset by
 * the watchdog.
 */
static const struct start_row start_table[] = {
	{after_update, PNP_START_CAUSE_UPDATE},
	{after_fault, PNP_START_CAUSE_FAULT},
	{after_restart, PNP_START_CAUSE_RESTART},
	{after_watchdog_reset, PNP_START_CAUSE_WATCHDOG},
	{after_debug_reset, PNP_START_CAUSE_DEBUG},
	{after_power_on, PNP_START_CAUSE_POWER},
};

static const char *const cause_names[] = {
	[PNP_START_CAUSE_OTHER] = "other",       [PNP_START_CAUSE_UPDATE] = "update",
	[PNP_START_CAUSE_RESTART] = "restart",   [PNP_START_CAUSE_DEBUG] = "debug",
	[PNP_START_CAUSE_WATCHDOG] = "watchdog", [PNP_START_CAUSE_POWER] = "power",
	[PNP_START_CAUSE_FAULT] = "fault",
};

static struct pnp_start_records start_records;
static bool start_records_found;
static enum pnp_start_cause start_cause = PNP_START_CAUSE_OTHER;

enum pnp_start_cause pnp_supervisor_classify(const struct pnp_start_records *records)
{
	CHECKIF(records == NULL) {
		return PNP_START_CAUSE_OTHER;
	}

	ARRAY_FOR_EACH_PTR(start_table, row) {
		if (row->matches(records)) {
			return row->cause;
		}
	}

	return PNP_START_CAUSE_OTHER;
}

enum pnp_start_cause pnp_supervisor_start_cause(void)
{
	return start_cause;
}

const struct pnp_start_records *pnp_supervisor_start_records(void)
{
	return start_records_found ? &start_records : NULL;
}

/* A SoC without a port has no records. */
__weak int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	ARG_UNUSED(records);

	return -ENOTSUP;
}

/* A SoC without a port has no restart. */
__weak int pnp_supervisor_arch_reboot(uint32_t marker)
{
	ARG_UNUSED(marker);

	return -ENOTSUP;
}

/* A SoC or a button without a direct sample of the line. */
__weak int pnp_supervisor_arch_button_sample(void)
{
	return -ENOTSUP;
}

/*
 * Needs the kernel's system timer. It serves a port that samples the line but has no delay of
 * its own: the library calls no delay where the sample answers -ENOTSUP.
 */
__weak void pnp_supervisor_arch_delay(uint32_t us)
{
	k_busy_wait(us);
}

/* A SoC without a port leaves the bus to its device stack. */
__weak void pnp_supervisor_arch_bus_leave(void)
{
}

static int supervisor_capture(void)
{
	if (pnp_supervisor_arch_capture(&start_records) == 0) {
		start_records_found = true;
		start_cause = pnp_supervisor_classify(&start_records);
	}

	return 0;
}

/* Before every device: no device may use the first level of initialisation. */
SYS_INIT(supervisor_capture, EARLY, 0);

#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)

BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_ALIAS(watchdog0)),
	     "The supervisor's watchdog needs the alias watchdog0 on an enabled watchdog");

/* Only a cooperative feeder keeps up with a preemptible thread that never blocks. */
BUILD_ASSERT((CONFIG_PNP_SUPERVISOR_PRIORITY < 0) &&
		     (CONFIG_PNP_SUPERVISOR_PRIORITY >= -CONFIG_NUM_COOP_PRIORITIES),
	     "CONFIG_PNP_SUPERVISOR_PRIORITY must be a cooperative priority");

#if defined(CONFIG_SD_STACK)
/*
 * The board's SD host sleeps between its polls of a busy card, but the SD stack's wait for a
 * ready card does not yield: it lasts up to the data timeout plus the time of its polls, which
 * its loop does not count. Two such waits can follow each other with no yield between them, the
 * one that ends a failed write and the sync that the USB mass-storage class issues at once, in a
 * cooperative thread that keeps the feeder from running. Twice the data timeout must therefore
 * stay within the three quarters of the watchdog's timeout that a thread may hold the processor
 * for. The time of the polls is the unknown part of that margin: it is to be measured on the
 * board.
 */
BUILD_ASSERT((8LL * CONFIG_SD_DATA_TIMEOUT) <= (3LL * CONFIG_PNP_SUPERVISOR_TIMEOUT_MS),
	     "Twice CONFIG_SD_DATA_TIMEOUT exceeds three quarters of "
	     "CONFIG_PNP_SUPERVISOR_TIMEOUT_MS");
#endif

/* A feed every quarter of the timeout: a thread may hold the processor for three quarters. */
#define FEED_PERIOD_MS (CONFIG_PNP_SUPERVISOR_TIMEOUT_MS / 4)

static const struct device *const wdt_dev = DEVICE_DT_GET_OR_NULL(DT_ALIAS(watchdog0));
static int wdt_channel = -1;
static struct k_timer feed_timer;

static void watchdog_arm(void)
{
	const struct wdt_timeout_cfg cfg = {
		.window.min = 0U,
		.window.max = CONFIG_PNP_SUPERVISOR_TIMEOUT_MS,
		.callback = NULL,
		.flags = WDT_FLAG_RESET_SOC,
	};
	int channel;
	int ret;

	if (!device_is_ready(wdt_dev)) {
		LOG_ERR("Watchdog %s not ready", wdt_dev->name);
		return;
	}

	channel = wdt_install_timeout(wdt_dev, &cfg);
	if (channel < 0) {
		LOG_ERR("Watchdog timeout not installed: %d", channel);
		return;
	}

	/*
	 * A driver may start the watchdog before a later step of its set-up fails, so the feeder
	 * runs on the installed timeout whatever the set-up returns.
	 */
	ret = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);
	if (ret < 0) {
		LOG_ERR("Watchdog set-up failed: %d", ret);
	}

	wdt_channel = channel;
}

static void supervisor_feed(void *p1, void *p2, void *p3)
{
	bool failure_logged = false;
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (wdt_channel < 0) {
		/* The watchdog did not start: there is nothing to feed. */
		return;
	}

	k_timer_init(&feed_timer, NULL, NULL);
	k_timer_start(&feed_timer, K_NO_WAIT, K_MSEC(FEED_PERIOD_MS));

	while (true) {
		(void)k_timer_status_sync(&feed_timer);

		ret = wdt_feed(wdt_dev, wdt_channel);
		if ((ret < 0) && !failure_logged) {
			/* Once: a watchdog that never started fails every feed. */
			LOG_ERR("Watchdog not fed: %d", ret);
			failure_logged = true;
		}
	}
}

/* Static threads start after the last level of initialisation, once the watchdog is armed. */
K_THREAD_DEFINE(pnp_supervisor, CONFIG_PNP_SUPERVISOR_STACK_SIZE, supervisor_feed, NULL, NULL, NULL,
		CONFIG_PNP_SUPERVISOR_PRIORITY, 0, 0);

#endif /* CONFIG_PNP_SUPERVISOR_WATCHDOG */

#if DT_HAS_CHOSEN(plugnpwn_button)

/*
 * In synchronous mode each event reaches the callback from the reporting driver itself: no
 * queue can drop one, and no input thread can be starved.
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_INPUT) && IS_ENABLED(CONFIG_INPUT_MODE_SYNCHRONOUS),
	     "The button chosen as plugnpwn,button needs CONFIG_INPUT and "
	     "CONFIG_INPUT_MODE_SYNCHRONOUS");

/* The restart's wait sleeps until absolute times of the uptime. */
BUILD_ASSERT(IS_ENABLED(CONFIG_TIMEOUT_64BIT),
	     "The button chosen as plugnpwn,button needs CONFIG_TIMEOUT_64BIT");

/*
 * With a tick rate that is a multiple of 1000 per second, the wait's times in milliseconds are
 * whole ticks: its step, its lateness and the check of the settle time below are exact, and a
 * limit at least a millisecond shorter than the settle time always ends in -EAGAIN.
 */
BUILD_ASSERT((CONFIG_SYS_CLOCK_TICKS_PER_SEC % 1000) == 0,
	     "The button chosen as plugnpwn,button needs CONFIG_SYS_CLOCK_TICKS_PER_SEC to be a "
	     "multiple of 1000");

#define BUTTON_NODE DT_CHOSEN(plugnpwn_button)

/*
 * The restart's wait sleeps in steps of at most this time, so that it notices when it was kept
 * from running: what holds the processor may also keep the button's driver from polling.
 */
#define WAIT_STEP_MS 5

/*
 * A step that ends more than this after its planned end was held up, and the settle time starts
 * again from that wake. A wake normally comes within a tick of its time; the rest leaves room for
 * the short handlers of other threads.
 */
#define WAIT_LATE_MS 5

/*
 * A press in the driver's debounce must be reported before the settle time ends, also after a
 * hold that the wait does not notice: one of up to a step plus the lateness. Checked for a button
 * whose binding names its debounce and poll period as the board's BOOTSEL button does.
 */
BUILD_ASSERT((DT_PROP_OR(BUTTON_NODE, debounce_down_ms, 0) +
	      DT_PROP_OR(BUTTON_NODE, poll_period_ms, 0) + WAIT_STEP_MS + WAIT_LATE_MS) <
		     CONFIG_PNP_SUPERVISOR_SETTLE_MS,
	     "CONFIG_PNP_SUPERVISOR_SETTLE_MS must exceed the chosen button's debounce-down-ms "
	     "plus its poll-period-ms plus the wait's step and lateness");

static const struct device *const button_dev = DEVICE_DT_GET(BUTTON_NODE);

/* The level from the button's events since start-up; its driver starts released. */
static atomic_t button_pressed;
static K_SEM_DEFINE(button_changed, 0, 1);
static bool button_ready;

/* One restart waits at a time: an event wakes one waiter. */
static K_MUTEX_DEFINE(restart_lock);

static void supervisor_button_event(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_KEY) {
		return;
	}

	(void)atomic_set(&button_pressed, (evt->value != 0) ? 1 : 0);
	k_sem_give(&button_changed);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(BUTTON_NODE), supervisor_button_event, NULL);

static void button_hold(void)
{
	int ret;

	if (!device_is_ready(button_dev)) {
		LOG_ERR("Button %s not ready", button_dev->name);
		return;
	}

	/* Under run-time power management the button reports only while it is resumed. */
	ret = pm_device_runtime_get(button_dev);
	if (ret < 0) {
		LOG_ERR("Button %s not resumed: %d", button_dev->name, ret);
		return;
	}

	button_ready = true;
}

/*
 * Waits until the button has stayed released for the settle time, counted only while every step
 * of the wait wakes on time, and returns 0 when that time ended no later than the limit. Times
 * are counted in ticks of the uptime, so that a step's lateness is exact at any tick rate.
 */
static int wait_released(k_timepoint_t end)
{
	const int64_t settle_ticks = (int64_t)k_ms_to_ticks_ceil64(CONFIG_PNP_SUPERVISOR_SETTLE_MS);
	const int64_t step_ticks = (int64_t)k_ms_to_ticks_ceil64(WAIT_STEP_MS);
	const int64_t late_ticks = (int64_t)k_ms_to_ticks_ceil64(WAIT_LATE_MS);
	int64_t settled;
	int64_t now;

	/* An event before the call is in the level already. */
	k_sem_reset(&button_changed);

	/* From the call at the earliest: a press in its debounce has not been reported yet. */
	now = k_uptime_ticks();
	settled = now + settle_ticks;

	while (!sys_timepoint_expired(end)) {
		bool released = (atomic_get(&button_pressed) == 0);
		/* While released, the step that reaches the settle time ends there. */
		bool settles = released && (settled <= (now + step_ticks));
		int64_t planned = settles ? settled : (now + step_ticks);
		k_timeout_t wake = K_TIMEOUT_ABS_TICKS(planned);
		int ret;

		if (sys_timepoint_cmp(end, sys_timepoint_calc(wake)) < 0) {
			/* The limit comes first, so the settle time cannot end within it. */
			wake = sys_timepoint_timeout(end);
			settles = false;
		}

		ret = k_sem_take(&button_changed, wake);
		/* The level before the time: a hold between the two reads counts as late. */
		released = (atomic_get(&button_pressed) == 0);
		now = k_uptime_ticks();

		if ((ret == 0) || (now > (planned + late_ticks))) {
			/*
			 * Any event of the button starts the settle time again, and so does a late
			 * wake: what held the processor may have kept the button's driver from
			 * polling.
			 */
			settled = now + settle_ticks;
			continue;
		}

		if (settles && released) {
			return 0;
		}
	}

	return -EAGAIN;
}

/*
 * A press that began a few milliseconds before the settle time ended is still in its driver's
 * debounce, and no event tells of it yet. So the line is read once more, raw, with interrupts
 * locked, and the reboot follows inside the same lock. A pressed sample, or one that could not be
 * taken, starts the settle time again, as an event does. One raw sample can still read released
 * while a press that has just begun bounces, and a press that begins after it, between the
 * sample and the reset, is not seen.
 */
static int restart_released(k_timeout_t release)
{
	k_timepoint_t end = sys_timepoint_calc(release);
	unsigned int key;
	int level;
	int ret;

	if (!button_ready) {
		return -ENODEV;
	}

	if (k_mutex_lock(&restart_lock, sys_timepoint_timeout(end)) != 0) {
		return -EAGAIN;
	}

	while (true) {
		ret = wait_released(end);
		if (ret != 0) {
			break;
		}

		key = irq_lock();
		level = pnp_supervisor_arch_button_sample();
		/* A line without a direct sample restarts on its events alone. */
		if ((level == 0) || (level == -ENOTSUP)) {
			ret = pnp_supervisor_arch_reboot(PNP_START_RESTART_MARKER);
			irq_unlock(key);
			break;
		}
		irq_unlock(key);
	}

	(void)k_mutex_unlock(&restart_lock);

	return ret;
}

#endif /* DT_HAS_CHOSEN(plugnpwn_button) */

int pnp_supervisor_restart(k_timeout_t release)
{
	/* The system work queue delivers the button's events: a wait there never sees one. */
	if (k_is_in_isr() || (k_current_get() == k_work_queue_thread_get(&k_sys_work_q))) {
		return -EPERM;
	}

	/* restart_released() exists only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)
	return restart_released(release);
#else
	ARG_UNUSED(release);

	return pnp_supervisor_arch_reboot(PNP_START_RESTART_MARKER);
#endif
}

#if defined(CONFIG_PNP_SUPERVISOR_FAULT_RESTART)

/* The handler's wait and its loop exist only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)

/*
 * The handler samples the line every 5 ms, the period at which the button's driver polls it. A
 * shorter period buys nothing, since a change counts only after the settle time, which the check
 * above keeps above the driver's debounce time, and a sample of the BOOTSEL button takes the
 * flash's chip select, which the button shares, from the flash for a moment.
 */
#define RAW_PERIOD_MS 5

/* The release run: a sample at each end of the settle time and every period in between. */
#define RAW_RUN (DIV_ROUND_UP(CONFIG_PNP_SUPERVISOR_SETTLE_MS, RAW_PERIOD_MS) + 1)

/*
 * The samples that could not be taken, with no pressed sample between them, that end the wait: a
 * tenth of a second when they come in a row.
 */
#define RAW_UNREADABLE_LIMIT 20

#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)
/*
 * The wait feeds the watchdog when it starts and at every pressed sample. Without a pressed sample
 * it ends at the latest with the last of RAW_UNREADABLE_LIMIT samples that could not be taken, and
 * fewer than RAW_RUN released samples come before each of them, since a whole run ends the wait.
 * So at most RAW_UNREADABLE_LIMIT times RAW_RUN periods pass from a feed to the end of the wait,
 * and the timeout must hold twice that. The check counts periods of RAW_PERIOD_MS: where the
 * delay's timer does not count, a period can last longer, and the watchdog can then reset the
 * chip, without the marker, before the wait ends. The options' ranges allow values that break the
 * check.
 */
BUILD_ASSERT(CONFIG_PNP_SUPERVISOR_TIMEOUT_MS >=
		     (2 * RAW_UNREADABLE_LIMIT * RAW_RUN * RAW_PERIOD_MS),
	     "With CONFIG_PNP_SUPERVISOR_FAULT_RESTART, CONFIG_PNP_SUPERVISOR_TIMEOUT_MS must be "
	     "at least 200 ms for each sample of the handler's release run, which has "
	     "CONFIG_PNP_SUPERVISOR_SETTLE_MS / 5 samples, rounded up, and one more");
#endif

/*
 * Whether the library has installed the watchdog's timeout. The watchdog then runs, unless its
 * set-up failed: whether a failed set-up started it, the library cannot tell.
 */
static bool fault_watchdog_armed(void)
{
	/* wdt_channel exists only with CONFIG_PNP_SUPERVISOR_WATCHDOG. */
#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)
	return wdt_channel >= 0;
#else
	return false;
#endif
}

/* Feeds the watchdog once the library has installed its timeout, and writes nothing before. */
static void fault_feed(void)
{
	/* wdt_dev and wdt_channel exist only with CONFIG_PNP_SUPERVISOR_WATCHDOG. */
#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)
	if (wdt_channel >= 0) {
		(void)wdt_feed(wdt_dev, wdt_channel);
	}
#endif
}

/*
 * Waits, with interrupts locked, until the line has read released across the settle time. A
 * pressed sample starts the run again and feeds the watchdog, so that neither the restart nor the
 * watchdog resets the chip while the line reads pressed. A sample that could not be taken starts
 * the run again and feeds nothing. Only a pressed sample ends the count of them, and a released
 * one leaves it as it is: 20 with no pressed sample between them end the wait, so that a line that
 * cannot be read, always or now and then, does not hold the restart back.
 */
static int raw_wait_released(void)
{
	uint32_t run = 0U;
	uint32_t unreadable = 0U;

	while (true) {
		int level = pnp_supervisor_arch_button_sample();

		switch (level) {
		case 0:
			/* The count of samples that could not be taken stays as it is. */
			run++;
			if (run == RAW_RUN) {
				return 0;
			}
			break;
		case 1:
			unreadable = 0U;
			run = 0U;
			fault_feed();
			break;
		case -EBUSY:
			run = 0U;
			unreadable++;
			if (unreadable == RAW_UNREADABLE_LIMIT) {
				return -EBUSY;
			}
			break;
		default:
			/* -ENOTSUP: no direct sample of this line. */
			return level;
		}

		pnp_supervisor_arch_delay(RAW_PERIOD_MS * USEC_PER_MSEC);
	}
}

/*
 * The loop guard's halt, once the library has installed the watchdog's timeout. A pressed sample
 * feeds the watchdog; a released one and one that could not be taken feed nothing, so the
 * watchdog resets the chip a whole timeout after the last pressed sample, and samples that cannot
 * be taken let the timeout run. There is no feed at the start: the halt ends as soon as the
 * watchdog allows. After a failed set-up the loop samples and feeds a watchdog that may not run,
 * and the chip then stays stopped until the power goes, as in the plain halt. Returns only when
 * the line gives no direct sample.
 */
static void fault_hold(void)
{
	while (true) {
		int level = pnp_supervisor_arch_button_sample();

		switch (level) {
		case 1:
			fault_feed();
			break;
		case 0:
		case -EBUSY:
			/* The timeout runs on. */
			break;
		default:
			/* -ENOTSUP: no direct sample of this line. */
			return;
		}

		pnp_supervisor_arch_delay(RAW_PERIOD_MS * USEC_PER_MSEC);
	}
}

#endif /* DT_HAS_CHOSEN(plugnpwn_button) */

/*
 * Replaces the kernel's handler, which halts. It runs in the context of the error with interrupts
 * locked, so it uses nothing that blocks or needs an interrupt, and it reads the start cause that
 * the capture wrote before any driver started; a fault before the capture reads OTHER. It never
 * returns: the kernel would then go on without the thread that failed.
 *
 * The chip's boot ROM starts its USB boot loader when the button is down at a reset, so the
 * handler waits until the button's line has read released across the settle time before it
 * restarts the chip. It feeds the watchdog once as the wait starts and then at every pressed
 * sample, although it is no thread: it never returns, so its feed says nothing about the system
 * and keeps nothing else alive: it only holds the reset back, in that wait and in the loop
 * guard's halt, which feeds it at every pressed sample as well, but not as it starts.
 *
 * Limits. A reset that the firmware does not start, such as the watchdog's after a hang, is
 * outside this rule. In a start that did not follow a fault, the handler restarts the chip at
 * once without a chosen button, after a fault before the library's start-up step, with a button
 * that failed to start and with a button that gives no direct sample, and without a release run
 * after 20 samples that could not be taken with no pressed sample between them. A fault inside a
 * sample of the BOOTSEL button leaves the flash's chip select, which that button shares, taken
 * from the flash: the armed watchdog then resets the chip, and before the watchdog is armed, at a
 * later level of initialisation than the one from which the button's driver samples, the chip
 * stays stopped until the power goes. Any other fault inside the handler ends in the halt or in
 * the core's lockup, and the watchdog's reset then does not watch the button. A debugger that
 * halts the chip in the handler's wait or in the loop guard can stop it inside a sample, which the
 * button's driver forbids: reset the chip then instead of resuming it. The RP2350 HAL's panic()
 * halts through k_fatal_halt() without this handler.
 */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	/* Set at the first entry: a fault in the handler can enter it again, from an exception. */
	static volatile bool entered;

	ARG_UNUSED(esf);

	/*
	 * Code that has just failed samples, feeds and restarts nothing: the halt comes at once,
	 * and the armed watchdog ends it.
	 */
	if (entered) {
		k_fatal_halt(reason);
	}
	entered = true;

	/*
	 * Before the log and before any wait: a keyboard reports only changes, so a host keeps the
	 * keys of the last report down, and repeats them, for as long as a device that has stopped
	 * stays on the bus, and the wait lasts as long as the button is held.
	 */
	pnp_supervisor_arch_bus_leave();

	LOG_PANIC();
	LOG_ERR("Fatal error %u", reason);

	if (start_cause == PNP_START_CAUSE_FAULT) {
		/*
		 * A fault at every start would restart the chip as fast as it boots: this start
		 * halts, and only the watchdog, when armed, restarts the chip.
		 */
		LOG_ERR("Halting: this start followed a fault");
		/* button_ready and the handler's loop exist only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)
		/*
		 * The loop needs the button ready and the watchdog's timeout installed. The
		 * watchdog then runs, unless its set-up failed: whether it runs after that, the
		 * library cannot tell.
		 */
		if (button_ready && fault_watchdog_armed()) {
			fault_hold();
		}
#endif
	} else {
		int ret;

		/* button_ready and the handler's wait exist only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)
		/*
		 * Without button_ready, after a fault before the library's start-up step or with a
		 * button that failed to start, the restart comes at once. Otherwise the feed lets
		 * this restart, with its marker, come before a reset by the watchdog, which would
		 * carry none. The restart follows whatever the wait returns: at once when the line
		 * gives no direct sample, and without a release run after 20 samples that could not
		 * be taken with no pressed sample between them.
		 */
		if (button_ready) {
			fault_feed();
			(void)raw_wait_released();
		}
#endif

		/* Does not return when the reset succeeds. */
		ret = pnp_supervisor_arch_reboot(PNP_START_FAULT_MARKER);

		LOG_ERR("Halting: restart returned %d", ret);
	}

	k_fatal_halt(reason);
}

#endif /* CONFIG_PNP_SUPERVISOR_FAULT_RESTART */

static int supervisor_start(void)
{
	LOG_INF("Start cause: %s", cause_names[start_cause]);
	if (start_records_found) {
		LOG_DBG("CHIP_RESET 0x%08x REASON 0x%08x boot type %d SCRATCH 0x%08x 0x%08x",
			start_records.chip_reset, start_records.watchdog_reason,
			start_records.boot_type, start_records.scratch0, start_records.scratch1);
	}

	/* button_hold() exists only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)
	button_hold();
#endif

	/* watchdog_arm() exists only with CONFIG_PNP_SUPERVISOR_WATCHDOG. */
#if defined(CONFIG_PNP_SUPERVISOR_WATCHDOG)
	watchdog_arm();
#endif

	return 0;
}

/* After every device, the button's driver included, and before the static threads start. */
SYS_INIT(supervisor_start, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
