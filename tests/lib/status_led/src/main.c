/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The renderer of the status LED on a fake clock and a fake output: the
 * tests pass every time in, and the output records its calls and fails the
 * test the moment both halves are lit.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/status_led.h>

#include "fake_output.h"

BUILD_ASSERT(PNP_STATUS_LED_MAX_CATEGORIES == CONFIG_PNP_STATUS_LED_MAX_CATEGORIES,
	     "the library does not take the option of the build");

/* Steps of the pseudo-random sequence. */
#define RANDOM_STEPS 20000

struct status_led_fixture {
	struct pnp_status_led led;
	struct fake_output fake;
};

static void *status_led_setup(void)
{
	static struct status_led_fixture fixture;

	return &fixture;
}

static void status_led_before(void *f)
{
	struct status_led_fixture *fixture = f;

	fake_output_init(&fixture->fake, true);
}

ZTEST_SUITE(status_led, NULL, status_led_setup, status_led_before, NULL, NULL);

/* Prepares the LED with a table; the record of the output starts after the calls of init. */
static void led_setup(struct status_led_fixture *fixture,
		      const struct pnp_status_led_category *table, size_t count)
{
	struct pnp_status_led_output output = fake_output_get(&fixture->fake);

	zassert_ok(pnp_status_led_init(&fixture->led, table, count, &output));
	fake_output_clear(&fixture->fake);
}

/* Refreshes at a time and returns the colour that the output then shows. */
static enum pnp_status_led_colour refresh_shows(struct status_led_fixture *fixture, int64_t now_ms)
{
	pnp_status_led_refresh(&fixture->led, now_ms);

	return fake_output_colour(&fixture->fake);
}

/* The colour of a blink pattern: colour while less than half the period has passed, else alt. */
static enum pnp_status_led_colour blink_colour(enum pnp_status_led_colour colour,
					       enum pnp_status_led_colour alt, int period_ms,
					       int elapsed_ms)
{
	return (2 * (elapsed_ms % period_ms) < period_ms) ? colour : alt;
}

/* Checks the calls since the last clear, then clears the record. */
static void expect_calls(struct fake_output *fake, const struct fake_call *expected, size_t count)
{
	zassert_equal(fake->count, count, "%zu calls, expected %zu", fake->count, count);

	for (size_t i = 0; i < count; i++) {
		zassert_equal(fake->calls[i].colour, expected[i].colour, "colour of call %zu", i);
		zassert_equal(fake->calls[i].on, expected[i].on, "state of call %zu", i);
	}

	fake_output_clear(fake);
}

ZTEST_F(status_led, test_init_darkens_both_halves)
{
	struct pnp_status_led_output output = fake_output_get(&fixture->fake);
	const struct fake_call *calls = fixture->fake.calls;

	zassert_ok(pnp_status_led_init(&fixture->led, NULL, 0, &output));

	zassert_equal(fixture->fake.count, 2, "init made %zu calls", fixture->fake.count);
	zassert_false(calls[0].on);
	zassert_false(calls[1].on);
	zassert_not_equal(calls[0].colour, calls[1].colour, "init darkened one half twice");
	zassert_equal(pnp_status_led_colour_at(&fixture->led, 0), PNP_STATUS_LED_OFF);
}

ZTEST_F(status_led, test_init_rejects_invalid_arguments)
{
	static const struct pnp_status_led_category valid = {
		.colour = PNP_STATUS_LED_RED,
		.gate = PNP_STATUS_LED_NO_GATE,
	};
	static const struct pnp_status_led_category invalid[] = {
		/* A category lights a half. */
		{.colour = PNP_STATUS_LED_OFF, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = (enum pnp_status_led_colour)3, .gate = PNP_STATUS_LED_NO_GATE},
		/* Its gate is 0 to 7, or none. */
		{.colour = PNP_STATUS_LED_GREEN, .gate = PNP_STATUS_LED_GATES},
		{.colour = PNP_STATUS_LED_GREEN, .gate = -2},
	};
	static const struct pnp_status_led_category late[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = 7},
		{.colour = PNP_STATUS_LED_GREEN, .gate = 8},
	};
	struct pnp_status_led_output output = fake_output_get(&fixture->fake);
	const struct pnp_status_led_output no_set = {.set = NULL, .ctx = &fixture->fake};
	struct pnp_status_led *led = &fixture->led;

	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		zassert_equal(pnp_status_led_init(led, &invalid[i], 1, &output), -EINVAL,
			      "category %zu", i);
	}

	/* Every category of the table is checked, not only the first. */
	zassert_equal(pnp_status_led_init(led, late, ARRAY_SIZE(late), &output), -EINVAL);

	zassert_equal(pnp_status_led_init(NULL, &valid, 1, &output), -EINVAL);
	zassert_equal(pnp_status_led_init(led, &valid, 1, NULL), -EINVAL);
	zassert_equal(pnp_status_led_init(led, &valid, 1, &no_set), -EINVAL);
	zassert_equal(pnp_status_led_init(led, NULL, 1, &output), -EINVAL);

	zassert_equal(fixture->fake.count, 0, "a rejected init called the output");
}

