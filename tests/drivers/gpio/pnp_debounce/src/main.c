/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The debounce filter on three lines: an emulated one, which a timer sets while a read waits in
 * the call; the suite's counting controller, active low, which counts the samples that the filter
 * takes and fails a chosen one; and a second emulated line, whose filter a function of the suite
 * configures and reads during the system's start, at the SD host's level and priority. The cases
 * run in the order of their names: the first reads the first two filters before anything has
 * configured their pins, each later one configures the pin that it reads, and the last checks what
 * the start function got.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "counting_gpio.h"

#define EMUL_FILTER_NODE     DT_NODELABEL(emul_filter)
#define COUNTING_FILTER_NODE DT_NODELABEL(counting_filter)
#define START_FILTER_NODE    DT_NODELABEL(start_filter)

/* The two filters that the cases read have the same debounce time */
#define DEBOUNCE_MS DT_PROP(EMUL_FILTER_NODE, debounce_ms)
BUILD_ASSERT(DT_PROP(COUNTING_FILTER_NODE, debounce_ms) == DEBOUNCE_MS,
	     "the cases take one debounce time for both filters");

/* The emulated lines' pins on their port: the cases' line, and the one read during the start */
#define EMUL_PIN  DT_GPIO_PIN(EMUL_FILTER_NODE, input_gpios)
#define START_PIN DT_GPIO_PIN(START_FILTER_NODE, input_gpios)

/* A glitch: the line is back at the accepted level after this long */
#define GLITCH_MS 5
BUILD_ASSERT((2 * GLITCH_MS) < DEBOUNCE_MS, "a glitch fits well inside the debounce time");

/* How long a read may end after what it waits for: a few samples about a millisecond apart */
#define LATE_MS 3

/* The second reader starts this long into the first reader's confirmation */
#define SECOND_START_MS 2

/* An error that only the counting line gives, so that it cannot be the filter's own */
#define LINE_ERROR (-ETIMEDOUT)

#define SECOND_STACK_SIZE 1024

/* Milliseconds in ticks, as a signed uptime difference */
#define MS_TICKS(ms) ((int64_t)k_ms_to_ticks_ceil64(ms))

static const struct device *const emul_port =
	DEVICE_DT_GET(DT_GPIO_CTLR(EMUL_FILTER_NODE, input_gpios));
static const struct device *const emul_filter = DEVICE_DT_GET(EMUL_FILTER_NODE);
static const struct device *const counting_filter = DEVICE_DT_GET(COUNTING_FILTER_NODE);
static const struct device *const start_port =
	DEVICE_DT_GET(DT_GPIO_CTLR(START_FILTER_NODE, input_gpios));
static const struct device *const start_filter = DEVICE_DT_GET(START_FILTER_NODE);

/* Sets the emulated line to the level in the timer's user data */
static void line_timer_expiry(struct k_timer *timer)
{
	int level = (int)(uintptr_t)k_timer_user_data_get(timer);

	(void)gpio_emul_input_set(emul_port, EMUL_PIN, level);
}

static K_TIMER_DEFINE(line_timer, line_timer_expiry, NULL);

/* The emulated line goes to level ms from now, from the timer's interrupt */
static void line_after(int level, int32_t ms)
{
	k_timer_user_data_set(&line_timer, (void *)(uintptr_t)level);
	k_timer_start(&line_timer, K_MSEC(ms), K_NO_WAIT);
}

/* The emulated line at level, then pin 0 of its filter configured: level is the accepted one */
static void emul_start(int level)
{
	/* The emulated controller takes a level only on an input line */
	zassert_ok(gpio_pin_configure(emul_port, EMUL_PIN, GPIO_INPUT));
	zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, level));
	zassert_ok(gpio_pin_configure(emul_filter, 0, GPIO_INPUT));
}

/* The counting line is active low: its raw level is the opposite of its logical one */
static void counting_set(int level)
{
	counting_gpio_set_raw((level != 0) ? 0 : 1);
}

/* The counting line at the logical level, then pin 0 of its filter configured */
static void counting_start(int level)
{
	counting_set(level);
	zassert_ok(gpio_pin_configure(counting_filter, 0, GPIO_INPUT));
}

/* A raw read of pin 0, and the ticks that it took */
static int timed_read(const struct device *filter, int64_t *ticks)
{
	int64_t start = k_uptime_ticks();
	int ret = gpio_pin_get_raw(filter, 0);

	*ticks = k_uptime_ticks() - start;

	return ret;
}

