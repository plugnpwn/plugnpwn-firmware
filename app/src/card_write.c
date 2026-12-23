/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The card writer: what the payload wants of its file on the card and the
 * firmware has not written yet. It holds one intent, none, the file absent or
 * the file present, and the last request holds. Only the runner's thread
 * calls it, so it needs no lock.
 *
 * The seed file has an intent of its own. A hide and a restore of the
 * payload's file set it as well, to the file absent or present, where the
 * seed is the file's: the start read the seed from the seed file, or a write
 * of the seed file has succeeded since. Only such a file can the restore put
 * back, with the seed that the firmware holds. Both are a statement's work,
 * as the payload file's intent is, and count as pending. The third is a first
 * seed: a use that made the seed hands it over where the start found no seed
 * file or an empty one. It is no statement's work and counts as nothing
 * pending, so nothing waits for it: no lend, no set entered again. A hide
 * gives it up and holds until a restore, which decides afresh. Arming gives it
 * up as well, after the flush of any leave that arming makes.
 *
 * The writer starts a card call only while a host has the device configured
 * and the bus is not suspended, and only while the firmware owns the card:
 * the drive is not lent and no lend of the card worker runs. Nothing else
 * holds the card then, so a write does not wait for it. A write is made once,
 * whatever it returns: a failure is logged and dropped, and the payload goes
 * on. A flush writes the payload's file first, then the seed file, each in a
 * card call of its own; after a call that found no card or no volume, the
 * seed file's work is dropped, as its call would only fail the same way.
 * Before a card call that follows another of the same flush, the seed file's
 * after the payload file's or a first seed's write after its read, the flush
 * asks again whether it may write, as the host may have suspended the bus or
 * taken the configuration back during the call before; where it may not, the
 * seed file's work stays pending as it was.
 *
 * A first seed is written only while no key is down at the host, as the
 * port's last report tells: the card calls hold the runner long enough for
 * the host to repeat a key that is down. It never replaces a seed: directly
 * before its write a read of one byte looks at the seed file, and a byte
 * found, or a failure otherwise than with no such file, drops the first seed.
 *
 * The loot file's bytes are work of the writer as well: the exfiltration
 * buffer's pending bytes are written after the seed file's work, when they are
 * due: the buffer is at least half full, the oldest byte is old enough, a
 * lend is owed, or a capture has ended with a byte pending. A write that the
 * leave of a set or a statement asks for writes them whatever their age. A
 * look's flush on its look again after a look that made a card call writes no
 * loot bytes, so that the wait for the host ends. The loot's card call is an
 * append of the taken bytes. When a call earlier in the same flush found no
 * card or no volume, the loot's bytes are dropped and logged without a call:
 * whether or not they are due, whether or not the predicate still holds, and
 * also on a look again. Otherwise, before the loot call, the writer asks
 * again whether it may write when the call follows another call of the same
 * flush, and where it may not the bytes stay pending.
 *
 * A restore writes the payload as the image holds it at the statement. A step
 * of the machine changes no byte of the image but the registers of its pool,
 * which lie in the image's head, so a restore that has to wait keeps a copy of
 * the head in the buffer behind the payload, which nothing else uses, and its
 * write puts the copy in place for its duration.
 *
 * The record of a card write is valid from directly before each write or
 * removal until it has returned: a start that finds it valid follows a
 * restart during a write. The read of one byte writes nothing and goes
 * without it.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

enum write_intent {
	WRITE_NONE,
	WRITE_ABSENT,
	WRITE_PRESENT,
	/*
	 * The seed file's only: the seed that a use made, where the start found no
	 * seed file or an empty one.
	 */
	WRITE_FIRST,
};

static enum write_intent intent = WRITE_NONE;
static enum write_intent seed_intent = WRITE_NONE;

/* From a hide to the next restore: a first use hands over no first seed. */
static bool hold;

/* The byte that the read before a first seed's write takes, never one of the seed's. */
static uint8_t seed_head;

/* The machine's image: the buffer and its size, the payload's length and the head's. */
static uint8_t *image;
static size_t image_size;
static size_t payload_len;
static size_t head_len;

/* The buffer holds a copy of the head directly behind the payload: a restore's registers. */
static bool head_kept;

