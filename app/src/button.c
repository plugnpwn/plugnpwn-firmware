/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The presses of the device's button. A callback on the device that the
 * devicetree chooses as plugnpwn,button records the uptime of each press and
 * wakes the runner. It runs where the driver reports, inside the driver's
 * poll on the system work queue, so it does nothing else. The record keeps the
 * presses that the runner has not taken yet, oldest first, under a lock of its
 * own; a press that finds it full is dropped and counted. A release is not
 * used. An image whose devicetree chooses no button has no callback, and never
 * a press.
 *
 * The runner's look takes the presses. One counts unless it came within the
 * cooldown of the last press that counted, and one that counts sets the
 * payload's press variable, which keeps its value until the payload writes
 * it. Only the runner's thread writes the press variable and the uptime of
 * the last press that counted.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include "start_priv.h"

/*
 * Of the presses that gather while the runner is inside one long call, only
 * the first can have an effect that a later one does not repeat or lose.
 */
#define PRESS_MAX 4U

static struct k_spinlock lock;

/* Under the lock: the uptimes of the presses not taken, oldest first, from head on. */
static int64_t presses[PRESS_MAX];
static size_t head;
static size_t pressed;
/* Under the lock: the presses that found the record full, since the start. */
static uint32_t dropped;

/* The uptime of the last press that counted, once one has. */
static bool counted;
static int64_t counted_ms;

/* The payload's press variable, one aligned word that any thread may read. */
static uint16_t push;

#if DT_HAS_CHOSEN(plugnpwn_button)

BUILD_ASSERT(IS_ENABLED(CONFIG_INPUT), "The button chosen as plugnpwn,button needs CONFIG_INPUT");

static void button_event(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);

	/* A press, whatever its code. */
	if ((evt->type != INPUT_EV_KEY) || (evt->value == 0)) {
		return;
	}

	K_SPINLOCK(&lock) {
		if (pressed < PRESS_MAX) {
			presses[(head + pressed) % PRESS_MAX] = k_uptime_get();
			pressed++;
		} else {
			dropped++;
		}
	}

	/* Also for a press dropped: the look tells of it. */
	start_post_button();
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(DT_CHOSEN(plugnpwn_button)), button_event, NULL);

#endif /* DT_HAS_CHOSEN(plugnpwn_button) */

/* Takes the oldest press of the record, if any. */
static bool take(int64_t *press_ms)
{
	bool taken = false;

	K_SPINLOCK(&lock) {
		if (pressed > 0U) {
			*press_ms = presses[head];
			head = (head + 1U) % PRESS_MAX;
			pressed--;
			taken = true;
		}
	}

	return taken;
}

bool start_button_next(uint16_t cooldown_ms)
{
	int64_t press_ms;

	while (take(&press_ms)) {
		/* Within the cooldown of the last press that counted: no effect at all. */
		if (counted && (press_ms < (counted_ms + cooldown_ms))) {
			continue;
		}

		counted = true;
		counted_ms = press_ms;
		push = 1U;

		return true;
	}

	return false;
}

void start_button_drop(void)
{
	K_SPINLOCK(&lock) {
		pressed = 0U;
	}
}

uint32_t start_button_dropped(void)
{
	uint32_t count = 0U;

	K_SPINLOCK(&lock) {
		count = dropped;
	}

	return count;
}

uint16_t start_button_push(void)
{
	return push;
}

void start_button_push_set(uint16_t value)
{
	push = value;
}