ZTEST_F(status_led, test_init_takes_the_most_categories)
{
	static struct pnp_status_led_category table[PNP_STATUS_LED_MAX_CATEGORIES + 1];
	struct pnp_status_led_output output = fake_output_get(&fixture->fake);
	struct pnp_status_led *led = &fixture->led;
	const size_t last = PNP_STATUS_LED_MAX_CATEGORIES - 1;

	for (size_t i = 0; i < ARRAY_SIZE(table); i++) {
		table[i] = (struct pnp_status_led_category){
			.colour = (i == last) ? PNP_STATUS_LED_RED : PNP_STATUS_LED_GREEN,
			.gate = PNP_STATUS_LED_NO_GATE,
		};
	}

	zassert_equal(pnp_status_led_init(led, table, ARRAY_SIZE(table), &output), -EINVAL);
	zassert_ok(pnp_status_led_init(led, table, PNP_STATUS_LED_MAX_CATEGORIES, &output));

	/* The last category works like any other, below the first. */
	pnp_status_led_activate(led, last, 0);
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_RED);
	if (last > 0U) {
		pnp_status_led_activate(led, 0, 0);
		zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_GREEN);
	}

	/* No category at all: the user colour alone. */
	zassert_ok(pnp_status_led_init(led, NULL, 0, &output));
	pnp_status_led_activate(led, 0, 0);
	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_GREEN);
}

/* 1. The user colour alone: off, red, green. */
ZTEST_F(status_led, test_user_colour_shows_alone)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
	};
	static const enum pnp_status_led_colour colours[] = {
		PNP_STATUS_LED_RED,
		PNP_STATUS_LED_GREEN,
		PNP_STATUS_LED_OFF,
		PNP_STATUS_LED_GREEN,
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_OFF);
	zassert_equal(refresh_shows(fixture, 0), PNP_STATUS_LED_OFF);

	for (size_t i = 0; i < ARRAY_SIZE(colours); i++) {
		int64_t now = (int64_t)(i + 1U) * 10;

		pnp_status_led_user(led, colours[i]);
		zassert_equal(pnp_status_led_colour_at(led, now), colours[i], "colour %zu", i);
		zassert_equal(refresh_shows(fixture, now), colours[i], "colour %zu", i);
	}
}

/* 2. One solid category over the user colour; after its deactivation, the user colour again. */
ZTEST_F(status_led, test_solid_category_covers_the_user_colour)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);
	zassert_equal(refresh_shows(fixture, 100), PNP_STATUS_LED_GREEN);

	pnp_status_led_activate(led, 0, 200);
	zassert_equal(pnp_status_led_colour_at(led, 200), PNP_STATUS_LED_RED);
	zassert_equal(refresh_shows(fixture, 200), PNP_STATUS_LED_RED);
	/* Solid: the same colour long after. */
	zassert_equal(refresh_shows(fixture, 100000), PNP_STATUS_LED_RED);

	pnp_status_led_deactivate(led, 0, 100010);
	zassert_equal(pnp_status_led_colour_at(led, 100010), PNP_STATUS_LED_GREEN);
	zassert_equal(refresh_shows(fixture, 100010), PNP_STATUS_LED_GREEN);
}