/* The status of the seed file's latest card call, for the loot's share of the flush. */
static enum pnp_card_status seed_status;

void start_write_image(uint8_t *buf, size_t size, size_t len, size_t head)
{
	image = buf;
	image_size = size;
	payload_len = len;
	head_len = head;
}

static const char *intent_name(enum write_intent what)
{
	switch (what) {
	case WRITE_ABSENT:
		return "hide";
	case WRITE_PRESENT:
		return "restore";
	case WRITE_FIRST:
		return "first seed";
	default:
		return "none";
	}
}

void start_write_hide(void)
{
	intent = WRITE_ABSENT;
	head_kept = false;

	/* A seed file that the firmware cannot put back stays on the card. */
	seed_intent = start_seed_is_file() ? WRITE_ABSENT : WRITE_NONE;
	hold = true;
}

void start_write_restore(void)
{
	size_t len;

	/* The image as it is now: registers kept for an earlier restore no longer count. */
	intent = WRITE_PRESENT;
	head_kept = false;
	hold = false;

	(void)start_seed_bytes(&len);
	if (start_seed_is_file()) {
		/* The seed that the firmware holds, in place of what the card has. */
		seed_intent = WRITE_PRESENT;
	} else if ((len != 0U) && start_seed_may_write()) {
		seed_intent = WRITE_FIRST;
	} else {
		seed_intent = WRITE_NONE;
	}
}

void start_write_seed_first(void)
{
	if (hold || (seed_intent != WRITE_NONE)) {
		return;
	}

	seed_intent = WRITE_FIRST;
}

void start_write_seed_drop(void)
{
	if (seed_intent != WRITE_FIRST) {
		return;
	}

	LOG_INF("first seed dropped: the device arms");
	seed_intent = WRITE_NONE;
}

bool start_write_seed_pending(void)
{
	return seed_intent == WRITE_FIRST;
}

void start_write_keep(void)
{
	if ((intent != WRITE_PRESENT) || (head_len == 0U)) {
		return;
	}

	if (head_len > (image_size - payload_len)) {
		/* The file then holds the registers as they are at its write. */
		LOG_WRN("no room to keep %zu bytes of registers: the write takes the latest",
			head_len);
		return;
	}

	memcpy(&image[payload_len], image, head_len);
	head_kept = true;
}

void start_write_drop(void)
{
	if (intent != WRITE_NONE) {
		LOG_WRN("payload file %s dropped: the host keeps the card", intent_name(intent));
		intent = WRITE_NONE;
		head_kept = false;
	}

	if (seed_intent != WRITE_NONE) {
		LOG_WRN("seed file's %s dropped: the host keeps the card",
			intent_name(seed_intent));
		seed_intent = WRITE_NONE;
	}

	start_loot_drop();
}

bool start_write_pending(void)
{
	/* A statement's work only: nothing waits for a first seed. */
	return (intent != WRITE_NONE) || (seed_intent == WRITE_ABSENT) ||
	       (seed_intent == WRITE_PRESENT) || start_loot_pending();
}

bool start_write_allowed(void)
{
	/*
	 * Asked when a write may follow, never taken from a look. Every host
	 * resets the bus before it configures the device, and the reset ends a
	 * suspend: a configured set's suspend state is its own.
	 */
	return pnp_usb_device_configured() && !pnp_usb_device_suspended();
}

/* No host has the card through the drive, and the card worker does not lend it. */
static bool card_owned(void)
{
	return !pnp_drive_is_lent() && !start_card_lending();
}

bool start_write_may(void)
{
	return start_write_allowed() && card_owned();
}

/* Exchanges the image's head and the copy kept behind the payload. */
static void head_exchange(void)
{
	uint8_t *const kept = &image[payload_len];

	for (size_t i = 0U; i < head_len; i++) {
		const uint8_t byte = image[i];

		image[i] = kept[i];
		kept[i] = byte;
	}
}

static enum pnp_card_status hide(void)
{
	struct pnp_card_result res;

	start_mark_valid();
	pnp_card_remove(CARD_DISK, CARD_MOUNT, CARD_PATH, K_NO_WAIT, &res);
	start_mark_clear();

