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
 * The firmware writes to the card only while a host has the device configured
 * and the bus is not suspended, and only while it owns the card: the drive is
 * not lent and no lend of the card worker runs. Nothing else holds the card
 * then, so a write does not wait for it. A write is made once, whatever it
 * returns: a failure is logged and dropped, and the payload goes on.
 *
 * A restore writes the payload as the image holds it at the statement. A step
 * of the machine changes no byte of the image but the registers of its pool,
 * which lie in the image's head, so a restore that has to wait keeps a copy of
 * the head in the buffer behind the payload, which nothing else uses, and its
 * write puts the copy in place for its duration.
 *
 * The record of a card write is valid from directly before each card call
 * until it has returned: a start that finds it valid follows a restart during
 * a write.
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
};

static enum write_intent intent = WRITE_NONE;

/* The machine's image: the buffer and its size, the payload's length and the head's. */
static uint8_t *image;
static size_t image_size;
static size_t payload_len;
static size_t head_len;

/* The buffer holds a copy of the head directly behind the payload: a restore's registers. */
static bool head_kept;

void start_write_image(uint8_t *buf, size_t size, size_t len, size_t head)
{
	image = buf;
	image_size = size;
	payload_len = len;
	head_len = head;
}

void start_write_hide(void)
{
	intent = WRITE_ABSENT;
	head_kept = false;
}

void start_write_restore(void)
{
	/* The image as it is now: registers kept for an earlier restore no longer count. */
	intent = WRITE_PRESENT;
	head_kept = false;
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
	if (intent == WRITE_NONE) {
		return;
	}

	LOG_WRN("payload file %s dropped: the host keeps the card",
		(intent == WRITE_ABSENT) ? "hide" : "restore");
	intent = WRITE_NONE;
	head_kept = false;
}

bool start_write_pending(void)
{
	return intent != WRITE_NONE;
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

static void hide(void)
{
	struct pnp_card_result res;

	start_mark_valid();
	pnp_card_remove(CARD_DISK, CARD_MOUNT, CARD_PATH, K_NO_WAIT, &res);
	start_mark_clear();

	if ((res.status == PNP_CARD_OK) || (res.status == PNP_CARD_NO_FILE)) {
		LOG_INF("payload file hidden%s",
			(res.status == PNP_CARD_NO_FILE) ? ": there was none" : "");
		return;
	}

	LOG_ERR("payload file not hidden: status %d, error %d", (int)res.status, res.err);
}

static void restore(void)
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
		return;
	}

	LOG_ERR("payload file not restored: status %d, error %d", (int)res.status, res.err);
}

/* Returns whether it made a card call, whatever the call returned. */
bool start_write_flush(void)
{
	const enum write_intent what = intent;

	if ((what == WRITE_NONE) || !start_write_allowed() || !card_owned()) {
		return false;
	}

	/* Made once, whatever the card call returns. */
	intent = WRITE_NONE;

	if (what == WRITE_ABSENT) {
		hide();
	} else {
		restore();
	}

	return true;
}