ZTEST(pnp_debounce, test_01_read_before_configuration)
{
	gpio_port_value_t value;
	gpio_flags_t flags;

	zassert_true(device_is_ready(emul_filter), "%s not ready", emul_filter->name);
	zassert_true(device_is_ready(counting_filter), "%s not ready", counting_filter->name);

	/* Nothing has configured pin 0 of these two filters yet: their lines are not set up */
	zassert_equal(gpio_port_get_raw(emul_filter, &value), -EIO);
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), -EIO);
	zassert_equal(gpio_pin_get(counting_filter, 0), -EIO);

	/* Their start left both lines alone: neither configured, the counting one not read */
	zassert_ok(gpio_emul_flags_get(emul_port, EMUL_PIN, &flags));
	zassert_equal(flags, GPIO_DISCONNECTED, "emulated line's flags 0x%x", flags);
	zassert_equal(counting_gpio_configures(), 0U);
	zassert_equal(counting_gpio_reads(), 0U);
}

ZTEST(pnp_debounce, test_02_level_at_configuration)
{
	gpio_flags_t flags;
	int64_t ticks;

	/* The emulated controller takes a level only on an input line */
	zassert_ok(gpio_pin_configure(emul_port, EMUL_PIN, GPIO_INPUT));

	/* The line set high, then low, each time before the configuration */
	for (int level = 1; level >= 0; level--) {
		zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, level));
		zassert_ok(gpio_pin_configure(emul_filter, 0, GPIO_INPUT));

		/* An input with the line's own flags, which have no pull */
		zassert_ok(gpio_emul_flags_get(emul_port, EMUL_PIN, &flags));
		zassert_equal(flags, GPIO_INPUT, "emulated line's flags 0x%x", flags);

		/* The first sample is the accepted level: a read returns it, unconfirmed */
		zassert_equal(timed_read(emul_filter, &ticks), level, "line set to %d", level);
		zassert_true(ticks < MS_TICKS(1), "%d ticks", (int)ticks);
	}
}

ZTEST(pnp_debounce, test_03_equal_sample)
{
	for (int level = 0; level <= 1; level++) {
		uint32_t reads;
		int64_t start;

		counting_start(level);
		reads = counting_gpio_reads();
		start = k_uptime_ticks();

		for (int i = 0; i < 3; i++) {
			zassert_equal(gpio_pin_get_raw(counting_filter, 0), level);
		}

		/* One sample of the line per call, and no sleep */
		zassert_equal(counting_gpio_reads() - reads, 3U, "%u samples",
			      counting_gpio_reads() - reads);
		zassert_true((k_uptime_ticks() - start) < MS_TICKS(1));
	}
}

/*
 * A filter that takes one sample returns the glitch's level. One that sleeps the debounce time
 * before it samples, or that compares only a first and a last sample, returns the accepted level
 * but only after the debounce time.
 */
ZTEST(pnp_debounce, test_04_glitch)
{
	for (int level = 0; level <= 1; level++) {
		int64_t start;
		int64_t ticks;
		int ret;

		emul_start(level);

		/* The other level, back after GLITCH_MS: the timer sets it while the read waits */
		start = k_uptime_ticks();
		zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, 1 - level));
		line_after(level, GLITCH_MS);
		ret = gpio_pin_get_raw(emul_filter, 0);
		ticks = k_uptime_ticks() - start;
		k_timer_stop(&line_timer);

		zassert_equal(ret, level, "the glitch from %d was taken as a change", level);
		/* Once the line is back, within a few samples: well before the debounce time */
		zassert_true(ticks >= MS_TICKS(GLITCH_MS), "%d ticks", (int)ticks);
		zassert_true(ticks <= MS_TICKS(GLITCH_MS + LATE_MS), "%d ticks", (int)ticks);

		/* The level stayed: the next read returns it at once */
		zassert_equal(timed_read(emul_filter, &ticks), level);
		zassert_true(ticks < MS_TICKS(1), "%d ticks", (int)ticks);
	}
}

/*
 * A filter that takes one sample, or that sleeps once for less than the debounce time, returns
 * the new level too early; at these samples' times, so does one that counts the debounce time in
 * whole milliseconds of the uptime. One that confirms the change twice, or never, returns it too
 * late or not at all.
 */