/* 3. Blinking: on at the activation, off at half the period, on at the period. */
ZTEST_F(status_led, test_blink_follows_its_period)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_GREEN, .period_ms = 200U, .gate = PNP_STATUS_LED_NO_GATE},
	};
	static const struct pnp_status_led_category odd[] = {
		{.colour = PNP_STATUS_LED_RED, .period_ms = 5U, .gate = PNP_STATUS_LED_NO_GATE},
	};
	struct pnp_status_led *led = &fixture->led;
	const int64_t start = 1000;
	const int period = 200;

	led_setup(fixture, table, ARRAY_SIZE(table));
	/* The dark half is dark, not the user colour. */
	pnp_status_led_user(led, PNP_STATUS_LED_RED);
	pnp_status_led_activate(led, 0, start);

	zassert_equal(pnp_status_led_colour_at(led, start), PNP_STATUS_LED_GREEN,
		      "dark at the activation");
	zassert_equal(pnp_status_led_colour_at(led, start + period / 2 - 1), PNP_STATUS_LED_GREEN);
	zassert_equal(pnp_status_led_colour_at(led, start + period / 2), PNP_STATUS_LED_OFF,
		      "lit at half the period");
	zassert_equal(pnp_status_led_colour_at(led, start + period - 1), PNP_STATUS_LED_OFF);
	zassert_equal(pnp_status_led_colour_at(led, start + period), PNP_STATUS_LED_GREEN,
		      "dark at the period");

	/* Five periods at 1 ms steps, without touching the output. */
	for (int t = 0; t < 5 * period; t++) {
		zassert_equal(pnp_status_led_colour_at(led, start + t),
			      blink_colour(PNP_STATUS_LED_GREEN, PNP_STATUS_LED_OFF, period, t),
			      "at %d ms", t);
	}
	zassert_equal(fixture->fake.count, 0, "colour_at() called the output");

	/* The same five periods through refresh() at 20 ms steps. */
	for (int t = 0; t < 5 * period; t += 20) {
		zassert_equal(refresh_shows(fixture, start + t),
			      blink_colour(PNP_STATUS_LED_GREEN, PNP_STATUS_LED_OFF, period, t),
			      "at %d ms", t);
	}
	/* The output is called at each change only: on and off, five times each. */
	zassert_equal(fixture->fake.count, 10, "%zu calls", fixture->fake.count);

	/* An odd period: lit for the three milliseconds that start before its half. */
	led_setup(fixture, odd, ARRAY_SIZE(odd));
	pnp_status_led_activate(led, 0, start);
	for (int t = 0; t < 3 * 5; t++) {
		bool lit = (t % 5) < 3;

		zassert_equal(pnp_status_led_colour_at(led, start + t),
			      lit ? PNP_STATUS_LED_RED : PNP_STATUS_LED_OFF, "at %d ms", t);
	}
}

/* 4. Rank: a higher category shows over a lower one, which shows again when it ends. */
ZTEST_F(status_led, test_rank_decides_between_categories)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .period_ms = 100U, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = PNP_STATUS_LED_GREEN, .gate = PNP_STATUS_LED_NO_GATE},
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));

	pnp_status_led_activate(led, 1, 0);
	zassert_equal(refresh_shows(fixture, 0), PNP_STATUS_LED_GREEN);

	/* The higher category shows over the lower one, its dark half included. */
	pnp_status_led_activate(led, 0, 1000);
	zassert_equal(refresh_shows(fixture, 1000), PNP_STATUS_LED_RED);
	zassert_equal(refresh_shows(fixture, 1050), PNP_STATUS_LED_OFF);
	zassert_equal(refresh_shows(fixture, 1100), PNP_STATUS_LED_RED);

	/* The lower one shows again when the higher one ends. */
	pnp_status_led_deactivate(led, 0, 1120);
	zassert_equal(refresh_shows(fixture, 1120), PNP_STATUS_LED_GREEN);

	pnp_status_led_deactivate(led, 1, 1200);
	zassert_equal(refresh_shows(fixture, 1200), PNP_STATUS_LED_OFF);

	/* The order of the activations does not matter. */
	pnp_status_led_activate(led, 0, 1300);
	pnp_status_led_activate(led, 1, 1310);
	zassert_equal(refresh_shows(fixture, 1310), PNP_STATUS_LED_RED);
	pnp_status_led_deactivate(led, 1, 1320);
	zassert_equal(refresh_shows(fixture, 1320), PNP_STATUS_LED_RED);
}

/* 5. Gates: a hidden category gives way to the next; an ungated one ignores the gates. */
ZTEST_F(status_led, test_gate_hides_its_categories)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = 3},
		{.colour = PNP_STATUS_LED_GREEN, .gate = PNP_STATUS_LED_NO_GATE},
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_activate(led, 0, 0);
	pnp_status_led_activate(led, 1, 0);
	zassert_equal(refresh_shows(fixture, 0), PNP_STATUS_LED_RED);

	pnp_status_led_gate(led, 3, false);
	zassert_equal(refresh_shows(fixture, 10), PNP_STATUS_LED_GREEN, "not hidden");

	pnp_status_led_gate(led, 3, true);
	zassert_equal(refresh_shows(fixture, 20), PNP_STATUS_LED_RED, "not shown again");

	/* Another gate does not hide it. */
	pnp_status_led_gate(led, 4, false);
	zassert_equal(refresh_shows(fixture, 30), PNP_STATUS_LED_RED);

	/* A category without a gate shows whatever the gates are. */
	pnp_status_led_deactivate(led, 0, 40);
	for (uint8_t gate = 0; gate < PNP_STATUS_LED_GATES; gate++) {
		pnp_status_led_gate(led, gate, false);
		zassert_equal(refresh_shows(fixture, 40), PNP_STATUS_LED_GREEN, "gate %u", gate);
	}
}