	if ((res.status == PNP_CARD_OK) || (res.status == PNP_CARD_NO_FILE)) {
		LOG_INF("payload file hidden%s",
			(res.status == PNP_CARD_NO_FILE) ? ": there was none" : "");
		return res.status;
	}

	LOG_ERR("payload file not hidden: status %d, error %d", (int)res.status, res.err);

	return res.status;
}

static enum pnp_card_status restore(void)
{
	struct pnp_card_result res;

	/*
	 * The registers of the statement go in place for the write. Only this
	 * thread steps the machine and reads its image, and it is in here, so
	 * nothing sees the image until the machine's own registers are back.
	 */
	if (head_kept) {
		head_exchange();
	}

	start_mark_valid();
	pnp_card_write(CARD_DISK, CARD_MOUNT, CARD_PATH, image, payload_len, PNP_CARD_REPLACE,
		       K_NO_WAIT, &res);
	start_mark_clear();

	if (head_kept) {
		head_exchange();
		head_kept = false;
	}

	if (res.status == PNP_CARD_OK) {
		LOG_INF("payload file restored: %zu bytes", payload_len);
		return res.status;
	}

	LOG_ERR("payload file not restored: status %d, error %d", (int)res.status, res.err);

	return res.status;
}

static void seed_hide(void)
{
	struct pnp_card_result res;

	start_mark_valid();
	pnp_card_remove(CARD_DISK, CARD_MOUNT, SEED_PATH, K_NO_WAIT, &res);
	start_mark_clear();
	seed_status = res.status;

	if ((res.status == PNP_CARD_OK) || (res.status == PNP_CARD_NO_FILE)) {
		LOG_INF("seed file hidden%s",
			(res.status == PNP_CARD_NO_FILE) ? ": there was none" : "");
		return;
	}

	LOG_ERR("seed file not hidden: status %d, error %d", (int)res.status, res.err);
}

/* The seed that the firmware holds, in place of any seed file. */
static void seed_write(enum write_intent what)
{
	struct pnp_card_result res;
	size_t len;
	const uint8_t *const bytes = start_seed_bytes(&len);

	start_mark_valid();
	pnp_card_write(CARD_DISK, CARD_MOUNT, SEED_PATH, bytes, len, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);
	start_mark_clear();
	seed_status = res.status;

	if (res.status == PNP_CARD_OK) {
		start_seed_written();
		LOG_INF("seed file written for the %s: %zu bytes", intent_name(what), len);
		return;
	}

	LOG_ERR("seed file not written for the %s: status %d, error %d", intent_name(what),
		(int)res.status, res.err);
}

/*
 * A first seed, where the card has no seed file or an empty one. Returns false
 * where the read found no seed but the firmware may no longer write: the seed
 * is then still to be written.
 */
static bool seed_first(void)
{
	struct pnp_card_result res;

	pnp_card_read_head(CARD_DISK, CARD_MOUNT, SEED_PATH, &seed_head, sizeof(seed_head), &res);
	seed_status = res.status;
	if (((res.status == PNP_CARD_OK) && (res.len == 0U)) || (res.status == PNP_CARD_NO_FILE)) {
		if (!start_write_allowed()) {
			return false;
		}

		seed_write(WRITE_FIRST);
		return true;
	}

	if (res.status == PNP_CARD_OK) {
		LOG_INF("first seed dropped: the card has a seed file");
		return true;
	}

	LOG_ERR("first seed dropped: seed file not read: status %d, error %d", (int)res.status,
		res.err);

	return true;
}

/* Whether a call's status says that the card or its volume cannot be had. */
static bool no_card(const enum pnp_card_status status)
{
	return (status == PNP_CARD_NO_CARD) || (status == PNP_CARD_NO_VOLUME);
}

/*
 * An earlier card call of the same flush found no card or no volume: the
 * loot call is not made, and the pending bytes are dropped and logged with
 * that status, whether or not the bytes are due, whether or not the flush
 * would write the loot at all, and whether or not the predicate still holds
 * (the earlier call already found no card; a later call would only wait out
 * the card's time-outs again). The dropped count is logged with them.
 */