ZTEST(pnp_debounce, test_05_held_change)
{
	emul_start(0);

	/* Up, then down: the line changes before the call and holds */
	for (int level = 1; level >= 0; level--) {
		int64_t ticks;

		zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, level));

		zassert_equal(timed_read(emul_filter, &ticks), level, "the change to %d was lost",
			      level);
		/* Not before the debounce time, and within a few samples after it */
		zassert_true(ticks >= MS_TICKS(DEBOUNCE_MS), "%d ticks", (int)ticks);
		zassert_true(ticks <= MS_TICKS(DEBOUNCE_MS + LATE_MS), "%d ticks", (int)ticks);

		/* Accepted: the next read returns it at once */
		zassert_equal(timed_read(emul_filter, &ticks), level);
		zassert_true(ticks < MS_TICKS(1), "%d ticks", (int)ticks);
	}
}

ZTEST(pnp_debounce, test_06_active_low)
{
	/* The configuration gives the line its own flags: active low */
	counting_gpio_set_raw(0);
	zassert_ok(gpio_pin_configure(counting_filter, 0, GPIO_INPUT));
	zassert_equal(counting_gpio_flags(), GPIO_INPUT | GPIO_ACTIVE_LOW, "line's flags 0x%x",
		      counting_gpio_flags());

	/* Raw low is the line's logical 1, and that is the filter's level */
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 1);
	zassert_equal(gpio_pin_get(counting_filter, 0), 1);

	/* Raw high is logical 0, after a confirmation */
	counting_gpio_set_raw(1);
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 0);
	zassert_equal(gpio_pin_get(counting_filter, 0), 0);

	/* A consumer's GPIO_ACTIVE_LOW on pin 0: the logical call inverts, the raw call does not */
	zassert_ok(gpio_pin_configure(counting_filter, 0, GPIO_INPUT | GPIO_ACTIVE_LOW));
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 0);
	zassert_equal(gpio_pin_get(counting_filter, 0), 1);

	counting_gpio_set_raw(0);
	zassert_equal(gpio_pin_get(counting_filter, 0), 0);
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 1);

	/* Pin 0 active high again, as the other cases use it */
	zassert_ok(gpio_pin_configure(counting_filter, 0, GPIO_INPUT));
}

/* What the calls made in an interrupt returned */
static struct {
	int read;
	int configure;
} in_isr;

static void isr_calls(const void *param)
{
	ARG_UNUSED(param);

	in_isr.read = gpio_pin_get_raw(counting_filter, 0);
	in_isr.configure = gpio_pin_configure(counting_filter, 0, GPIO_INPUT);
}

ZTEST(pnp_debounce, test_07_cannot_sleep)
{
	uint32_t configures;
	unsigned int key;
	uint32_t reads;
	int configure;
	int read;

	counting_start(0);
	configures = counting_gpio_configures();
	/* A change that holds */
	counting_set(1);

	/* With interrupts locked: the accepted level from one sample, and no configuration */
	reads = counting_gpio_reads();
	key = irq_lock();
	read = gpio_pin_get_raw(counting_filter, 0);
	configure = gpio_pin_configure(counting_filter, 0, GPIO_INPUT);
	irq_unlock(key);
	zassert_equal(read, 0);
	zassert_equal(configure, -EWOULDBLOCK);
	zassert_equal(counting_gpio_reads() - reads, 1U);

	/* In an interrupt: the same */
	reads = counting_gpio_reads();
	irq_offload(isr_calls, NULL);
	zassert_equal(in_isr.read, 0);
	zassert_equal(in_isr.configure, -EWOULDBLOCK);
	zassert_equal(counting_gpio_reads() - reads, 1U);

	/* The refused configurations did not reach the line */
	zassert_equal(counting_gpio_configures(), configures);

	/* A caller that can sleep confirms the change */
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 1);
}

static K_THREAD_STACK_DEFINE(second_stack, SECOND_STACK_SIZE);
static struct k_thread second_thread;

/* The second reader's result, and the uptimes at which its call began and ended */
static struct {
	int ret;
	int64_t start;
	int64_t end;
} second;

static void second_reader(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	second.start = k_uptime_ticks();
	second.ret = gpio_pin_get_raw(counting_filter, 0);
	second.end = k_uptime_ticks();
}

/*
 * A filter without the mutex confirms twice in parallel: twice the samples. One that does not
 * compare again under the mutex confirms twice in a row: the second read ends a debounce time
 * after the first.
 */
