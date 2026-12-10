/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/status_led.h>

/* The end of a window that no deactivation has closed. */
#define WINDOW_OPEN INT64_MAX

/* The end of the window of a category that was never activated. */
#define WINDOW_NEVER INT64_MIN

static bool colour_valid(enum pnp_status_led_colour colour)
{
	return colour == PNP_STATUS_LED_OFF || colour == PNP_STATUS_LED_RED ||
	       colour == PNP_STATUS_LED_GREEN;
}

static bool category_valid(const struct pnp_status_led_category *category)
{
	enum pnp_status_led_colour colour = category->colour;
	enum pnp_status_led_colour alt = category->alt;
	int8_t gate = category->gate;

	/* A solid pattern has no second half, so its alternate colour stays off. */
	return (colour == PNP_STATUS_LED_RED || colour == PNP_STATUS_LED_GREEN) &&
	       colour_valid(alt) && alt != colour &&
	       (alt == PNP_STATUS_LED_OFF || category->period_ms != 0U) &&
	       (gate == PNP_STATUS_LED_NO_GATE || (gate >= 0 && gate < PNP_STATUS_LED_GATES));
}

/*
 * The time at which the present window of a category has lasted its minimum
 * time. Called with the lock held.
 */
static int64_t min_end(const struct pnp_status_led *led, size_t index)
{
	int64_t activated_ms = led->activated[index];
	uint16_t min_ms = led->categories[index].min_ms;
	int64_t end = INT64_MAX;

	if (activated_ms <= INT64_MAX - min_ms) {
		end = activated_ms + min_ms;
	}

	return end;
}

static bool category_shown(const struct pnp_status_led *led, size_t index, int64_t now_ms)
{
	const struct pnp_status_led_category *category = &led->categories[index];
	bool hidden = category->gate != PNP_STATUS_LED_NO_GATE &&
		      (led->gates & BIT(category->gate)) == 0U;

	return now_ms < led->ends[index] && !hidden;
}

static enum pnp_status_led_colour pattern_colour(const struct pnp_status_led_category *category,
						 int64_t activated_ms, int64_t now_ms)
{
	enum pnp_status_led_colour colour = category->colour;
	uint64_t phase;

	/* A time before the activation, which a caller can pass in a race, counts as its start. */
	if (category->period_ms != 0U && now_ms > activated_ms) {
		/* The difference of two int64_t values always fits a uint64_t. */
		phase = ((uint64_t)now_ms - (uint64_t)activated_ms) % category->period_ms;
		if (phase * 2U >= category->period_ms) {
			colour = category->alt;
		}
	}

	return colour;
}

/* The colour at now_ms. Called with the lock held. */
static enum pnp_status_led_colour colour_locked(const struct pnp_status_led *led, int64_t now_ms)
{
	enum pnp_status_led_colour colour = led->user;

	for (size_t i = 0; i < led->count; i++) {
		if (category_shown(led, i, now_ms)) {
			colour = pattern_colour(&led->categories[i], led->activated[i], now_ms);
			break;
		}
	}

	return colour;
}

/* Moves the output from one colour to another: the old half goes dark before the new one lights. */
static void show(const struct pnp_status_led *led, enum pnp_status_led_colour from,
		 enum pnp_status_led_colour to)
{
	if (from != PNP_STATUS_LED_OFF) {
		led->output.set(led->output.ctx, from, false);
	}

	if (to != PNP_STATUS_LED_OFF) {
		led->output.set(led->output.ctx, to, true);
	}
}

static void status_led_work(struct k_work *work)
{
	struct pnp_status_led *led = CONTAINER_OF(work, struct pnp_status_led, work);

	pnp_status_led_refresh(led, k_uptime_get());
}

static void status_led_expiry(struct k_timer *timer)
{
	struct pnp_status_led *led = CONTAINER_OF(timer, struct pnp_status_led, timer);

	/*
	 * Interrupt context: the refresh runs on the system work queue. A
	 * submission that fails is not repeated, as the next expiry submits
	 * again.
	 */
	(void)k_work_submit(&led->work);
}

