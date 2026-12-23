/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The host's lock keys. One spinlock guards the state of Caps Lock, Num Lock
 * and Scroll Lock as the host last reported it, whether the host has reported
 * it to the set presented, the saved state, whether it was saved, and whether
 * the host has reported it at all since the chip's start.
 *
 * The keyboard library hands each output report of the host to the listener,
 * in the device stack's thread, with the report's first byte: bit 0 Num Lock,
 * bit 1 Caps Lock, bit 2 Scroll Lock, and the other bits are not locks. The
 * first report to a set gives the state that the host holds, which is no
 * change: it sets the state and nothing else. The first report since the
 * chip's start also fills the saved state, unless the payload saved it
 * before. Each later report that turns a lock on or off adds that change to
 * the runner's pending events once the spinlock is released, Caps Lock first,
 * then Num Lock, then Scroll Lock. The listener takes no other lock of the
 * application, logs nothing and never blocks.
 *
 * The runner resets the state after each removal of a set: the device stack's
 * thread, which is cooperative and runs above the runner's, has handed over
 * every report of that set by the time the removal returns. The state then
 * reads as three locks off until the next set's first report. A bus reset is
 * no presentation, and changes nothing. In the runner's thread the port reads
 * the state, the saved state and the reply, and the payload's save copies the
 * state to the saved state.
 *
 * Each change is also handed to the capture of the exfiltration buffer, in
 * the same order: a Caps Lock change is a 0 bit and a Num Lock change a 1
 * bit, and a Scroll Lock change is no bit. The capture is read under its own
 * lock inside the hand-over, and the hand-over runs after this listener's
 * lock is released; it takes no other lock and does not block.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>

#include <plugnpwn/vm.h>

#include "start_priv.h"

/* The bit of each lock in a report, in the order of the payload's variables. */
static const uint8_t lock_bits[] = {
	HID_KBD_LED_CAPS_LOCK,
	HID_KBD_LED_NUM_LOCK,
	HID_KBD_LED_SCROLL_LOCK,
};

/* The events of each lock going on and going off, in the same order. */
static const enum pnp_vm_event lock_on[] = {
	PNP_VM_EVENT_CAPS_ON,
	PNP_VM_EVENT_NUM_ON,
	PNP_VM_EVENT_SCROLL_ON,
};

static const enum pnp_vm_event lock_off[] = {
	PNP_VM_EVENT_CAPS_OFF,
	PNP_VM_EVENT_NUM_OFF,
	PNP_VM_EVENT_SCROLL_OFF,
};

#define LOCK_MASK (HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK | HID_KBD_LED_SCROLL_LOCK)

static struct k_spinlock lock;

/* Under the lock: the bits of the three locks, 0 while the set presented has no report. */
static uint8_t present;
static bool known;

/* Under the lock: the saved bits, and whether a report or a save has set them. */
static uint8_t saved;
static bool saved_set;

/* Under the lock: a report came since the chip's start. */
static bool replied;

void start_locks_report(uint8_t leds, void *user_data)
{
	const uint8_t now = leds & LOCK_MASK;
	uint8_t changed = 0U;
	k_spinlock_key_t key;

	ARG_UNUSED(user_data);

	key = k_spin_lock(&lock);
	replied = true;
	if (known) {
		changed = present ^ now;
	} else {
		known = true;
		if (!saved_set) {
			saved = now;
			saved_set = true;
		}
	}

	present = now;
	k_spin_unlock(&lock, key);

	for (size_t i = 0U; i < ARRAY_SIZE(lock_bits); i++) {
		if ((changed & lock_bits[i]) == 0U) {
			continue;
		}

		start_event_add(((now & lock_bits[i]) != 0U) ? lock_on[i] : lock_off[i]);

		if (i == 0U) {
			/* Caps Lock: a 0 bit. */
			start_loot_bit(0U);
		} else if (i == 1U) {
			/* Num Lock: a 1 bit. */
			start_loot_bit(1U);
		}
	}
}

void start_locks_reset(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	known = false;
	present = 0U;
	k_spin_unlock(&lock, key);
}

uint16_t start_locks_read(uint16_t offset)
{
	const size_t count = ARRAY_SIZE(lock_bits);
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint8_t bits = 0U;

	if (offset < count) {
		bits = present & lock_bits[offset];
	} else if (offset < (2U * count)) {
		bits = saved & lock_bits[offset - count];
	} else if (offset == (2U * count)) {
		bits = replied ? 1U : 0U;
	} else {
		/* No variable of the lock keys: it reads as 0. */
	}

	k_spin_unlock(&lock, key);

	return (bits != 0U) ? 1U : 0U;
}

void start_locks_save(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	saved = present;
	saved_set = true;
	k_spin_unlock(&lock, key);
}