ZTEST(pnp_debounce, test_08_two_readers)
{
	uint32_t samples;
	int64_t start;
	int64_t end;
	int ret;

	counting_start(0);
	/* A change that holds */
	counting_set(1);
	samples = counting_gpio_reads();

	/* The second reader starts SECOND_START_MS into the first reader's confirmation */
	start = k_uptime_ticks();
	(void)k_thread_create(&second_thread, second_stack, K_THREAD_STACK_SIZEOF(second_stack),
			      second_reader, NULL, NULL, NULL,
			      k_thread_priority_get(k_current_get()), 0, K_MSEC(SECOND_START_MS));
	ret = gpio_pin_get_raw(counting_filter, 0);
	end = k_uptime_ticks();
	zassert_ok(k_thread_join(&second_thread, K_MSEC(2 * DEBOUNCE_MS)));
	samples = counting_gpio_reads() - samples;

	/* The first reader confirmed the change over the debounce time */
	zassert_equal(ret, 1);
	zassert_true((end - start) >= MS_TICKS(DEBOUNCE_MS), "%d ticks", (int)(end - start));

	/* The second one began inside that confirmation */
	zassert_true((second.start - start) >= MS_TICKS(SECOND_START_MS), "began after %d ticks",
		     (int)(second.start - start));
	zassert_true(second.start < end, "began %d ticks after the first ended",
		     (int)(second.start - end));

	/* It returned the level that the first one accepted, a few milliseconds after it at most */
	zassert_equal(second.ret, 1);
	zassert_true((second.end - end) <= MS_TICKS(LATE_MS), "ended %d ticks after the first",
		     (int)(second.end - end));

	/*
	 * One confirmation samples about once a millisecond for the debounce time, and the two
	 * readers add a few samples around it: well below the samples of two confirmations.
	 */
	zassert_true(samples > (DEBOUNCE_MS / 2U), "%u samples", samples);
	zassert_true(samples <= ((3U * DEBOUNCE_MS) / 2U), "%u samples", samples);
}

ZTEST(pnp_debounce, test_09_read_errors)
{
	unsigned int key;
	int64_t ticks;
	int ret;

	/* At the first sample of a call: the call returns the line's error, the next one works */
	counting_start(0);
	counting_gpio_fail_read(1U, LINE_ERROR);
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), LINE_ERROR);
	zassert_equal(timed_read(counting_filter, &ticks), 0);
	zassert_true(ticks < MS_TICKS(1), "%d ticks", (int)ticks);

	/* During a confirmation: a change that holds, and the line fails at the fifth sample */
	counting_set(1);
	counting_gpio_fail_read(5U, LINE_ERROR);
	zassert_equal(timed_read(counting_filter, &ticks), LINE_ERROR);
	zassert_true(ticks < MS_TICKS(DEBOUNCE_MS), "%d ticks", (int)ticks);

	/* The accepted level stayed: a caller that cannot sleep gets it */
	key = irq_lock();
	ret = gpio_pin_get_raw(counting_filter, 0);
	irq_unlock(key);
	zassert_equal(ret, 0);

	/* The next call works: it confirms the change over a debounce time of its own */
	zassert_equal(timed_read(counting_filter, &ticks), 1);
	zassert_true(ticks >= MS_TICKS(DEBOUNCE_MS), "%d ticks", (int)ticks);

	/* At the configuration's sample: the configuration fails, and pin 0 is not set up */
	counting_gpio_fail_read(1U, LINE_ERROR);
	zassert_equal(gpio_pin_configure(counting_filter, 0, GPIO_INPUT), LINE_ERROR);
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), -EIO);

	/* Until a configuration succeeds */
	zassert_ok(gpio_pin_configure(counting_filter, 0, GPIO_INPUT));
	zassert_equal(gpio_pin_get_raw(counting_filter, 0), 1);
}

/*
 * What a filter refuses from any caller: a pin that its port lacks, and any flags but GPIO_INPUT,
 * with or without GPIO_ACTIVE_LOW.
 */
static void refuse_configurations(const struct device *filter)
{
	/* A pull, an output, an open drain, disconnected */
	static const gpio_flags_t refused[] = {
		GPIO_INPUT | GPIO_PULL_UP, GPIO_INPUT | GPIO_PULL_DOWN,   GPIO_OUTPUT_LOW,
		GPIO_OUTPUT_HIGH,          GPIO_OUTPUT | GPIO_OPEN_DRAIN, GPIO_DISCONNECTED,
	};

	/* The pin through the driver: the GPIO layer asserts the pin itself */
	zassert_equal(DEVICE_API_GET(gpio, filter)->pin_configure(filter, 1, GPIO_INPUT), -EINVAL);

	ARRAY_FOR_EACH(refused, i) {
		zassert_equal(gpio_pin_configure(filter, 0, refused[i]), -ENOTSUP, "flags 0x%x",
			      refused[i]);
	}
}

