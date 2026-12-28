/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The two rules of the button press test image that need no chip. The cases state each rule in
 * their own terms, by literal values: which counts make the test a failure, and what the LED
 * shows for every combination of the three facts that decide it.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "verdict.h"

/* One combination of whether the test has failed and the button is pressed, and the LED for it. */
struct led_case {
	bool failed;
	bool pressed;
	bool red;
	bool green;
};

/* Two colours: green alone while the button is pressed, until the test fails; then red alone. */
static const struct led_case two_colours[] = {
	{.failed = false, .pressed = false, .red = false, .green = false},
	{.failed = false, .pressed = true, .red = false, .green = true},
	{.failed = true, .pressed = false, .red = true, .green = false},
	{.failed = true, .pressed = true, .red = true, .green = false},
};

/* One LED: the red member while the button is pressed, failed or not; the green member never. */
static const struct led_case one_led[] = {
	{.failed = false, .pressed = false, .red = false, .green = false},
	{.failed = false, .pressed = true, .red = true, .green = false},
	{.failed = true, .pressed = false, .red = false, .green = false},
	{.failed = true, .pressed = true, .red = true, .green = false},
};

/* Both values of each fact. */
static const bool values[] = {false, true};

static void check_led(bool two, const struct led_case *c)
{
	struct led_lit lit = verdict_led(two, c->failed, c->pressed);

	zassert_equal(lit.red, c->red, "two colours %d failed %d pressed %d: red %d, the rule's %d",
		      two, c->failed, c->pressed, lit.red, c->red);
	zassert_equal(lit.green, c->green,
		      "two colours %d failed %d pressed %d: green %d, the rule's %d", two,
		      c->failed, c->pressed, lit.green, c->green);
}

ZTEST(button_verdict, test_failed_without_counts_is_false)
{
	zassert_false(verdict_failed(0U, 0U), "no failed pass and no lost event");
}

ZTEST(button_verdict, test_failed_with_a_count_is_true)
{
	zassert_true(verdict_failed(1U, 0U), "a failed pass");
	zassert_true(verdict_failed(0U, 1U), "a lost event");
	zassert_true(verdict_failed(1U, 1U), "a failed pass and a lost event");
	zassert_true(verdict_failed(UINT32_MAX, 0U), "the most failed passes");
	zassert_true(verdict_failed(0U, UINT32_MAX), "the most lost events");
}

ZTEST(button_verdict, test_led_with_two_colours_follows_rule)
{
	ARRAY_FOR_EACH(two_colours, i) {
		check_led(true, &two_colours[i]);
	}
}

ZTEST(button_verdict, test_led_with_one_led_follows_button)
{
	ARRAY_FOR_EACH(one_led, i) {
		check_led(false, &one_led[i]);
	}
}

ZTEST(button_verdict, test_led_never_lights_both)
{
	ARRAY_FOR_EACH(values, t) {
		ARRAY_FOR_EACH(values, f) {
			ARRAY_FOR_EACH(values, p) {
				struct led_lit lit = verdict_led(values[t], values[f], values[p]);

				zassert_false(lit.red && lit.green,
					      "two colours %d failed %d pressed %d: both lit",
					      values[t], values[f], values[p]);
			}
		}
	}
}

ZTEST_SUITE(button_verdict, NULL, NULL, NULL, NULL, NULL);