/* 6. The off command: user colour off, gated categories hidden, ungated ones shown. */
ZTEST_F(status_led, test_off_command_leaves_ungated_categories)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = 0},
		{.colour = PNP_STATUS_LED_GREEN, .gate = 1},
		{.colour = PNP_STATUS_LED_RED, .period_ms = 100U, .gate = PNP_STATUS_LED_NO_GATE},
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);
	zassert_equal(refresh_shows(fixture, 0), PNP_STATUS_LED_GREEN);

	pnp_status_led_off(led);
	zassert_equal(refresh_shows(fixture, 10), PNP_STATUS_LED_OFF, "user colour not off");

	pnp_status_led_activate(led, 0, 20);
	pnp_status_led_activate(led, 1, 20);
	zassert_equal(refresh_shows(fixture, 20), PNP_STATUS_LED_OFF, "gated category shown");

	pnp_status_led_activate(led, 2, 30);
	zassert_equal(refresh_shows(fixture, 30), PNP_STATUS_LED_RED, "ungated category hidden");
	zassert_equal(refresh_shows(fixture, 80), PNP_STATUS_LED_OFF);
	pnp_status_led_deactivate(led, 2, 140);
	zassert_equal(refresh_shows(fixture, 140), PNP_STATUS_LED_OFF);

	/* Setting one gate true shows only that gate's categories. */
	pnp_status_led_gate(led, 1, true);
	zassert_equal(refresh_shows(fixture, 150), PNP_STATUS_LED_GREEN);
	pnp_status_led_gate(led, 0, true);
	zassert_equal(refresh_shows(fixture, 160), PNP_STATUS_LED_RED);

	/* The user colour stays off. */
	pnp_status_led_deactivate(led, 0, 170);
	pnp_status_led_deactivate(led, 1, 170);
	zassert_equal(refresh_shows(fixture, 170), PNP_STATUS_LED_OFF);
}

/* 7. Minimum time: a short window lasts it out; an activation within it keeps the first time. */
ZTEST_F(status_led, test_min_time_holds_a_short_window)
{
	static const struct pnp_status_led_category table[] = {
		{
			.colour = PNP_STATUS_LED_RED,
			.period_ms = 100U,
			.gate = PNP_STATUS_LED_NO_GATE,
			.min_ms = 500U,
		},
	};
	struct pnp_status_led *led = &fixture->led;
	int64_t start;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);

	/* A deactivation of an inactive category leaves nothing behind. */
	pnp_status_led_deactivate(led, 0, 100);
	zassert_equal(pnp_status_led_colour_at(led, 100), PNP_STATUS_LED_GREEN);

	/* Activated and deactivated at once: it shows for its minimum time, then ends. */
	start = 1000;
	pnp_status_led_activate(led, 0, start);
	pnp_status_led_deactivate(led, 0, start);
	zassert_equal(pnp_status_led_colour_at(led, start), PNP_STATUS_LED_RED);
	zassert_equal(pnp_status_led_colour_at(led, start + 50), PNP_STATUS_LED_OFF,
		      "not its dark half");
	zassert_equal(pnp_status_led_colour_at(led, start + 420), PNP_STATUS_LED_RED);
	zassert_equal(pnp_status_led_colour_at(led, start + 499), PNP_STATUS_LED_OFF);
	zassert_equal(pnp_status_led_colour_at(led, start + 500), PNP_STATUS_LED_GREEN,
		      "not ended at its minimum time");
	zassert_equal(refresh_shows(fixture, start + 500), PNP_STATUS_LED_GREEN);

	/* Activated again within that time: it stays, with its first activation time. */
	start = 2000;
	pnp_status_led_activate(led, 0, start);
	pnp_status_led_deactivate(led, 0, start + 100);
	pnp_status_led_activate(led, 0, start + 250);
	zassert_equal(pnp_status_led_colour_at(led, start + 520), PNP_STATUS_LED_RED,
		      "the pattern restarted");
	zassert_equal(pnp_status_led_colour_at(led, start + 560), PNP_STATUS_LED_OFF,
		      "the pattern restarted");
	zassert_equal(pnp_status_led_colour_at(led, start + 5000), PNP_STATUS_LED_RED, "it ended");

	/* A deactivation after the minimum time ends it at once. */
	pnp_status_led_deactivate(led, 0, start + 5010);
	zassert_equal(pnp_status_led_colour_at(led, start + 5010), PNP_STATUS_LED_GREEN);

	/* Activating an active category changes nothing. */
	start = 9000;
	pnp_status_led_activate(led, 0, start);
	pnp_status_led_activate(led, 0, start + 30);
	zassert_equal(pnp_status_led_colour_at(led, start + 60), PNP_STATUS_LED_OFF,
		      "the second activation restarted the pattern");
	zassert_equal(pnp_status_led_colour_at(led, start + 110), PNP_STATUS_LED_RED,
		      "the second activation restarted the pattern");

	/* Once it has ended, an activation starts the pattern anew. */
	pnp_status_led_deactivate(led, 0, start + 600);
	zassert_equal(pnp_status_led_colour_at(led, start + 600), PNP_STATUS_LED_GREEN);
	pnp_status_led_activate(led, 0, start + 650);
	zassert_equal(pnp_status_led_colour_at(led, start + 650), PNP_STATUS_LED_RED);
	zassert_equal(pnp_status_led_colour_at(led, start + 700), PNP_STATUS_LED_OFF);
	zassert_equal(pnp_status_led_colour_at(led, start + 750), PNP_STATUS_LED_RED);
}

