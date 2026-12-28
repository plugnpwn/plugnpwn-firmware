/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A press test of the device's button, which pulls the chip-select line of the flash to ground: a
 * press loads that line while the chip fetches from the flash. After the first line the main
 * thread checks that the button is ready and then that the table lies in flash, and stops at the
 * first check that fails, with a result line. Otherwise it takes the button's events, which come
 * as the application gets them, through an input callback on the chosen button: it counts and
 * prints them, and sets the LED by the rules of verdict.h while it can drive it. Meanwhile a
 * thread of the lowest application priority keeps reading a constant table in flash, several
 * times larger than the flash cache, and compares the CRC of each pass with that of the first: a
 * fetch that a press disturbed can show as a failed CRC, or stop the image with a fault.
 */

/*
 * The image reads the power manager's reset register through the RP2350's HAL, and takes the
 * address range of the flash from it.
 */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "the button press test builds for RP2350 boards only"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* pico-sdk includes */
#include <hardware/regs/addressmap.h>
#include <hardware/structs/powman.h>

#include <plugnpwn/build_text.h>

#include "verdict.h"

#if !DT_HAS_CHOSEN(plugnpwn_button)
#error "the devicetree must choose the button as plugnpwn,button"
#endif

#define BUTTON_NODE DT_CHOSEN(plugnpwn_button)

/* The red half of the two-colour LED; on a board with one LED, that LED. */
#define RED_NODE   DT_ALIAS(pwm_led0)
/* The green half of the LED. */
#define GREEN_NODE DT_ALIAS(pwm_led1)

/*
 * A board with one LED has no pwm-led1: the rule of verdict.h then lights that LED while the
 * button is pressed, and a failure shows on the console alone. Devicetree decides this at build
 * time.
 */
#define HAS_GREEN DT_HAS_ALIAS(pwm_led1)

/* An LED can be driven only when its node has "pwms" and its PWM controller is enabled. */
#define PWM_LED_USABLE(node_id)                                                                    \
	UTIL_AND(DT_NODE_HAS_PROP(node_id, pwms), DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(node_id)))

#if !PWM_LED_USABLE(RED_NODE)
#error "pwm-led0 must name a PWM LED whose controller is enabled"
#endif

#if HAS_GREEN && !PWM_LED_USABLE(GREEN_NODE)
#error "pwm-led1 must name a PWM LED whose controller is enabled"
#endif

#define TARGET_PRESSES ((uint32_t)CONFIG_BRINGUP_BUTTON_TARGET)
#define REPORT_MS      ((int64_t)CONFIG_BRINGUP_BUTTON_REPORT_SEC * MSEC_PER_SEC)

/* Room for the events of many presses while the main thread prints. */
#define EVENT_QUEUE_LEN 32

/* The failed passes that get a line each; the counts line counts every one. */
#define CRC_ERROR_LINES 8

/* The reader's stack. No stack of the image has been measured on a board. */
#define READER_STACK_SIZE 1024

/* The reader takes the core whenever nothing else runs. */
#define READER_PRIORITY K_LOWEST_APPLICATION_THREAD_PRIO

/* A word of the table: distinct at each index, with every bit changing along the table. */
#define TABLE_WORD(i, block) ((((block) * 1024U) + (i)) * 0x9E3779B1U)
#define TABLE_BLOCK(block)   LISTIFY(1024, TABLE_WORD, (,), block)

/* 64 KiB of constants, which stay in flash. */
static const uint32_t table[] = {
	TABLE_BLOCK(0),  TABLE_BLOCK(1),  TABLE_BLOCK(2),  TABLE_BLOCK(3),
	TABLE_BLOCK(4),  TABLE_BLOCK(5),  TABLE_BLOCK(6),  TABLE_BLOCK(7),
	TABLE_BLOCK(8),  TABLE_BLOCK(9),  TABLE_BLOCK(10), TABLE_BLOCK(11),
	TABLE_BLOCK(12), TABLE_BLOCK(13), TABLE_BLOCK(14), TABLE_BLOCK(15),
};

/* With the table several times larger than the flash cache, every pass refills the cache. */
BUILD_ASSERT(sizeof(table) >= (4U * (XIP_SRAM_END - XIP_SRAM_BASE)),
	     "the table must be at least four times the flash cache");

/* What the callback keeps of one event of the button. */
struct button_event {
	int64_t uptime_ms;
	bool pressed;
};

/* What the main thread counts and keeps itself. */
struct test_counts {
	uint32_t presses;
	uint32_t releases;
	/* The uptime of the last press taken. */
	int64_t press_ms;
	/* The button's level in the last event taken, for the LED's rule. */
	bool pressed;
};

/* What the reader and the callback count, as the main thread reads it. */
struct shared_counts {
	uint32_t passes;
	uint32_t crc_bad;
	uint32_t lost;
};

