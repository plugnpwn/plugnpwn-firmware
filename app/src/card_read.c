/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The card read and its deadline. A thread of its own reads the payload file
 * whole and signals; the card library gives the card back before it returns.
 * The flow waits for the signal in short slices and reads the early connect's
 * status after each, so that the read ends in time for a request of the host
 * that the device keeps unanswered. A result that comes after the deadline is
 * dropped: the thread finishes on its own, and nothing else touches the card
 * or its buffer.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/card.h>
#include <plugnpwn/usb_early.h>

#include "start_priv.h"

#define CARD_DISK  "SD"
#define CARD_MOUNT "/SD:"
#define CARD_PATH  CARD_MOUNT "/inject.bin"

/*
 * Measured in emulation, the FAT mount and read of a test disk use 368 bytes.
 * On the board the SD stack's initialisation of the card comes on top. The
 * size is expected to leave room for it, which the first run on the board has
 * to confirm.
 */
#define CARD_STACK_SIZE 2048

/* Preemptible and one below the runner, which is the main thread. */
#define CARD_PRIO K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY + 1)

/* The host waits this long for the first data packet of a request. */
#define REQUEST_ANSWER_MS 500

/* The longest wait between two reads of the early connect's status. */
#define SLICE_MS 10

BUILD_ASSERT(CONFIG_MAIN_THREAD_PRIORITY >= 0, "the runner must be preemptible");

static K_THREAD_STACK_DEFINE(card_stack, CARD_STACK_SIZE);
static struct k_thread card_thread;
static struct pnp_card_result card_result;
static K_SEM_DEFINE(card_done, 0, 1);

static void card_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pnp_card_read(CARD_DISK, CARD_MOUNT, CARD_PATH, &card_result);
	k_sem_give(&card_done);
}

int64_t start_card_begin(void)
{
	const int64_t start = k_uptime_get();

	(void)k_thread_create(&card_thread, card_stack, K_THREAD_STACK_SIZEOF(card_stack),
			      card_entry, NULL, NULL, NULL, CARD_PRIO, 0, K_NO_WAIT);
	(void)k_thread_name_set(&card_thread, "card");

	return start;
}

/*
 * The deadline of the read: the cap from its start, or earlier for a request
 * that the device keeps and that came after the latest bus reset. A request
 * from before the latest reset is stale: the host asks again.
 */
static int64_t card_deadline(int64_t read_start)
{
	int64_t deadline = read_start + CONFIG_PNP_START_CARD_CAP_MS;
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&status);
	if (status.kept && (status.kept_ms != 0U) && (status.kept_ms >= status.last_reset_ms)) {
		deadline = MIN(deadline, (int64_t)status.kept_ms + REQUEST_ANSWER_MS -
						 CONFIG_PNP_START_ANSWER_MARGIN_MS);
	}

	return deadline;
}

bool start_card_wait(int64_t read_start, struct pnp_card_result *res)
{
	for (;;) {
		/* Read again after each slice: a newer request moves the deadline. */
		const int64_t deadline = card_deadline(read_start);
		const int64_t now = k_uptime_get();

		if (now >= deadline) {
			return false;
		}

		if (k_sem_take(&card_done, K_TIMEOUT_ABS_MS(MIN(now + SLICE_MS, deadline))) == 0) {
			*res = card_result;
			return true;
		}
	}
}