static void loot_drop_no_card(enum pnp_card_status earlier)
{
	const uint8_t *bytes;
	int64_t taken_ms;
	uint32_t dropped;
	size_t n;

	if (!start_loot_pending()) {
		return;
	}

	dropped = start_loot_dropped_take();
	n = start_loot_take(&bytes, &taken_ms);

	if (dropped != 0U) {
		LOG_WRN("loot file: %u bytes dropped: the buffer was full", dropped);
	}

	LOG_WRN("loot file: %zu bytes dropped: status %d, no card to write", n, (int)earlier);
	start_loot_written(n, taken_ms);
}

/*
 * Appends the pending bytes to the loot file when they are due, or whatever
 * their age with @p force. Writes the dropped count with them. The predicate
 * is asked again before the call when an earlier call of the same flush was
 * made: where it now says no, the bytes stay pending for a later flush.
 * Returns whether it made a card call.
 */
static bool write_loot(bool lend_owed, bool force, bool called)
{
	const uint8_t *bytes;
	int64_t taken_ms;
	size_t n;
	uint32_t dropped;
	struct pnp_card_result res;

	if (!start_loot_pending()) {
		return false;
	}

	if (!force && !start_loot_due(lend_owed)) {
		return false;
	}

	if (called && !start_write_allowed()) {
		/* The predicate failed during an earlier call: keep the bytes as they are. */
		return false;
	}

	dropped = start_loot_dropped_take();
	n = start_loot_take(&bytes, &taken_ms);

	if (dropped != 0U) {
		LOG_WRN("loot file: %u bytes dropped: the buffer was full", dropped);
	}

	if (n == 0U) {
		return false;
	}

	start_mark_valid();
	pnp_card_write(CARD_DISK, CARD_MOUNT, LOOT_PATH, bytes, n, PNP_CARD_APPEND, K_NO_WAIT,
		       &res);
	start_mark_clear();

	if (res.status == PNP_CARD_OK) {
		LOG_INF("loot file: %zu bytes appended", n);
	} else if (res.status == PNP_CARD_FULL) {
		LOG_ERR("loot file not appended in full: status %d, error %d, %zu of %zu bytes "
			"kept",
			(int)res.status, res.err, res.len, n);
	} else {
		LOG_ERR("loot file not appended: status %d, error %d", (int)res.status, res.err);
	}

	start_loot_written(n, taken_ms);

	return true;
}

/* Returns whether it made a card call, whatever the call returned. */
bool start_write_flush(bool lend_owed, bool force, bool loot)
{
	const enum write_intent what = intent;
	enum write_intent seed_what;
	enum pnp_card_status earlier = PNP_CARD_OK;
	bool called = false;
	bool made;

	if (((what == WRITE_NONE) && (seed_intent == WRITE_NONE) && !start_loot_pending()) ||
	    !start_write_allowed() || !card_owned()) {
		return false;
	}

	if (what != WRITE_NONE) {
		enum pnp_card_status status;

		/* Made once, whatever the card call returns. */
		intent = WRITE_NONE;
		status = (what == WRITE_ABSENT) ? hide() : restore();
		called = true;

		if (no_card(status)) {
			earlier = status;
			if (seed_intent != WRITE_NONE) {
				LOG_WRN("seed file's %s dropped: no card to write",
					intent_name(seed_intent));
				seed_intent = WRITE_NONE;
			}
		}
	}

	seed_what = seed_intent;
	if ((seed_what == WRITE_NONE) || ((seed_what == WRITE_FIRST) && !start_keys_up()) ||
	    (called && !start_write_allowed())) {
		/* No seed call now. */
	} else {
		/* Made once, as the payload file's work. */
		seed_intent = WRITE_NONE;
		seed_status = PNP_CARD_OK;

		if (seed_what == WRITE_ABSENT) {
			seed_hide();
		} else if (seed_what == WRITE_PRESENT) {
			seed_write(WRITE_PRESENT);
		} else if (!seed_first()) {
			/* Read but not written: the next flush that may write reads again. */
			seed_intent = WRITE_FIRST;
		}

		called = true;
		if (no_card(seed_status)) {
			earlier = seed_status;
		}
	}

	if (earlier != PNP_CARD_OK) {
		/* Not a loot write: the bytes are dropped, also on a look again. */
		loot_drop_no_card(earlier);
	} else if (loot) {
		made = write_loot(lend_owed, force, called);
		called = called || made;
	}

	return called;
}
