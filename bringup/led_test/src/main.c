/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Lights each half of the two-colour LED alone, red then green, at full duty
 * and then at one tenth of the period, so that a swapped pin, a wrong colour
 * or a part placed the wrong way round shows at once.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/app_version.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* The red half of the LED; on a board with one LED, that LED. */
#define RED_NODE   DT_ALIAS(pwm_led0)
/* The green half of the LED. */
#define GREEN_NODE DT_ALIAS(pwm_led1)

/*
 * A board with one LED has no pwm-led1 alias: the image then blinks the LED of
 * pwm-led0 alone. Devicetree decides this at build time.
 */
#define HAS_GREEN DT_HAS_ALIAS(pwm_led1)

/* An LED can be driven when its node has "pwms" and its PWM controller is enabled. */
#define PWM_LED_USABLE(node_id)                                                                    \
	UTIL_AND(DT_NODE_HAS_PROP(node_id, pwms), DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(node_id)))

#if !PWM_LED_USABLE(RED_NODE)
#error "pwm-led0 must name a PWM LED whose controller is enabled"
#endif

#if HAS_GREEN && !PWM_LED_USABLE(GREEN_NODE)
#error "pwm-led1 must name a PWM LED whose controller is enabled"
#endif

/* APP_BUILD_VERSION is a bare token: the line prints it as text. */
#define BUILD_TEXT STRINGIFY(APP_BUILD_VERSION)

#define LED_ON_MS  1000
#define LED_OFF_MS 500

/* What a step lights: one half, or neither. */
enum lit {
	LIT_NONE,
	LIT_RED,
	LIT_GREEN,
};

static const struct pwm_dt_spec red = PWM_DT_SPEC_GET(RED_NODE);
/* All zero on a board with one LED, where HAS_GREEN keeps every use away from it. */
static const struct pwm_dt_spec green = PWM_DT_SPEC_GET_OR(GREEN_NODE, {0});

static const char *on_off(bool on)
{
	return on ? "on" : "off";
}

/* Sets one half to a duty in percent of its period; 0 switches it off. */
static int led_set(const struct pwm_dt_spec *led, const char *alias, uint32_t duty)
{
	uint32_t pulse = (uint32_t)(((uint64_t)led->period * duty) / 100U);
	int ret;

	ret = pwm_set_pulse_dt(led, pulse);
	if (ret < 0) {
		printk("led_test: led_error=%d alias=%s\n", ret, alias);
	}

	return ret;
}

static void print_step(enum lit lit, uint32_t duty)
{
	if (HAS_GREEN) {
		printk("led_test: red=%s green=%s duty=%u\n", on_off(lit == LIT_RED),
		       on_off(lit == LIT_GREEN), duty);
	} else {
		printk("led_test: led=%s duty=%u\n", on_off(lit == LIT_RED), duty);
	}
}

/*
 * Shows one step for the given time. Both halves are switched off before one
 * is switched on, so the two are never lit at once.
 */
static int step(enum lit lit, uint32_t duty, int32_t ms)
{
	int ret;

	ret = led_set(&red, "pwm-led0", 0U);
	if ((ret == 0) && HAS_GREEN) {
		ret = led_set(&green, "pwm-led1", 0U);
	}

	if ((ret == 0) && (lit == LIT_RED)) {
		ret = led_set(&red, "pwm-led0", duty);
	}

	if ((ret == 0) && HAS_GREEN && (lit == LIT_GREEN)) {
		ret = led_set(&green, "pwm-led1", duty);
	}

	if (ret == 0) {
		print_step(lit, duty);
		k_msleep(ms);
	}

	return ret;
}

/* One pass at one duty: red, off, green, off; on a board with one LED: on, off. */
static int run_pass(uint32_t duty)
{
	int ret;

	ret = step(LIT_RED, duty, LED_ON_MS);
	if (ret == 0) {
		ret = step(LIT_NONE, duty, LED_OFF_MS);
	}

	if ((ret == 0) && HAS_GREEN) {
		ret = step(LIT_GREEN, duty, LED_ON_MS);
	}

	if ((ret == 0) && HAS_GREEN) {
		ret = step(LIT_NONE, duty, LED_OFF_MS);
	}

	return ret;
}

int main(void)
{
	/* Full duty, then one tenth of the period: the dimmer pass shows the PWM path at work. */
	static const uint32_t duty_pct[] = {100U, 10U};
	size_t pass = 0U;
	int ret = 0;

	printk("led_test: build=%s leds=%d\n", BUILD_TEXT, HAS_GREEN ? 2 : 1);

	if (!pwm_is_ready_dt(&red)) {
		printk("led_test: led_error=%d alias=pwm-led0\n", -ENODEV);
		return 0;
	}

	if (HAS_GREEN && !pwm_is_ready_dt(&green)) {
		printk("led_test: led_error=%d alias=pwm-led1\n", -ENODEV);
		return 0;
	}

	/* A failed write is already printed: the loop stops there. */
	while (ret == 0) {
		ret = run_pass(duty_pct[pass]);
		pass = (pass + 1U) % ARRAY_SIZE(duty_pct);
	}

	return 0;
}