K_MSGQ_DEFINE_STATIC_TYPE(button_events, struct button_event, EVENT_QUEUE_LEN);

/* Events that found the queue full, since the start. */
static atomic_t lost = ATOMIC_INIT(0);
/* The reader's passes over the table, and those whose CRC differed from the first. */
static atomic_t passes = ATOMIC_INIT(0);
static atomic_t crc_bad = ATOMIC_INIT(0);

/* The CRC of the first pass, made by the main thread before the reader starts. */
static uint32_t crc_first;

/* One line at a time on the console, from the main thread and from the reader. */
static K_MUTEX_DEFINE(print_lock);

static K_THREAD_STACK_DEFINE(reader_stack, READER_STACK_SIZE);
static struct k_thread reader_thread;

static const struct pwm_dt_spec red = PWM_DT_SPEC_GET(RED_NODE);
/* All zero on a board with one LED, where HAS_GREEN keeps every use away from it. */
static const struct pwm_dt_spec green = PWM_DT_SPEC_GET_OR(GREEN_NODE, {0});

/* The LED belongs to the main thread alone, and is driven only while this is set. */
static bool led_usable;

/*
 * Runs where the driver reports the event, inside its poll on the system work queue, so it never
 * waits: it queues the event with its uptime, and counts an event that finds the queue full.
 */
static void on_button(struct input_event *evt, void *user_data)
{
	struct button_event event;

	ARG_UNUSED(user_data);

	/* As in the firmware, a key event is a press or a release, whatever its code. */
	if (evt->type != INPUT_EV_KEY) {
		return;
	}

	event.uptime_ms = k_uptime_get();
	event.pressed = (evt->value != 0);

	if (k_msgq_put(&button_events, &event, K_NO_WAIT) != 0) {
		(void)atomic_inc(&lost);
	}
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(BUTTON_NODE), on_button, NULL);

/* Reads the table without a pause and prints the first failed passes. */
static void reader(void *p1, void *p2, void *p3)
{
	atomic_val_t pass;
	atomic_val_t bad;
	uint32_t crc;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		crc = crc32_ieee((const uint8_t *)table, sizeof(table));
		pass = atomic_inc(&passes) + 1;

		if (crc == crc_first) {
			continue;
		}

		bad = atomic_inc(&crc_bad) + 1;
		if (bad <= CRC_ERROR_LINES) {
			(void)k_mutex_lock(&print_lock, K_FOREVER);
			printk("button: crc_error=%u pass=%u crc=0x%08x\n", (uint32_t)bad,
			       (uint32_t)pass, crc);
			(void)k_mutex_unlock(&print_lock);
		}
	}
}

/* The LED's one line. From then on the image leaves the LED alone, and the lines go on. */
static void led_give_up(int err)
{
	led_usable = false;

	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("button: led_error=%d\n", err);
	(void)k_mutex_unlock(&print_lock);
}

/* Full duty or off. A write that fails gives the LED up. */
static bool led_put(const struct pwm_dt_spec *led, bool on)
{
	int ret = pwm_set_pulse_dt(led, on ? led->period : 0U);

	if (ret < 0) {
		led_give_up(ret);
	}

	return ret >= 0;
}

/*
 * Sets the LED to what the rule of verdict.h gives. What the rule does not light goes off before
 * what it lights goes on, and a write that fails ends the call, so the two colours are never lit
 * together.
 */
static void led_show(bool failed, bool pressed)
{
	struct led_lit lit = verdict_led(HAS_GREEN, failed, pressed);
	bool ok = led_usable;

	if (ok && HAS_GREEN && !lit.green) {
		ok = led_put(&green, false);
	}

	if (ok && !lit.red) {
		ok = led_put(&red, false);
	}

	if (ok && lit.red) {
		ok = led_put(&red, true);
	}

	if (ok && HAS_GREEN && lit.green) {
		(void)led_put(&green, true);
	}
}

/* After line 1: both off, the button released. A PWM device that is not ready gives the LED up. */
static void led_start(void)
{
	if (pwm_is_ready_dt(&red) && (!HAS_GREEN || pwm_is_ready_dt(&green))) {
		led_usable = true;
		led_show(false, false);
	} else {
		led_give_up(-ENODEV);
	}
}

/* Reads what the reader and the callback count. */
static void shared_get(struct shared_counts *s)
{
	/* The failures first: a line then never shows more failed passes than passes. */
	s->crc_bad = (uint32_t)atomic_get(&crc_bad);
	s->lost = (uint32_t)atomic_get(&lost);
	s->passes = (uint32_t)atomic_get(&passes);
}

/*
 * The checks of the start, in this order: a button that is not ready reports no event, and a
 * table that is not read from the flash tests nothing. Gives the reason of the first that fails,
 * or NULL when both pass.
 */
