/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The status LED.
 *
 * One LED with a red and a green half, never both lit at once. The renderer
 * computes which colour the LED shows at a given time and drives the two
 * halves through an output that the caller supplies.
 *
 * Its inputs are the user colour, the categories and eight gates. The caller
 * gives the categories at initialisation, in rank order, the first the
 * highest, and opens and closes the window of each by activating and
 * deactivating it. A category can belong to a gate: while that gate is false,
 * the category is hidden. At a given time the LED shows the pattern of the
 * highest-ranked category that is active and not hidden, a dark half of the
 * pattern included; when there is none, the user colour.
 *
 * The functions take the time from the caller, in milliseconds on the scale
 * of k_uptime_get(), so that a test can run on a fake clock. A spinlock
 * guards the state. The functions that set an input, and
 * pnp_status_led_colour_at(), do nothing but take it: they may be called from
 * any thread, from a work item and from an interrupt.
 */

#ifndef PLUGNPWN_STATUS_LED_H_
#define PLUGNPWN_STATUS_LED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/led.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_status_led Status LED
 * @{
 */

/** Largest number of categories of one LED. */
#ifdef CONFIG_PNP_STATUS_LED_MAX_CATEGORIES
#define PNP_STATUS_LED_MAX_CATEGORIES CONFIG_PNP_STATUS_LED_MAX_CATEGORIES
#else
#define PNP_STATUS_LED_MAX_CATEGORIES 8
#endif

/** Number of gates. */
#define PNP_STATUS_LED_GATES 8

/** The gate of a category that no gate hides. */
#define PNP_STATUS_LED_NO_GATE (-1)

/** A colour of the LED. */
enum pnp_status_led_colour {
	/** Both halves dark. */
	PNP_STATUS_LED_OFF = 0,
	/** The red half lit. */
	PNP_STATUS_LED_RED,
	/** The green half lit. */
	PNP_STATUS_LED_GREEN,
};

/** One category: a pattern, the gate that can hide it and its minimum time. */
struct pnp_status_led_category {
	/** The colour of the pattern: #PNP_STATUS_LED_RED or #PNP_STATUS_LED_GREEN. */
	enum pnp_status_led_colour colour;
	/**
	 * The colour of the second half of each period: the other colour, or
	 * #PNP_STATUS_LED_OFF for a dark second half. #PNP_STATUS_LED_OFF when
	 * @ref period_ms is 0.
	 */
	enum pnp_status_led_colour alt;
	/**
	 * The period of the pattern in milliseconds, 0 for a solid colour.
	 * Otherwise the colour shows while the time since the activation,
	 * modulo the period, is less than half the period, and the alternate
	 * colour for the rest of each period.
	 */
	uint16_t period_ms;
	/** The gate that can hide the category, 0 to 7, or #PNP_STATUS_LED_NO_GATE. */
	int8_t gate;
	/**
	 * The shortest time that the category stays active, in milliseconds
	 * from its activation, 0 for none. A deactivation before then takes
	 * effect then.
	 */
	uint16_t min_ms;
};

/** What drives the two halves of the LED. */
struct pnp_status_led_output {
	/**
	 * @brief Light or darken one half.
	 *
	 * @p colour is #PNP_STATUS_LED_RED or #PNP_STATUS_LED_GREEN. The
	 * renderer never calls it from two contexts at once and never with the
	 * LED's lock held. After pnp_status_led_start() it runs on the system
	 * work queue, so it must not wait for long.
	 */
	void (*set)(void *ctx, enum pnp_status_led_colour colour, bool on);
	/** Passed to @ref set. */
	void *ctx;
};

/**
 * @brief The state of one LED.
 *
 * The caller provides the storage and reads no member: the functions below
 * are the interface.
 */
struct pnp_status_led {
	/** @cond INTERNAL_HIDDEN */
	struct k_spinlock lock;
	const struct pnp_status_led_category *categories;
	size_t count;
	struct pnp_status_led_output output;
	/* Per category: when its present window opened. */
	int64_t activated[PNP_STATUS_LED_MAX_CATEGORIES];
	/*
	 * Per category: it is active before this time. INT64_MAX while no
	 * deactivation is pending, INT64_MIN until the first activation.
	 */
	int64_t ends[PNP_STATUS_LED_MAX_CATEGORIES];
	enum pnp_status_led_colour user;
	/* Bit n set: gate n is true. */
	uint8_t gates;
	/* The colour that the output shows. */
	enum pnp_status_led_colour shown;
	/* The colour that the last refresh computed. */
	enum pnp_status_led_colour target;
	/* A refresh is driving the output. */
	bool driving;
	struct k_timer timer;
	struct k_work work;
	/** @endcond */
};

/**
 * @brief Prepare an LED and darken both halves.
 *
 * The table of categories is used in place: it must stay valid and unchanged
 * for as long as the LED is used, and so must the context of the output. The
 * output itself is copied. Every category starts inactive, every gate true
 * and the user colour off.
 *
 * Call this once per LED, before any other function, and never after
 * pnp_status_led_start(): the LED's timer must not be running.
 *
 * @param led The LED.
 * @param categories The categories in rank order, the first the highest; may
 *                   be NULL when @p count is 0.
 * @param count Number of categories.
 * @param output What drives the two halves.
 *
 * @retval 0 The LED is ready, and both halves were darkened through
 *           @p output.
 * @retval -EINVAL @p led or @p output is NULL, @p output has no set function,
 *                 @p categories is NULL while @p count is not 0, @p count is
 *                 above #PNP_STATUS_LED_MAX_CATEGORIES, or a category has a
 *                 colour other than red or green, an alternate colour that
 *                 is not a colour, equals the colour or is not
 *                 #PNP_STATUS_LED_OFF with a period of 0, or a gate other
 *                 than 0 to 7 or #PNP_STATUS_LED_NO_GATE. Nothing is changed
 *                 and the output is not called.
 */
int pnp_status_led_init(struct pnp_status_led *led,
			const struct pnp_status_led_category *categories, size_t count,
			const struct pnp_status_led_output *output);

/**
 * @brief Set the user colour, which shows when no category does.
 *
 * Like every input, it reaches the output at the next refresh.
 *
 * @param led The LED.
 * @param colour The colour; a value that is not a colour changes nothing.
 */
void pnp_status_led_user(struct pnp_status_led *led, enum pnp_status_led_colour colour);

/**
 * @brief Carry out the off command: set the user colour to off and every gate to false.
 *
 * Categories without a gate still show. Setting a gate true shows its
 * categories again.
 *
 * @param led The LED.
 */
void pnp_status_led_off(struct pnp_status_led *led);

/**
 * @brief Set one gate. While a gate is false, its categories are hidden.
 *
 * @param led The LED.
 * @param gate The gate, 0 to 7; another number changes nothing.
 * @param enabled The value of the gate.
 */
void pnp_status_led_gate(struct pnp_status_led *led, uint8_t gate, bool enabled);

/**
 * @brief Open the window of a category.
 *
 * A category that is active, also one whose deactivation waits for its
 * minimum time, stays active and keeps its activation time, so that its
 * pattern goes on without a jump. Any other starts its pattern at @p now_ms.
 *
 * @param led The LED.
 * @param category The index of the category in the table; an index beyond
 *                 the table changes nothing.
 * @param now_ms The present time in milliseconds.
 */
void pnp_status_led_activate(struct pnp_status_led *led, size_t category, int64_t now_ms);

/**
 * @brief Close the window of a category.
 *
 * An active category ends at @p now_ms or, when its minimum time since the
 * activation has not passed yet, once it has. Deactivating a category that
 * is not active changes nothing.
 *
 * @param led The LED.
 * @param category The index of the category in the table; an index beyond
 *                 the table changes nothing.
 * @param now_ms The present time in milliseconds.
 */
void pnp_status_led_deactivate(struct pnp_status_led *led, size_t category, int64_t now_ms);

/**
 * @brief Compute the colour of the LED at a time, without touching the output.
 *
 * @param led The LED.
 * @param now_ms The time in milliseconds.
 *
 * @return The colour of the pattern of the highest-ranked category that is
 *         active and not hidden at @p now_ms, which in the second half of a
 *         period is the alternate colour, #PNP_STATUS_LED_OFF for a dark
 *         half; when there is none, the user colour.
 */
enum pnp_status_led_colour pnp_status_led_colour_at(struct pnp_status_led *led, int64_t now_ms);

/**
 * @brief Drive the output to the colour of the LED at a time.
 *
 * The output is called only when the colour changes, and then darkens the
 * old half before it lights the new one: the two are never lit together.
 * The output is called without the lock held and never from two contexts at
 * once. A refresh that finds another one driving the output returns at once;
 * the other one goes on until the output shows the colour that the latest
 * refresh computed.
 *
 * It calls the output: call it from a thread or a work item.
 *
 * @param led The LED.
 * @param now_ms The present time in milliseconds.
 */
void pnp_status_led_refresh(struct pnp_status_led *led, int64_t now_ms);

/**
 * @brief Refresh the LED periodically.
 *
 * Starts a kernel timer whose expiry submits a work item to the system work
 * queue; the work item calls pnp_status_led_refresh() with k_uptime_get().
 * Another call restarts the timer with the new period.
 *
 * @param led The LED.
 * @param period The period, for example K_MSEC(20).
 *
 * @retval 0 The timer runs.
 * @retval -EINVAL @p led is NULL, or @p period is K_NO_WAIT or K_FOREVER.
 */
int pnp_status_led_start(struct pnp_status_led *led, k_timeout_t period);

/** The two halves of the LED as two LEDs of the LED API. */
struct pnp_status_led_leds {
	/** The red half. */
	struct led_dt_spec red;
	/** The green half. */
	struct led_dt_spec green;
};

/**
 * @brief Make an output that drives two LEDs of the LED API.
 *
 * The set function of the output calls led_on_dt() or led_off_dt() for the
 * half that it is given. Before it lights a half, it darkens the other one
 * with led_off_dt(), and it does not light the new half when that call fails.
 * It has no way to report a failure: a failed call can show the wrong colour
 * until a later call changes it, but never both halves. Built when
 * CONFIG_LED is set.
 *
 * @param leds The two LEDs; they must stay valid for as long as the output
 *             is used.
 * @param[out] output The output.
 *
 * @retval 0 Success.
 * @retval -EINVAL @p leds or @p output is NULL.
 * @retval -ENODEV The device of an LED is not ready.
 */
int pnp_status_led_leds_output(struct pnp_status_led_leds *leds,
			       struct pnp_status_led_output *output);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_STATUS_LED_H_ */
