/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The output over the LED API, on two GPIO LEDs of an emulated GPIO
 * controller: the levels of the pins show what the output did. A failed
 * call runs on an LED device of the test whose off call fails on demand.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/led.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <plugnpwn/status_led.h>

#define RED_NODE   DT_NODELABEL(test_led_red)
#define GREEN_NODE DT_NODELABEL(test_led_green)

static const struct gpio_dt_spec red_pin = GPIO_DT_SPEC_GET(RED_NODE, gpios);
static const struct gpio_dt_spec green_pin = GPIO_DT_SPEC_GET(GREEN_NODE, gpios);

static struct pnp_status_led_leds leds = {
	.red = LED_DT_SPEC_GET(RED_NODE),
	.green = LED_DT_SPEC_GET(GREEN_NODE),
};

/* A device whose initialisation fails, for an LED that is not ready. */
static int broken_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -EIO;
}

DEVICE_DEFINE(broken_led, "broken_led", broken_init, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

/* The two halves as LEDs 0 and 1 of a device whose off call fails on demand. */
#define FAULTY_RED   0U
#define FAULTY_GREEN 1U
#define FAULTY_LEDS  2U

struct faulty_leds {
	/* The LEDs that are lit. */
	bool lit[FAULTY_LEDS];
	/* The LEDs whose off call fails and leaves them as they are. */
	bool off_fails[FAULTY_LEDS];
	/* Per LED, the number of its next off calls that fail in the same way. */
	unsigned int off_failures[FAULTY_LEDS];
	/* Number of calls that left both LEDs lit. */
	unsigned int both_lit;
};

static struct faulty_leds faulty;

static int faulty_on(const struct device *dev, uint32_t led)
{
	ARG_UNUSED(dev);

	if (led >= FAULTY_LEDS) {
		return -EINVAL;
	}

	faulty.lit[led] = true;
	if (faulty.lit[FAULTY_RED] && faulty.lit[FAULTY_GREEN]) {
		faulty.both_lit++;
	}

	return 0;
}

static int faulty_off(const struct device *dev, uint32_t led)
{
	ARG_UNUSED(dev);

	if (led >= FAULTY_LEDS) {
		return -EINVAL;
	}

	if (faulty.off_fails[led]) {
		return -EIO;
	}

	if (faulty.off_failures[led] > 0U) {
		faulty.off_failures[led]--;
		return -EIO;
	}

	faulty.lit[led] = false;

	return 0;
}

static DEVICE_API(led, faulty_api) = {
	.on = faulty_on,
	.off = faulty_off,
};

DEVICE_DEFINE(faulty_led, "faulty_led", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &faulty_api);

static struct pnp_status_led_leds faulty_halves = {
	.red = {.dev = DEVICE_GET(faulty_led), .index = FAULTY_RED},
	.green = {.dev = DEVICE_GET(faulty_led), .index = FAULTY_GREEN},
};

/* Prepares an LED on the faulty device, with no call failing, and lights its red half. */
static void faulty_red_lit(struct pnp_status_led *led)
{
	struct pnp_status_led_output output;

	faulty = (struct faulty_leds){0};
	zassert_ok(pnp_status_led_leds_output(&faulty_halves, &output));
	zassert_ok(pnp_status_led_init(led, NULL, 0, &output));

	pnp_status_led_user(led, PNP_STATUS_LED_RED);
	pnp_status_led_refresh(led, 0);
	zassert_true(faulty.lit[FAULTY_RED], "red not lit");
}

static void expect_pins(int red, int green)
{
	zassert_equal(gpio_emul_output_get_dt(&red_pin), red, "red pin");
	zassert_equal(gpio_emul_output_get_dt(&green_pin), green, "green pin");
}

ZTEST(status_led_leds, test_leds_follow_the_colour)
{
	static struct pnp_status_led led;
	struct pnp_status_led_output output;

	zassert_ok(pnp_status_led_leds_output(&leds, &output));

	/* Both lit beforehand: init darkens them. */
	zassert_ok(led_on_dt(&leds.red));
	zassert_ok(led_on_dt(&leds.green));
	expect_pins(1, 1);
	zassert_ok(pnp_status_led_init(&led, NULL, 0, &output));
	expect_pins(0, 0);

	pnp_status_led_user(&led, PNP_STATUS_LED_RED);
	pnp_status_led_refresh(&led, 0);
	expect_pins(1, 0);

	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(&led, 10);
	expect_pins(0, 1);

	pnp_status_led_off(&led);
	pnp_status_led_refresh(&led, 20);
	expect_pins(0, 0);
}

ZTEST(status_led_leds, test_failed_darkening_keeps_the_new_half_dark)
{
	static struct pnp_status_led led;

	faulty_red_lit(&led);

	/* Red can no longer be darkened when the colour turns green. */
	faulty.off_fails[FAULTY_RED] = true;
	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(&led, 10);

	zassert_false(faulty.lit[FAULTY_GREEN], "green lit while red could not be darkened");
	zassert_equal(faulty.both_lit, 0U, "both halves lit by %u calls", faulty.both_lit);
}

ZTEST(status_led_leds, test_one_failed_darkening_still_lights_the_new_half)
{
	static struct pnp_status_led led;

	faulty_red_lit(&led);

	/* The renderer's darkening of red fails; the one before green lights does not. */
	faulty.off_failures[FAULTY_RED] = 1U;
	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(&led, 10);

	zassert_equal(faulty.off_failures[FAULTY_RED], 0U, "no darkening of red failed");
	zassert_false(faulty.lit[FAULTY_RED], "red still lit");
	zassert_true(faulty.lit[FAULTY_GREEN], "green not lit");
	zassert_equal(faulty.both_lit, 0U, "both halves lit by %u calls", faulty.both_lit);
}

ZTEST(status_led_leds, test_refused_change_ends_when_a_half_lights)
{
	static struct pnp_status_led led;

	faulty_red_lit(&led);

	faulty.off_fails[FAULTY_RED] = true;
	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(&led, 10);
	zassert_true(faulty.lit[FAULTY_RED], "red darkened");
	zassert_false(faulty.lit[FAULTY_GREEN], "green lit while red could not be darkened");

	/*
	 * Red works again. The renderer takes green for shown, so the change
	 * to off darkens green only; the next change that lights a half
	 * darkens the other one first.
	 */
	faulty.off_fails[FAULTY_RED] = false;
	pnp_status_led_user(&led, PNP_STATUS_LED_OFF);
	pnp_status_led_refresh(&led, 20);
	pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(&led, 30);

	zassert_false(faulty.lit[FAULTY_RED], "red still lit");
	zassert_true(faulty.lit[FAULTY_GREEN], "green not lit");
	zassert_equal(faulty.both_lit, 0U, "both halves lit by %u calls", faulty.both_lit);
}

ZTEST(status_led_leds, test_output_needs_ready_leds)
{
	static struct pnp_status_led_leds broken = {
		.red = {.dev = DEVICE_GET(broken_led), .index = 0},
		.green = LED_DT_SPEC_GET(GREEN_NODE),
	};
	struct pnp_status_led_output output = {0};

	zassert_false(device_is_ready(DEVICE_GET(broken_led)));
	zassert_equal(pnp_status_led_leds_output(&broken, &output), -ENODEV);
	zassert_is_null(output.set, "a failed call wrote the output");
}

ZTEST(status_led_leds, test_output_rejects_null)
{
	struct pnp_status_led_output output;

	zassert_equal(pnp_status_led_leds_output(NULL, &output), -EINVAL);
	zassert_equal(pnp_status_led_leds_output(&leds, NULL), -EINVAL);
}

ZTEST_SUITE(status_led_leds, NULL, NULL, NULL, NULL, NULL);