int pnp_status_led_init(struct pnp_status_led *led,
			const struct pnp_status_led_category *categories, size_t count,
			const struct pnp_status_led_output *output)
{
	CHECKIF(led == NULL || output == NULL || output->set == NULL ||
		(categories == NULL && count != 0U)) {
		return -EINVAL;
	}

	if (count > PNP_STATUS_LED_MAX_CATEGORIES) {
		return -EINVAL;
	}

	for (size_t i = 0; i < count; i++) {
		if (!category_valid(&categories[i])) {
			return -EINVAL;
		}
	}

	/* All zero is also the unlocked state of the lock. */
	(void)memset(led, 0, sizeof(*led));
	led->categories = categories;
	led->count = count;
	led->output = *output;
	led->user = PNP_STATUS_LED_OFF;
	led->gates = (uint8_t)BIT_MASK(PNP_STATUS_LED_GATES);
	led->shown = PNP_STATUS_LED_OFF;
	led->target = PNP_STATUS_LED_OFF;

	for (size_t i = 0; i < count; i++) {
		led->ends[i] = WINDOW_NEVER;
	}

	k_timer_init(&led->timer, status_led_expiry, NULL);
	k_work_init(&led->work, status_led_work);

	/* Whatever the halves showed before, the state says both are dark. */
	led->output.set(led->output.ctx, PNP_STATUS_LED_RED, false);
	led->output.set(led->output.ctx, PNP_STATUS_LED_GREEN, false);

	return 0;
}

void pnp_status_led_user(struct pnp_status_led *led, enum pnp_status_led_colour colour)
{
	/* Ignored in every build, as documented: CHECKIF() can be compiled out. */
	if (!colour_valid(colour)) {
		return;
	}

	K_SPINLOCK(&led->lock) {
		led->user = colour;
	}
}

void pnp_status_led_off(struct pnp_status_led *led)
{
	K_SPINLOCK(&led->lock) {
		led->user = PNP_STATUS_LED_OFF;
		led->gates = 0U;
	}
}

void pnp_status_led_gate(struct pnp_status_led *led, uint8_t gate, bool enabled)
{
	/* Ignored in every build, as documented: CHECKIF() can be compiled out. */
	if (gate >= PNP_STATUS_LED_GATES) {
		return;
	}

	K_SPINLOCK(&led->lock) {
		if (enabled) {
			led->gates |= (uint8_t)BIT(gate);
		} else {
			led->gates &= (uint8_t)~BIT(gate);
		}
	}
}

void pnp_status_led_activate(struct pnp_status_led *led, size_t category, int64_t now_ms)
{
	/* Ignored in every build, as documented: CHECKIF() can be compiled out. */
	if (category >= led->count) {
		return;
	}

	K_SPINLOCK(&led->lock) {
		/* A category that is still active keeps its activation time. */
		if (now_ms >= led->ends[category]) {
			led->activated[category] = now_ms;
		}
		led->ends[category] = WINDOW_OPEN;
	}
}

void pnp_status_led_deactivate(struct pnp_status_led *led, size_t category, int64_t now_ms)
{
	int64_t earliest;

	/* Ignored in every build, as documented: CHECKIF() can be compiled out. */
	if (category >= led->count) {
		return;
	}

	K_SPINLOCK(&led->lock) {
		if (now_ms < led->ends[category]) {
			earliest = min_end(led, category);
			led->ends[category] = MAX(now_ms, earliest);
		}
	}
}

enum pnp_status_led_colour pnp_status_led_colour_at(struct pnp_status_led *led, int64_t now_ms)
{
	enum pnp_status_led_colour colour = PNP_STATUS_LED_OFF;

	K_SPINLOCK(&led->lock) {
		colour = colour_locked(led, now_ms);
	}

	return colour;
}

void pnp_status_led_refresh(struct pnp_status_led *led, int64_t now_ms)
{
	enum pnp_status_led_colour from;
	enum pnp_status_led_colour to;
	k_spinlock_key_t key;

	key = k_spin_lock(&led->lock);
	led->target = colour_locked(led, now_ms);

	/*
	 * One context at a time drives the output, outside the lock. A refresh
	 * that finds another one at it leaves its target to that one, which
	 * goes on until the output shows the latest target.
	 */
	if (!led->driving) {
		led->driving = true;
		while (led->shown != led->target) {
			from = led->shown;
			to = led->target;
			k_spin_unlock(&led->lock, key);

			show(led, from, to);

			key = k_spin_lock(&led->lock);
			led->shown = to;
		}
		led->driving = false;
	}

	k_spin_unlock(&led->lock, key);
}

int pnp_status_led_start(struct pnp_status_led *led, k_timeout_t period)
{
	CHECKIF(led == NULL) {
		return -EINVAL;
	}

	/* A timer with such a period would expire once, or never. */
	if (K_TIMEOUT_EQ(period, K_NO_WAIT) || K_TIMEOUT_EQ(period, K_FOREVER)) {
		return -EINVAL;
	}

	k_timer_start(&led->timer, period, period);

	return 0;
}
