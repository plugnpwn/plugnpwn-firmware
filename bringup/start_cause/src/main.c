/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Prints what the chip records at every start and the cause of the start that the product's
 * library derives from those records, and can then make the chip start again by itself, as the
 * build's action says: by a fatal error, a hang that the watchdog ends, a reboot of the core,
 * or the library's restart. The library keeps the power manager's record of the last chip
 * reset, the watchdog's reason, its SCRATCH0 and SCRATCH1 and the boot type; the image reads
 * the rest itself, before any driver starts.
 *
 * An action runs once after a power-on or an update, the panic twice. The image's own record
 * lives in the power manager's SCRATCH4, which neither the boot ROM's reboot nor the watchdog's
 * driver writes, and it is written before the action. That record and the cause of the start
 * decide whether a start acts, so that a lost record still leaves the cause as a limit; the help
 * of BRINGUP_START_CAUSE_AFTER_OTHER names the one case in which the record alone is the limit.
 */

/* The image reads and writes registers of the RP2350 through its HAL. */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "the start cause image builds for RP2350 boards only"
#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/input/input.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

/* pico-sdk includes */
#include <hardware/structs/powman.h>
#include <hardware/structs/watchdog.h>

#include <plugnpwn/build_text.h>
#include <plugnpwn/supervisor.h>

#include "decision.h"

/* The power manager's scratch register that holds the image's record. */
#define RECORD_SCRATCH 4

/* The watchdog's scratch registers that the library does not keep: SCRATCH2 to SCRATCH7. */
#define WDT_SCRATCH_FIRST 2
#define WDT_SCRATCH_COUNT 6

/* The alive lines come from a thread of the main thread's priority. */
#define ALIVE_PRIORITY   CONFIG_MAIN_THREAD_PRIORITY
#define ALIVE_STACK_SIZE 1024
#define ALIVE_PERIOD_MS  1000

static const char *const action_names[] = {
	[ACTION_NONE] = "none",     [ACTION_PANIC] = "panic",     [ACTION_HANG] = "hang",
	[ACTION_REBOOT] = "reboot", [ACTION_RESTART] = "restart",
};

/* The causes by the names that the lines print: the library exports no name. */
static const char *const cause_names[] = {
	[PNP_START_CAUSE_OTHER] = "other",       [PNP_START_CAUSE_UPDATE] = "update",
	[PNP_START_CAUSE_RESTART] = "restart",   [PNP_START_CAUSE_DEBUG] = "debug",
	[PNP_START_CAUSE_WATCHDOG] = "watchdog", [PNP_START_CAUSE_POWER] = "power",
	[PNP_START_CAUSE_FAULT] = "fault",
};

/* The button's level, as its events give it. */
enum button_level {
	BUTTON_UNKNOWN = 0,
	BUTTON_RELEASED,
	BUTTON_PRESSED,
};

/* Written by the button's callback and read by the alive lines. */
static atomic_t button_level = ATOMIC_INIT(BUTTON_UNKNOWN);

/* The registers that the library does not keep, as found before any driver started. */
static uint32_t found_wdt_ctrl;
static uint32_t found_wdt_scratch[WDT_SCRATCH_COUNT];
static uint32_t found_record;

/* The uptime of line 3, from which the action's delay and the alive lines count. */
static int64_t lines_end_ms;

/* One line at a time on the console, from the main thread and from the alive thread. */
static K_MUTEX_DEFINE(line_lock);

/*
 * Before any driver starts: the watchdog's driver clears SCRATCH4 to SCRATCH7 when the library
 * sets the watchdog up. The library's capture runs at the same level and keeps SCRATCH0 and
 * SCRATCH1, so the order of the two does not matter. This only reads: it calls nothing of the
 * kernel and writes no register.
 */
static int records_read(void)
{
	found_wdt_ctrl = watchdog_hw->ctrl;

	ARRAY_FOR_EACH(found_wdt_scratch, i) {
		found_wdt_scratch[i] = watchdog_hw->scratch[WDT_SCRATCH_FIRST + i];
	}

	found_record = powman_hw->scratch[RECORD_SCRATCH];

	return 0;
}

SYS_INIT(records_read, EARLY, 0);

static __printf_like(1, 2) void line(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	(void)k_mutex_lock(&line_lock, K_FOREVER);
	vprintk(fmt, ap);
	(void)k_mutex_unlock(&line_lock);
	va_end(ap);
}

static const char *cause_name(enum pnp_start_cause cause)
{
	/* A cause that the table does not name still prints a word. */
	return ((size_t)cause < ARRAY_SIZE(cause_names)) ? cause_names[cause] : "unknown";
}

static const char *button_text(void)
{
	const char *text;

	switch (atomic_get(&button_level)) {
	case BUTTON_PRESSED:
		text = "pressed";
		break;
	case BUTTON_RELEASED:
		text = "released";
		break;
	default:
		/* No event yet, or no chosen button. */
		text = "n/a";
		break;
	}

	return text;
}

#if DT_HAS_CHOSEN(plugnpwn_button)

/* Runs in the driver's poll, on the system work queue: it only keeps the level. */
static void button_event(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	if (evt->type != INPUT_EV_KEY) {
		return;
	}

	(void)atomic_set(&button_level, (evt->value != 0) ? BUTTON_PRESSED : BUTTON_RELEASED);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(plugnpwn_button)), button_event, NULL);

