/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The exfiltration buffer and the capture of the host's lock keys.
 *
 * The buffer holds the bytes that are to be appended to loot.bin and have
 * not been written yet. Its two sources are the payload's exfil statement,
 * which appends a value's low byte then its high byte, and the capture, which
 * packs the changes that the host makes to Caps Lock (a 0 bit) and Num Lock
 * (a 1 bit) from the most significant bit of a byte down. The buffer has a
 * spinlock of its own: the lock listener appends bits in the device stack's
 * thread, and every other call runs in the runner's thread.
 *
 * The capture is on and off by the payload's write of $_EXFIL_MODE_ENABLED:
 * a value other than 0 turns it on, and 0 ends it. At its end a byte that
 * holds one to seven bits goes to the buffer with its missing low bits 0. A
 * capture that is left on at the payload's end goes on, and arming ends it.
 * Every captured bit opens the status LED's exfiltration category.
 *
 * The bytes are due when the buffer is at least half full, when the oldest
 * pending byte is CONFIG_PNP_LOOT_FLUSH_MS old, when a lend is owed, or when
 * a capture has ended with a byte pending. A write takes a copy of the first
 * bytes under the lock and hands the copy to the card library without it, so
 * the capture does not wait for a card call. The bytes that arrive during the
 * call stay behind the taken ones. Whatever the call returns, the taken bytes
 * are gone. A full buffer drops new bytes and counts them; one byte of the
 * capture or two bytes of a value, which never fits in part.
 *
 * A captured byte posts the runner's events bit when it makes the buffer hold
 * its first byte, half its size or its size, so that the runner wakes for
 * them. A capture that fills the buffer sets the "full now" flag, which the
 * run loop takes before its next step; the look makes no card call for it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* The buffer and the copy that a write hands to the card library. */
static uint8_t buffer[CONFIG_PNP_LOOT_BUFFER_SIZE];
static uint8_t copy[CONFIG_PNP_LOOT_BUFFER_SIZE];

static struct k_spinlock lock;

/* Under the lock: the bytes pending, written or in flight, and the ones dropped. */
static size_t count;
static uint32_t dropped;

/* Under the lock: the uptime of the oldest pending byte, INT64_MIN while there is none. */
static int64_t oldest_ms = INT64_MIN;

/* Under the lock: a capture ended since the last write; a capture filled the buffer. */
static bool ended;
static bool full_now;

/* Under the lock: the capture is on, the byte being filled and its bits, 0 to 7. */
static bool capture_on;
static uint8_t fill;
static uint8_t bits;

/* Appends one byte to the buffer; false, counted as dropped, when the buffer is full. */
static bool append_locked(uint8_t byte)
{
	if (count == sizeof(buffer)) {
		dropped++;
		return false;
	}

	if (count == 0U) {
		oldest_ms = k_uptime_get();
	}

	buffer[count++] = byte;

	return true;
}

/* The exfil statement: the value's low byte, then its high byte. Returns whether full. */
bool start_loot_exfil(uint16_t value)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	bool full;

	if ((sizeof(buffer) - count) < 2U) {
		/* Never split a value: fewer than two free bytes drop it whole. */
		dropped += 2U;
	} else {
		if (count == 0U) {
			oldest_ms = k_uptime_get();
		}

		buffer[count++] = (uint8_t)value;
		buffer[count++] = (uint8_t)(value >> 8);
	}

	full = (count == sizeof(buffer));

	k_spin_unlock(&lock, key);

	return full;
}

/* $_EXFIL_MODE_ENABLED written with a value other than 0: the capture turns on. */
void start_loot_capture_on(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (!capture_on) {
		capture_on = true;
		fill = 0U;
		bits = 0U;
	}

	k_spin_unlock(&lock, key);
}

/*
 * $_EXFIL_MODE_ENABLED written with 0: the capture ends, its short byte goes to
 * the buffer with its low bits 0, and the "full now" flag is cleared. Returns
 * whether the capture was on.
 */
bool start_loot_capture_end(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool was_on = capture_on;

	if (capture_on) {
		capture_on = false;
		if (bits != 0U) {
			/* The bits went in from the most significant down: pad the low ones. */
			(void)append_locked((uint8_t)(fill << (8U - bits)));
			fill = 0U;
			bits = 0U;
		}

		ended = (count != 0U);
		full_now = false;
	}

	k_spin_unlock(&lock, key);

	return was_on;
}

