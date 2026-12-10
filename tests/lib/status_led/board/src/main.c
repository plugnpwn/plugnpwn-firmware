/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The status LED on the board, through the output over the LED API: the red
 * half is the LED of the alias pwm-led0, the green half that of pwm-led1.
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/status_led.h>

static struct pnp_status_led_leds leds = {
	.red = LED_DT_SPEC_GET(DT_ALIAS(pwm_led0)),
	.green = LED_DT_SPEC_GET(DT_ALIAS(pwm_led1)),
};

static const struct pnp_status_led_category categories[] = {
	{.colour = PNP_STATUS_LED_RED, .period_ms = 500U, .gate = 0},
	{.colour = PNP_STATUS_LED_GREEN, .gate = PNP_STATUS_LED_NO_GATE, .min_ms = 1000U},
};

ZTEST(status_led_board, test_board_led_shows_the_inputs)
{
	/* No other test initialises it: its timer runs on to the end of the run. */
	static struct pnp_status_led led;
	struct pnp_status_led_output output;

	zassert_ok(pnp_status_led_leds_output(&leds, &output));
	zassert_ok(pnp_status_led_init(&led, categories, ARRAY_SIZE(categories), &output));
	zassert_ok(pnp_status_led_start(&led, K_MSEC(20)));

	/* Green from the user, then a red blink over it, then dark. */
	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	k_msleep(1000);
	pnp_status_led_activate(&led, 0, k_uptime_get());
	k_msleep(2000);
	pnp_status_led_deactivate(&led, 0, k_uptime_get());
	pnp_status_led_off(&led);
	k_msleep(100);

	zassert_equal(pnp_status_led_colour_at(&led, k_uptime_get()), PNP_STATUS_LED_OFF);
}

ZTEST_SUITE(status_led_board, NULL, NULL, NULL, NULL, NULL);