/* 8. Order: on every change through refresh() the old half goes off before the new one on. */
ZTEST_F(status_led, test_refresh_darkens_before_it_lights)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = PNP_STATUS_LED_GREEN, .gate = PNP_STATUS_LED_NO_GATE},
	};
	static const struct fake_call red_on[] = {
		{.colour = PNP_STATUS_LED_RED, .on = true},
	};
	static const struct fake_call red_to_green[] = {
		{.colour = PNP_STATUS_LED_RED, .on = false},
		{.colour = PNP_STATUS_LED_GREEN, .on = true},
	};
	static const struct fake_call green_to_red[] = {
		{.colour = PNP_STATUS_LED_GREEN, .on = false},
		{.colour = PNP_STATUS_LED_RED, .on = true},
	};
	static const struct fake_call red_off[] = {
		{.colour = PNP_STATUS_LED_RED, .on = false},
	};
	static const struct fake_call green_on[] = {
		{.colour = PNP_STATUS_LED_GREEN, .on = true},
	};
	struct pnp_status_led *led = &fixture->led;
	struct fake_output *fake = &fixture->fake;

	led_setup(fixture, table, ARRAY_SIZE(table));

	pnp_status_led_activate(led, 0, 0);
	pnp_status_led_refresh(led, 0);
	expect_calls(fake, red_on, ARRAY_SIZE(red_on));

	pnp_status_led_deactivate(led, 0, 10);
	pnp_status_led_activate(led, 1, 10);
	pnp_status_led_refresh(led, 10);
	expect_calls(fake, red_to_green, ARRAY_SIZE(red_to_green));

	pnp_status_led_activate(led, 0, 20);
	pnp_status_led_refresh(led, 20);
	expect_calls(fake, green_to_red, ARRAY_SIZE(green_to_red));

	pnp_status_led_deactivate(led, 0, 30);
	pnp_status_led_deactivate(led, 1, 30);
	pnp_status_led_refresh(led, 30);
	expect_calls(fake, red_off, ARRAY_SIZE(red_off));

	/* No change, no call. */
	pnp_status_led_refresh(led, 40);
	expect_calls(fake, NULL, 0);

	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);
	pnp_status_led_refresh(led, 50);
	expect_calls(fake, green_on, ARRAY_SIZE(green_on));
	pnp_status_led_refresh(led, 60);
	expect_calls(fake, NULL, 0);
}

/* The rules of the LED written out plainly, to check the renderer against. */
struct model {
	const struct pnp_status_led_category *table;
	size_t count;
	enum pnp_status_led_colour user;
	bool gates[PNP_STATUS_LED_GATES];
	bool active[PNP_STATUS_LED_MAX_CATEGORIES];
	/* Deactivated before its minimum time: it ends at until. */
	bool closing[PNP_STATUS_LED_MAX_CATEGORIES];
	int64_t since[PNP_STATUS_LED_MAX_CATEGORIES];
	int64_t until[PNP_STATUS_LED_MAX_CATEGORIES];
};

static bool model_active(const struct model *model, size_t i, int64_t now_ms)
{
	return model->active[i] && !(model->closing[i] && now_ms >= model->until[i]);
}

static void model_activate(struct model *model, size_t i, int64_t now_ms)
{
	if (i < model->count) {
		if (!model_active(model, i, now_ms)) {
			model->active[i] = true;
			model->since[i] = now_ms;
		}
		model->closing[i] = false;
	}
}

static void model_deactivate(struct model *model, size_t i, int64_t now_ms)
{
	if (i < model->count && model_active(model, i, now_ms)) {
		if (now_ms - model->since[i] < model->table[i].min_ms) {
			model->closing[i] = true;
			model->until[i] = model->since[i] + model->table[i].min_ms;
		} else {
			model->active[i] = false;
			model->closing[i] = false;
		}
	}
}

static bool model_hidden(const struct model *model, size_t i)
{
	int8_t gate = model->table[i].gate;

	return gate != PNP_STATUS_LED_NO_GATE && !model->gates[gate];
}

static enum pnp_status_led_colour model_colour(const struct model *model, int64_t now_ms)
{
	enum pnp_status_led_colour colour = model->user;

	for (size_t i = 0; i < model->count; i++) {
		const struct pnp_status_led_category *category = &model->table[i];
		int64_t elapsed = now_ms - model->since[i];

		if (model_active(model, i, now_ms) && !model_hidden(model, i)) {
			colour = category->colour;
			if (category->period_ms != 0U) {
				colour = blink_colour(colour, category->alt, category->period_ms,
						      (int)(elapsed % category->period_ms));
			}
			break;
		}
	}