/*
 * One captured bit: Caps Lock is 0, Num Lock is 1. While the capture is on it
 * fills the byte from its most significant bit down; a full byte goes to the
 * buffer. A byte that makes the buffer hold its first byte, half its size or
 * its size posts the runner's events bit after the lock is released, and a
 * byte that makes the buffer full sets the "full now" flag. Every bit that
 * the capture took opens the LED's exfiltration category.
 */
void start_loot_bit(uint8_t bit)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	bool post = false;
	bool took = false;

	if (capture_on) {
		took = true;
		fill = (uint8_t)((fill << 1) | ((bit != 0U) ? 1U : 0U));
		bits++;
		if (bits == 8U) {
			if (append_locked(fill)) {
				if (count == sizeof(buffer)) {
					full_now = true;
				}

				post = (count == 1U) || (count == (sizeof(buffer) / 2U)) ||
				       (count == sizeof(buffer));
			}

			fill = 0U;
			bits = 0U;
		}
	}

	k_spin_unlock(&lock, key);

	if (post) {
		start_post_events();
	}

	if (took) {
		start_led_exfiltrating();
	}
}

/* Whether the buffer holds a byte; a bit in the capture's fill is no pending work. */
bool start_loot_pending(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool pending = (count != 0U);

	k_spin_unlock(&lock, key);

	return pending;
}

/*
 * Whether the pending bytes are due: the buffer is at least half full, the
 * oldest byte is CONFIG_PNP_LOOT_FLUSH_MS old, a lend is owed, or a capture
 * ended since the last write. No byte pending is never due.
 */
bool start_loot_due(bool lend_owed)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	bool due = false;

	if (count != 0U) {
		due = (count >= (sizeof(buffer) / 2U)) || lend_owed || ended ||
		      ((k_uptime_get() - oldest_ms) >= CONFIG_PNP_LOOT_FLUSH_MS);
	}

	k_spin_unlock(&lock, key);

	return due;
}

/* The uptime at which the oldest pending byte is due; false when no byte is pending. */
bool start_loot_deadline(int64_t *deadline_ms)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool pending = (count != 0U);

	if (pending) {
		*deadline_ms = oldest_ms + CONFIG_PNP_LOOT_FLUSH_MS;
	}

	k_spin_unlock(&lock, key);

	return pending;
}

/*
 * Takes the pending bytes for a write: copies them out under the lock and
 * clears the ended flag and the "full now" flag. The count stays until
 * start_loot_written(): the bytes in flight still count as pending.
 */
size_t start_loot_take(const uint8_t **bytes, int64_t *taken_ms)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const size_t n = count;

	memcpy(copy, buffer, n);
	*taken_ms = k_uptime_get();
	*bytes = copy;
	ended = false;
	full_now = false;

	k_spin_unlock(&lock, key);

	return n;
}

/*
 * After the card call: the bytes that stayed move to the front, the count
 * falls by the bytes taken, the oldest byte's uptime becomes the uptime at
 * which the write was taken (or none when the buffer is empty), and the
 * "full now" flag is cleared again.
 */
void start_loot_written(size_t n, int64_t taken_ms)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	count -= n;
	if (count != 0U) {
		memmove(buffer, &buffer[n], count);
		oldest_ms = taken_ms;
	} else {
		oldest_ms = INT64_MIN;
	}

	full_now = false;

	k_spin_unlock(&lock, key);
}

/* At arming: the pending bytes are removed and logged with their number. */
void start_loot_drop(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint32_t n = (uint32_t)count;

	count = 0U;
	oldest_ms = INT64_MIN;
	ended = false;
	full_now = false;

	k_spin_unlock(&lock, key);

	if (n != 0U) {
		LOG_WRN("loot file: %u bytes dropped: the host keeps the card", n);
	}
}

/* Reads and clears the "full now" flag of the capture. */
bool start_loot_now_take(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool now = full_now;

	full_now = false;

	k_spin_unlock(&lock, key);

	return now;
}

/* The bytes dropped since the last write, for the log of the next write. */
uint32_t start_loot_dropped_take(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const uint32_t n = dropped;

	dropped = 0U;

	k_spin_unlock(&lock, key);

	return n;
}