ZTEST(pnp_debounce, test_10_refusals)
{
	uint32_t configures;
	gpio_flags_t flags;
	unsigned int key;
	uint32_t reads;
	int ret;

	/*
	 * The emulated line accepted at 1, then set to 0: a refused configuration that still set
	 * the line up and sampled it would make 0 the accepted level.
	 */
	emul_start(1);
	zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, 0));
	refuse_configurations(emul_filter);

	/* The accepted level stayed: a caller that cannot sleep gets it, unconfirmed */
	key = irq_lock();
	ret = gpio_pin_get_raw(emul_filter, 0);
	irq_unlock(key);
	zassert_equal(ret, 1, "a refused configuration took the line's level");

	/* The line back at the accepted level, still an input with its own flags */
	zassert_ok(gpio_emul_input_set(emul_port, EMUL_PIN, 1));
	zassert_ok(gpio_emul_flags_get(emul_port, EMUL_PIN, &flags));
	zassert_equal(flags, GPIO_INPUT, "emulated line's flags 0x%x", flags);
	zassert_equal(gpio_pin_get_raw(emul_filter, 0), 1);

	/* The counting line counts what reaches it: the refused configurations reach nothing */
	counting_start(1);
	configures = counting_gpio_configures();
	reads = counting_gpio_reads();
	refuse_configurations(counting_filter);
	zassert_equal(counting_gpio_configures() - configures, 0U, "%u configurations of the line",
		      counting_gpio_configures() - configures);
	zassert_equal(counting_gpio_reads() - reads, 0U, "%u samples of the line",
		      counting_gpio_reads() - reads);

	/* No output */
	zassert_equal(gpio_port_set_masked_raw(emul_filter, BIT(0), BIT(0)), -ENOTSUP);
	zassert_equal(gpio_port_set_bits_raw(emul_filter, BIT(0)), -ENOTSUP);
	zassert_equal(gpio_port_clear_bits_raw(emul_filter, BIT(0)), -ENOTSUP);
	zassert_equal(gpio_port_toggle_bits(emul_filter, BIT(0)), -ENOTSUP);

	/* And no interrupt */
	zassert_equal(gpio_pin_interrupt_configure(emul_filter, 0, GPIO_INT_EDGE_BOTH), -ENOSYS);
}

/*
 * The SD host's default start priority, the default of CONFIG_SDHC_INIT_PRIORITY in Zephyr's
 * drivers/sdhc/Kconfig. The suite does not enable the SD host, so the number is written here.
 */
#define HOST_INIT_PRIORITY 85
BUILD_ASSERT(HOST_INIT_PRIORITY > CONFIG_GPIO_INIT_PRIORITY,
	     "the start function runs after the GPIO ports, among them the filters");

/* Whether the start function could sleep, and what its calls returned */
static struct {
	bool can_yield;
	int line;
	int configure;
	int read;
} at_start;

/*
 * At the SD host's level and priority, where the host configures its card detect: the line set
 * high, then pin 0 of its filter configured and read through the GPIO API, as a reader that does
 * both in its own start function would.
 */
static int start_calls(void)
{
	at_start.can_yield = k_can_yield();

	/* The emulated controller takes a level only on an input line */
	at_start.line = gpio_pin_configure(start_port, START_PIN, GPIO_INPUT);
	if (at_start.line == 0) {
		at_start.line = gpio_emul_input_set(start_port, START_PIN, 1);
	}

	at_start.configure = gpio_pin_configure(start_filter, 0, GPIO_INPUT);
	at_start.read = gpio_pin_get(start_filter, 0);

	return 0;
}

SYS_INIT(start_calls, POST_KERNEL, HOST_INIT_PRIORITY);

/*
 * A reader that configures pin 0 and reads it in its own start function, at the SD host's level
 * and priority, is served: it can sleep there, the configuration succeeds and the read returns the
 * line's level. The case shows this in emulation, on Arm Cortex-M, the architecture family of the
 * PlugnPwn board, and not on the board itself.
 */
ZTEST(pnp_debounce, test_11_start_level)
{
	zassert_true(at_start.can_yield, "the start function could not sleep");
	zassert_ok(at_start.line, "the line was not set: %d", at_start.line);
	zassert_ok(at_start.configure, "the configuration returned %d", at_start.configure);
	zassert_equal(at_start.read, 1, "the read returned %d", at_start.read);
}

ZTEST_SUITE(pnp_debounce, NULL, NULL, NULL, NULL, NULL);
