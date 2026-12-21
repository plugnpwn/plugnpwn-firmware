/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The host's activity on the drive. While a set with the drive is configured,
 * a countdown runs: from the payload's storage time-out, again at each command
 * that the host sends to the drive, at a write of the time-out, and from the
 * look that first finds the set configured. Only the runner starts and ends
 * it, at its looks and when a set leaves the bus; a suspend of the bus keeps
 * the set configured, and the countdown runs on. The firmware's own calls of
 * the card send no command and change nothing. Outside a countdown the time
 * left stays as it was at its end, or as the payload last wrote it.
 *
 * Each command of the host is also the payload's event, in a countdown or
 * outside one: it joins the runner's pending set.
 *
 * The payload reads the time left and whether the host is active: counting,
 * with time left. The LED shows the countdown, red while time is left and
 * green once it has run out, and blinks red and green from each read or write
 * of the host for its tail. Two delayed work items close what their moment
 * ends, the tail and the time left, and a command, a write or the runner's
 * reading sets the categories at once.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include "start_priv.h"

/* The storage time-out at the chip's start, as the payload's variable starts. */
#define TIMEOUT_START_MS 1000U

/* The transfer blink lasts this long after the host's latest read or write. */
#define TRANSFER_TAIL_MS 200

static struct k_spinlock lock;

/* The time-out from which each command and each configuration starts the countdown. */
static uint16_t reload = TIMEOUT_START_MS;

/* The time left at the latest event, and the uptime of that event. */
static uint16_t value = TIMEOUT_START_MS;
static int64_t event_ms;

/* A set with the drive is configured, as the runner found it last: the countdown runs. */
static bool counting;

/* The host's latest read or write in this countdown, INT64_MIN before the first. */
static int64_t rw_ms = INT64_MIN;

/* The time left at @p now_ms. Called with the lock held. */
static uint16_t left_locked(int64_t now_ms)
{
	const int64_t passed = now_ms - event_ms;

	if (!counting) {
		return value;
	}

	return (passed >= value) ? 0U : (uint16_t)(value - passed);
}

static void led_set(enum start_led_cat cat, bool open)
{
	if (open) {
		start_led_open(cat);
	} else {
		start_led_close(cat);
	}
}

/* Opens and closes the LED's three storage categories as the state stands. With the lock held. */
static void show_locked(int64_t now_ms)
{
	const bool transfer = counting && (rw_ms > (now_ms - TRANSFER_TAIL_MS));
	const bool left = counting && (left_locked(now_ms) > 0U);

	led_set(START_LED_STORAGE_TRANSFER, transfer);
	led_set(START_LED_STORAGE_ACTIVE, left);
	led_set(START_LED_STORAGE_INACTIVE, counting && !left);
}

/*
 * The transfer's tail has passed, or the time left has run out. An item that
 * was queued already when an event set its moment again runs at once, so the
 * state decides, not the item.
 */
static void storage_due(struct k_work *work)
{
	k_spinlock_key_t key;

	ARG_UNUSED(work);

	key = k_spin_lock(&lock);
	show_locked(k_uptime_get());
	k_spin_unlock(&lock, key);
}

static K_WORK_DELAYABLE_DEFINE(transfer_work, storage_due);
static K_WORK_DELAYABLE_DEFINE(countdown_work, storage_due);

/* The time left goes back to the time-out, and in a countdown runs out then. With the lock held. */
static void restart_locked(int64_t now_ms)
{
	value = reload;
	event_ms = now_ms;
	if (counting && (reload > 0U)) {
		/* A reschedule with a delay always succeeds; a cancel reports only a state. */
		(void)k_work_reschedule(&countdown_work, K_MSEC(reload));
	}
}

void start_storage_command(bool read_write)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const int64_t now = k_uptime_get();

	/* Outside a countdown, as before the look that starts one, a command changes nothing. */
	if (counting) {
		restart_locked(now);
		if (read_write) {
			rw_ms = now;
			(void)k_work_reschedule(&transfer_work, K_MSEC(TRANSFER_TAIL_MS));
		}
	}

	show_locked(now);
	k_spin_unlock(&lock, key);

	/* Every command is the payload's event, in a countdown or outside one. */
	start_event_add(PNP_VM_EVENT_STORAGE_ACTIVE);
}

void start_storage_configured(bool configured)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const int64_t now = k_uptime_get();

	if (configured && !counting) {
		counting = true;
		restart_locked(now);
	} else if (!configured && counting) {
		value = left_locked(now);
		event_ms = now;
		counting = false;
		/* A later countdown blinks only at a read or write of its own. */
		rw_ms = INT64_MIN;
		(void)k_work_cancel_delayable(&transfer_work);
		(void)k_work_cancel_delayable(&countdown_work);
	} else {
		/* The same reading again: a configuration that stays is no new one. */
	}

	show_locked(now);
	k_spin_unlock(&lock, key);
}

void start_storage_timeout(uint16_t ms)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const int64_t now = k_uptime_get();

	reload = ms;
	restart_locked(now);
	show_locked(now);
	k_spin_unlock(&lock, key);
}

uint16_t start_storage_left(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint16_t left = left_locked(k_uptime_get());

	k_spin_unlock(&lock, key);

	return left;
}

bool start_storage_active(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool active = counting && (left_locked(k_uptime_get()) > 0U);

	k_spin_unlock(&lock, key);

	return active;
}