	return colour;
}

/* xorshift32: the fixed seed gives the same sequence in every run. */
static uint32_t next_random(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;

	return x;
}

/* 9. A long pseudo-random sequence: never both lit, and refresh() leaves the output right. */
ZTEST_F(status_led, test_random_inputs_keep_the_output_right)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = PNP_STATUS_LED_GREEN, .period_ms = 100U, .gate = 0, .min_ms = 250U},
		{
			.colour = PNP_STATUS_LED_RED,
			.alt = PNP_STATUS_LED_GREEN,
			.period_ms = 333U,
			.gate = 1,
		},
		{.colour = PNP_STATUS_LED_GREEN, .gate = 1, .min_ms = 1000U},
		{.colour = PNP_STATUS_LED_RED, .period_ms = 25U, .gate = 7, .min_ms = 60U},
		{.colour = PNP_STATUS_LED_GREEN, .period_ms = 1U, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = PNP_STATUS_LED_RED, .period_ms = 65535U, .gate = 2, .min_ms = 65535U},
		{
			.colour = PNP_STATUS_LED_GREEN,
			.alt = PNP_STATUS_LED_RED,
			.period_ms = 7U,
			.gate = 3,
			.min_ms = 15U,
		},
	};
	static struct model model;
	struct pnp_status_led *led = &fixture->led;
	size_t seen[3] = {0};
	uint32_t seed = 0x2545f491U;
	int64_t now = 0;

	led_setup(fixture, table, ARRAY_SIZE(table));
	model = (struct model){
		.table = table,
		.count = ARRAY_SIZE(table),
		.user = PNP_STATUS_LED_OFF,
	};
	for (size_t gate = 0; gate < PNP_STATUS_LED_GATES; gate++) {
		model.gates[gate] = true;
	}

	for (int step = 0; step < RANDOM_STEPS; step++) {
		uint32_t r = next_random(&seed);
		/* One index and one gate beyond the valid ones, which change nothing. */
		size_t category = (r >> 4) % (ARRAY_SIZE(table) + 1U);
		uint8_t gate = (uint8_t)((r >> 8) % (PNP_STATUS_LED_GATES + 1));
		bool enabled = ((r >> 12) & 1U) != 0U;
		enum pnp_status_led_colour colour = (enum pnp_status_led_colour)((r >> 13) % 3U);
		enum pnp_status_led_colour shown;

		switch (r % 16U) {
		case 0:
		case 1:
		case 2:
		case 3:
			pnp_status_led_activate(led, category, now);
			model_activate(&model, category, now);
			break;
		case 4:
		case 5:
		case 6:
		case 7:
			pnp_status_led_deactivate(led, category, now);
			model_deactivate(&model, category, now);
			break;
		case 8:
		case 9:
			pnp_status_led_gate(led, gate, enabled);
			if (gate < PNP_STATUS_LED_GATES) {
				model.gates[gate] = enabled;
			}
			break;
		case 10:
			pnp_status_led_user(led, colour);
			model.user = colour;
			break;
		case 11:
			if (((r >> 16) & 7U) == 0U) {
				pnp_status_led_off(led);
				model.user = PNP_STATUS_LED_OFF;
				for (size_t i = 0; i < PNP_STATUS_LED_GATES; i++) {
					model.gates[i] = false;
				}
			}
			break;
		default:
			/* Only time passes. */
			break;
		}

		now += (r >> 20) % 50U;

		zassert_equal(pnp_status_led_colour_at(led, now), model_colour(&model, now),
			      "step %d", step);
		shown = refresh_shows(fixture, now);
		zassert_equal(shown, pnp_status_led_colour_at(led, now), "step %d", step);
		seen[shown]++;
	}

	zassert_true(seen[PNP_STATUS_LED_OFF] > 0U && seen[PNP_STATUS_LED_RED] > 0U &&
			     seen[PNP_STATUS_LED_GREEN] > 0U,
		     "the sequence left out a colour");
	TC_PRINT("%d steps: off %zu, red %zu, green %zu\n", RANDOM_STEPS, seen[PNP_STATUS_LED_OFF],
		 seen[PNP_STATUS_LED_RED], seen[PNP_STATUS_LED_GREEN]);
}