#endif /* DT_HAS_CHOSEN(plugnpwn_button) */

/* The member of the action's choice that the build sets. */
static enum action build_action(void)
{
	enum action action;

	if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_PANIC)) {
		action = ACTION_PANIC;
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_HANG)) {
		action = ACTION_HANG;
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_REBOOT)) {
		action = ACTION_REBOOT;
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_RESTART)) {
		action = ACTION_RESTART;
	} else {
		action = ACTION_NONE;
	}

	return action;
}

static void alive_run(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (uint32_t n = 1U; true; n++) {
		/* An absolute deadline keeps the period whatever printing takes. */
		(void)k_sleep(K_TIMEOUT_ABS_MS(lines_end_ms + ((int64_t)n * ALIVE_PERIOD_MS)));
		line("start_cause: alive=%u button=%s\n", n, button_text());
	}
}

/* Created before main() runs, and started by main() after line 3. */
K_THREAD_DEFINE(alive_tid, ALIVE_STACK_SIZE, alive_run, NULL, NULL, NULL, ALIVE_PRIORITY, 0,
		SYS_FOREVER_MS);

/* Returns only when the action did not end the start. */
static int action_run(void)
{
	int ret = 0;

	if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_PANIC)) {
		k_panic();
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_HANG)) {
		/*
		 * Interrupts stay locked for good, so the key is not kept: no other thread runs
		 * again, the library's feeder included, and nothing feeds the watchdog.
		 */
		(void)irq_lock();
		while (true) {
			/* Only the watchdog's time-out ends this start. */
		}
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_REBOOT)) {
		/* Resets the core alone, whatever the type asked for. */
		sys_reboot(SYS_REBOOT_COLD);
	} else if (IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_ACTION_RESTART)) {
		ret = pnp_supervisor_restart(K_FOREVER);
	} else {
		/* A build without an action never calls this. */
	}

	return ret;
}

/* At the end of the delay: the record, line 5, the action, and line 6 if the action returns. */
static void action_take(enum action action, uint32_t count)
{
	const char *name = action_names[action];
	int ret;

	(void)k_sleep(K_TIMEOUT_ABS_MS(lines_end_ms + CONFIG_BRINGUP_START_CAUSE_DELAY_MS));

	/* Before the action: a record that survives its reset keeps it from running again. */
	powman_hw->scratch[RECORD_SCRATCH] = record_make(action, count);

	/*
	 * Line 5 is the image's last line before a panic, a hang or a reboot. The restart's wait
	 * needs the alive lines, so for it the lock is held for each line alone.
	 */
	if (action != ACTION_RESTART) {
		(void)k_mutex_lock(&line_lock, K_FOREVER);
	}

	line("start_cause: act=%s now\n", name);
	ret = action_run();
	line("start_cause: act=%s returned=%d\n", name, ret);

	if (action != ACTION_RESTART) {
		(void)k_mutex_unlock(&line_lock);
	}
}

int main(void)
{
	const struct pnp_start_records *records = pnp_supervisor_start_records();
	enum pnp_start_cause cause = pnp_supervisor_start_cause();
	enum action action = build_action();
	const char *why = NULL;
	uint32_t next;

	/* A reset can cut the line being sent: the newline keeps line 1 apart from it. */
	if (records != NULL) {
		line("\nstart_cause: build=%s cause=%s chip_reset=0x%08x reason=0x%08x boot_type=%d"
		     " scratch0=0x%08x scratch1=0x%08x wdt_ctrl=0x%08x action=%s uptime_us=%llu\n",
		     PNP_BUILD_TEXT, cause_name(cause), records->chip_reset,
		     records->watchdog_reason, records->boot_type, records->scratch0,
		     records->scratch1, found_wdt_ctrl, action_names[action],
		     k_ticks_to_us_floor64(k_uptime_ticks()));
	} else {
		line("\nstart_cause: build=%s cause=%s records=n/a wdt_ctrl=0x%08x action=%s"
		     " uptime_us=%llu\n",
		     PNP_BUILD_TEXT, cause_name(cause), found_wdt_ctrl, action_names[action],
		     k_ticks_to_us_floor64(k_uptime_ticks()));
	}

	line("start_cause: scratch2=0x%08x scratch3=0x%08x scratch4=0x%08x scratch5=0x%08x"
	     " scratch6=0x%08x scratch7=0x%08x record=0x%08x\n",
	     found_wdt_scratch[0], found_wdt_scratch[1], found_wdt_scratch[2], found_wdt_scratch[3],
	     found_wdt_scratch[4], found_wdt_scratch[5], found_record);

	next = decide(action, record_count(found_record, action), cause,
		      IS_ENABLED(CONFIG_BRINGUP_START_CAUSE_AFTER_OTHER), &why);
	if (next != 0U) {
		line("start_cause: act=%s in_ms=%d count=%u\n", action_names[action],
		     CONFIG_BRINGUP_START_CAUSE_DELAY_MS, next);
	} else {
		line("start_cause: act=none why=%s\n", why);
	}

	lines_end_ms = k_uptime_get();
	k_thread_start(alive_tid);

	if (next != 0U) {
		action_take(action, next);
	}

	return 0;
}