static const char *start_check(void)
{
	uintptr_t table_start = (uintptr_t)table;
	uintptr_t table_end = table_start + sizeof(table);
	const char *why;

	if (!device_is_ready(DEVICE_DT_GET(BUTTON_NODE))) {
		why = "button_not_ready";
	} else if ((table_start < XIP_BASE) || (table_end > XIP_SRAM_BASE)) {
		why = "table_not_in_flash";
	} else {
		why = NULL;
	}

	return why;
}

static void print_start(uint32_t chip_reset)
{
	/* A reset can cut the line that was being sent: this line starts on a line of its own. */
	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("\nbutton: build=%s node=%s chip_reset=0x%08x table=%u crc=0x%08x target=%u\n",
	       PNP_BUILD_TEXT, DT_NODE_FULL_NAME(BUTTON_NODE), chip_reset, (uint32_t)sizeof(table),
	       crc_first, TARGET_PRESSES);
	(void)k_mutex_unlock(&print_lock);
}

static void print_result(const struct test_counts *t, const struct shared_counts *s)
{
	(void)k_mutex_lock(&print_lock, K_FOREVER);

	if (verdict_failed(s->crc_bad, s->lost)) {
		printk("button: result=fail presses=%u passes=%u crc_bad=%u lost=%u\n", t->presses,
		       s->passes, s->crc_bad, s->lost);
	} else {
		printk("button: result=pass presses=%u passes=%u\n", t->presses, s->passes);
	}

	(void)k_mutex_unlock(&print_lock);
}

static void print_counts(const struct test_counts *t)
{
	struct shared_counts s;

	shared_get(&s);
	/* Also without an event: a failure reaches the LED's rule within a report period. */
	led_show(verdict_failed(s.crc_bad, s.lost), t->pressed);

	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("button: presses=%u releases=%u passes=%u crc_bad=%u lost=%u uptime_s=%u\n",
	       t->presses, t->releases, s.passes, s.crc_bad, s.lost,
	       (uint32_t)(k_uptime_get() / MSEC_PER_SEC));
	(void)k_mutex_unlock(&print_lock);
}

/* Shows one event on the LED and prints it; the press that reaches the target adds the result. */
static void take_event(struct test_counts *t, const struct button_event *event)
{
	struct shared_counts s;

	/* The counts first, so that the LED's rule takes a failure from this event on. */
	shared_get(&s);
	t->pressed = event->pressed;
	led_show(verdict_failed(s.crc_bad, s.lost), t->pressed);

	if (event->pressed) {
		t->presses++;
		t->press_ms = event->uptime_ms;

		(void)k_mutex_lock(&print_lock, K_FOREVER);
		printk("button: event=press n=%u uptime_ms=%lld\n", t->presses, event->uptime_ms);
		(void)k_mutex_unlock(&print_lock);

		if (t->presses == TARGET_PRESSES) {
			print_result(t, &s);
		}
	} else {
		t->releases++;

		(void)k_mutex_lock(&print_lock, K_FOREVER);
		printk("button: event=release n=%u uptime_ms=%lld held_ms=%lld\n", t->releases,
		       event->uptime_ms, event->uptime_ms - t->press_ms);
		(void)k_mutex_unlock(&print_lock);
	}
}

int main(void)
{
	/* Read once and printed raw, as the boot marker prints it. */
	uint32_t chip_reset = powman_hw->chip_reset;
	struct test_counts t = {0};
	struct button_event event;
	const char *why;
	int64_t next_ms;

	crc_first = crc32_ieee((const uint8_t *)table, sizeof(table));
	print_start(chip_reset);

	/* After line 1, the image's first line: the LED's line can only follow it. */
	led_start();

	why = start_check();
	if (why != NULL) {
		(void)k_mutex_lock(&print_lock, K_FOREVER);
		printk("button: result=fail why=%s\n", why);
		(void)k_mutex_unlock(&print_lock);

		/* The LED's rule with the test failed; neither the reader nor the count starts. */
		led_show(true, t.pressed);

		return 0;
	}

	(void)k_thread_create(&reader_thread, reader_stack, K_THREAD_STACK_SIZEOF(reader_stack),
			      reader, NULL, NULL, NULL, READER_PRIORITY, 0, K_NO_WAIT);

	/* An absolute deadline keeps the period of the counts line whatever printing takes. */
	next_ms = k_uptime_get() + REPORT_MS;

	while (true) {
		if (k_msgq_get(&button_events, &event, K_TIMEOUT_ABS_MS(next_ms)) == 0) {
			take_event(&t, &event);
		}

		/* Also when events keep coming: the deadline is checked after each one. */
		if (k_uptime_get() >= next_ms) {
			print_counts(&t);
			next_ms += REPORT_MS;
		}
	}

	return 0;
}