/* 10. start(): with a period of 20 ms, the output sees refreshes within 100 ms. */
ZTEST(status_led, test_start_refreshes_on_the_system_work_queue)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
	};
	/*
	 * An LED of its own, which no other test initialises: there is no
	 * stop, so its timer runs on to the end of the run. Its output runs on
	 * the system work queue, where it counts violations instead of failing
	 * the test.
	 */
	static struct pnp_status_led led;
	static struct fake_output fake;
	struct pnp_status_led_output output;

	fake_output_init(&fake, false);
	output = fake_output_get(&fake);
	zassert_ok(pnp_status_led_init(&led, table, ARRAY_SIZE(table), &output));
	k_sem_reset(&fake.called);
	fake_output_clear(&fake);

	zassert_equal(pnp_status_led_start(&led, K_NO_WAIT), -EINVAL);
	zassert_equal(pnp_status_led_start(&led, K_FOREVER), -EINVAL);
	zassert_equal(pnp_status_led_start(NULL, K_MSEC(20)), -EINVAL);

	/* A change that only a refresh brings to the output. */
	pnp_status_led_activate(&led, 0, k_uptime_get());
	zassert_ok(pnp_status_led_start(&led, K_MSEC(20)));

	zassert_ok(k_sem_take(&fake.called, K_MSEC(100)), "no refresh within 100 ms");
	zassert_equal(fake_output_colour(&fake), PNP_STATUS_LED_RED);
	zassert_equal(fake.thread, k_work_queue_thread_get(&k_sys_work_q),
		      "not refreshed on the system work queue");

	/* The refreshes go on. */
	pnp_status_led_deactivate(&led, 0, k_uptime_get());
	zassert_ok(k_sem_take(&fake.called, K_MSEC(100)), "no second refresh within 100 ms");
	zassert_equal(fake_output_colour(&fake), PNP_STATUS_LED_OFF);

	zassert_equal(atomic_get(&fake.violations), 0, "the output saw a violation");
}

/* 11. An alternate colour shows in the second half of each period, the colour in the first. */
ZTEST_F(status_led, test_alternate_colour_fills_the_second_half)
{
	static const struct pnp_status_led_category table[] = {
		{
			.colour = PNP_STATUS_LED_RED,
			.alt = PNP_STATUS_LED_GREEN,
			.period_ms = 200U,
			.gate = PNP_STATUS_LED_NO_GATE,
		},
	};
	static const struct pnp_status_led_category invalid[] = {
		/* The alternate colour is not the colour. */
		{
			.colour = PNP_STATUS_LED_RED,
			.alt = PNP_STATUS_LED_RED,
			.period_ms = 200U,
			.gate = PNP_STATUS_LED_NO_GATE,
		},
		/* A solid pattern has no second half. */
		{
			.colour = PNP_STATUS_LED_GREEN,
			.alt = PNP_STATUS_LED_RED,
			.gate = PNP_STATUS_LED_NO_GATE,
		},
		/* It is a colour. */
		{
			.colour = PNP_STATUS_LED_GREEN,
			.alt = (enum pnp_status_led_colour)3,
			.period_ms = 200U,
			.gate = PNP_STATUS_LED_NO_GATE,
		},
	};
	static const struct fake_call red_on[] = {
		{.colour = PNP_STATUS_LED_RED, .on = true},
	};
	static const struct fake_call red_to_green[] = {
		{.colour = PNP_STATUS_LED_RED, .on = false},
		{.colour = PNP_STATUS_LED_GREEN, .on = true},
	};
	static const struct fake_call green_to_red[] = {
		{.colour = PNP_STATUS_LED_GREEN, .on = false},
		{.colour = PNP_STATUS_LED_RED, .on = true},
	};
	struct pnp_status_led_output output = fake_output_get(&fixture->fake);
	struct pnp_status_led *led = &fixture->led;
	struct fake_output *fake = &fixture->fake;
	enum pnp_status_led_colour shown = PNP_STATUS_LED_OFF;
	const int64_t start = 1000;
	const int period = 200;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_activate(led, 0, start);

	zassert_equal(pnp_status_led_colour_at(led, start), PNP_STATUS_LED_RED,
		      "not red at the activation");
	zassert_equal(pnp_status_led_colour_at(led, start + period / 2 - 1), PNP_STATUS_LED_RED);
	zassert_equal(pnp_status_led_colour_at(led, start + period / 2), PNP_STATUS_LED_GREEN,
		      "not green at half the period");
	zassert_equal(pnp_status_led_colour_at(led, start + period - 1), PNP_STATUS_LED_GREEN);
	zassert_equal(pnp_status_led_colour_at(led, start + period), PNP_STATUS_LED_RED,
		      "not red at the period");

	/* Five periods at 1 ms steps, without touching the output. */
	for (int t = 0; t < 5 * period; t++) {
		zassert_equal(pnp_status_led_colour_at(led, start + t),
			      blink_colour(PNP_STATUS_LED_RED, PNP_STATUS_LED_GREEN, period, t),
			      "at %d ms", t);
	}
	zassert_equal(fake->count, 0, "colour_at() called the output");

	/* The same five periods through refresh() at 20 ms steps: each change darkens first. */
	for (int t = 0; t < 5 * period; t += 20) {
		enum pnp_status_led_colour colour =
			blink_colour(PNP_STATUS_LED_RED, PNP_STATUS_LED_GREEN, period, t);

		pnp_status_led_refresh(led, start + t);
		if (colour == shown) {
			expect_calls(fake, NULL, 0);
		} else if (shown == PNP_STATUS_LED_OFF) {
			expect_calls(fake, red_on, ARRAY_SIZE(red_on));
		} else if (colour == PNP_STATUS_LED_GREEN) {
			expect_calls(fake, red_to_green, ARRAY_SIZE(red_to_green));
		} else {
			expect_calls(fake, green_to_red, ARRAY_SIZE(green_to_red));
		}
		zassert_equal(fake_output_colour(fake), colour, "at %d ms", t);
		shown = colour;
	}

	for (size_t i = 0; i < ARRAY_SIZE(invalid); i++) {
		zassert_equal(pnp_status_led_init(led, &invalid[i], 1, &output), -EINVAL,
			      "category %zu", i);
	}
	zassert_equal(fake->count, 0, "a rejected init called the output");
}

/* An output that, during its first call after arming, acts as another context could. */
struct nested_output {
	struct fake_output *fake;
	struct pnp_status_led *led;
	/* Calls that the output had seen when the nested refresh returned. */
	size_t calls_after_nested;
	bool armed;
};

static void nested_set(void *ctx, enum pnp_status_led_colour colour, bool on)
{
	struct nested_output *nested = ctx;

	fake_output_set(nested->fake, colour, on);

	if (nested->armed) {
		nested->armed = false;
		pnp_status_led_user(nested->led, PNP_STATUS_LED_GREEN);
		pnp_status_led_refresh(nested->led, 0);
		nested->calls_after_nested = nested->fake->count;
	}
}

/* The output is never called from two contexts at once, nor with the lock held. */
ZTEST_F(status_led, test_refresh_during_output_leaves_the_change_to_it)
{
	static const struct fake_call expected[] = {
		{.colour = PNP_STATUS_LED_RED, .on = true},
		{.colour = PNP_STATUS_LED_RED, .on = false},
		{.colour = PNP_STATUS_LED_GREEN, .on = true},
	};
	static struct nested_output nested;
	const struct pnp_status_led_output output = {.set = nested_set, .ctx = &nested};
	struct pnp_status_led *led = &fixture->led;

	nested = (struct nested_output){.fake = &fixture->fake, .led = led};
	zassert_ok(pnp_status_led_init(led, NULL, 0, &output));
	fake_output_clear(&fixture->fake);
	nested.armed = true;

	/*
	 * The nested calls take the lock again: with spinlock validation, a
	 * lock held across the output would end the run here.
	 */
	pnp_status_led_user(led, PNP_STATUS_LED_RED);
	pnp_status_led_refresh(led, 0);

	zassert_false(nested.armed, "the output was not called");
	zassert_equal(nested.calls_after_nested, 1, "the nested refresh called the output");
	expect_calls(&fixture->fake, expected, ARRAY_SIZE(expected));
	zassert_equal(fake_output_colour(&fixture->fake), PNP_STATUS_LED_GREEN);
}

ZTEST_F(status_led, test_out_of_range_changes_nothing)
{
	static const struct pnp_status_led_category table[] = {
		{.colour = PNP_STATUS_LED_RED, .gate = PNP_STATUS_LED_NO_GATE},
		{.colour = PNP_STATUS_LED_GREEN, .gate = 0},
	};
	struct pnp_status_led *led = &fixture->led;

	led_setup(fixture, table, ARRAY_SIZE(table));
	pnp_status_led_activate(led, 0, 0);

	/* An index beyond the table. */
	pnp_status_led_deactivate(led, ARRAY_SIZE(table), 0);
	pnp_status_led_activate(led, ARRAY_SIZE(table), 0);
	pnp_status_led_deactivate(led, SIZE_MAX, 0);
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_RED);

	/* A gate beyond the eight; the user colour is off, so only the category shows green. */
	pnp_status_led_deactivate(led, 0, 0);
	pnp_status_led_activate(led, 1, 0);
	pnp_status_led_gate(led, PNP_STATUS_LED_GATES, false);
	pnp_status_led_gate(led, UINT8_MAX, false);
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_GREEN);

	/* A value that is not a colour. */
	pnp_status_led_deactivate(led, 1, 0);
	pnp_status_led_user(led, PNP_STATUS_LED_GREEN);
	pnp_status_led_user(led, (enum pnp_status_led_colour)3);
	pnp_status_led_user(led, (enum pnp_status_led_colour)(-1));
	zassert_equal(pnp_status_led_colour_at(led, 0), PNP_STATUS_LED_GREEN);
	zassert_equal(refresh_shows(fixture, 0), PNP_STATUS_LED_GREEN);
}
