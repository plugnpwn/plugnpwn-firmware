/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The card worker: one thread per start of the chip, which does its jobs in
 * order and then ends.
 *
 * The first job, after a power-on only, reads the payload file whole and the
 * seed file's first bytes, and signals; the card library gives the card back
 * before it returns. Both files come in one session of the card: each session
 * initialises the card anew, and the start's deadline leaves no time for a
 * second session. A card that is there and fails its initialisation quickly
 * is tried once more inside the session, so it takes the time of two tries
 * before the read reports no card. The flow waits for the signal in short
 * slices and reads the early connect's status after each, so that the read
 * ends in time for a request of the host that the device keeps unanswered. A
 * result that comes after the deadline is dropped, and the worker goes on to
 * its next job when the read ends.
 *
 * The second job waits, without polling, for the runner's one word: lend the
 * card for the first presentation, or end. A word given while the read still
 * runs is taken up when the read has ended. On a lend the worker lends the
 * card once, keeps the result, marks the lend ended and wakes the runner. The
 * runner waits for that end under the start's deadline before the first
 * presentation, and without a deadline before a lend of its own, before it
 * carries out a statement on the payload's file and before it takes a set off
 * the bus. A look makes no card call while that lend runs. The waits without
 * a deadline last as long as the lend: one try of the card's initialisation
 * takes, at worst, the SD stack's whole wait for a card that never becomes
 * ready, about ten seconds, and is then not tried again. A second try follows
 * only a first that failed in less than CONFIG_PNP_CARD_INIT_RETRY_MS, so the
 * longest lend, and with it the longest of these waits and the longest time
 * for which the worker holds the card's token, grows by less than that bound.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/usb_early.h>

#include "start_priv.h"

/*
 * The worker carries the read and then the lend, and both initialise the
 * card. In emulation, against a test disk in RAM, the read of both files used
 * at most 440 bytes of the stack, and a lend without a read at most 312, or
 * 328 with the log's warning before a second try of the card's
 * initialisation. On the board the SD stack's initialisation of the card comes
 * on top of either: the first run on the board has to confirm that the size
 * leaves room for it.
 */
#define CARD_STACK_SIZE 2048

/* Preemptible and one below the runner, which is the main thread. */
#define CARD_PRIO K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY + 1)

/* The host waits this long for the first data packet of a request. */
#define REQUEST_ANSWER_MS 500

/* The longest wait between two reads of the early connect's status. */
#define SLICE_MS 10

/* The read has ended, and its result is kept. */
#define WORKER_READ_DONE BIT(0)
/* The runner's word. */
#define WORKER_WORD_LEND BIT(1)
#define WORKER_WORD_END  BIT(2)
/* The lend has ended, and its result is kept. */
#define WORKER_LEND_DONE BIT(3)

BUILD_ASSERT(CONFIG_MAIN_THREAD_PRIORITY >= 0, "the runner must be preemptible");

static K_THREAD_STACK_DEFINE(card_stack, CARD_STACK_SIZE);
static struct k_thread card_thread;
static struct pnp_card_result card_result;
/* The seed file's first bytes and the result of their read: the read's too. */
static uint8_t seed_head[SEED_MAX];
static struct pnp_card_result seed_result;
static int lend_result;

/*
 * The worker writes a result before it posts the bit that tells of it, and
 * the runner reads a result only after a wait or a test of the event object
 * has returned that bit. Both calls take the object's lock, which orders the
 * write before the read; no bit is ever cleared, and a result never changes
 * once its bit is posted. The read's bit tells of both files.
 */
static K_EVENT_DEFINE(worker_events);

/* The worker's start, from which the deadline of the start runs. */
static int64_t worker_start;

/* The runner's own record: the word was lend, and the lend's result is taken. */
static bool lend_asked;
static bool lend_taken;

static void card_entry(void *p1, void *p2, void *p3)
{
	const bool read = (uintptr_t)p1 != 0U;
	uint32_t word;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (read) {
		pnp_card_read_with_head(CARD_DISK, CARD_MOUNT, CARD_PATH, SEED_PATH, seed_head,
					sizeof(seed_head), &card_result, &seed_result);
		(void)k_event_post(&worker_events, WORKER_READ_DONE);
	}

	word = k_event_wait(&worker_events, WORKER_WORD_LEND | WORKER_WORD_END, false, K_FOREVER);
	if ((word & WORKER_WORD_LEND) == 0U) {
		return;
	}

	/* The read has given the card's token back, and the runner makes no card call now. */
	lend_result = pnp_drive_lend(K_NO_WAIT);
	(void)k_event_post(&worker_events, WORKER_LEND_DONE);
	start_post_card();
}

int64_t start_card_begin(bool read)
{
	worker_start = k_uptime_get();

	(void)k_thread_create(&card_thread, card_stack, K_THREAD_STACK_SIZEOF(card_stack),
			      card_entry, (void *)(uintptr_t)(read ? 1U : 0U), NULL, NULL,
			      CARD_PRIO, 0, K_NO_WAIT);
	(void)k_thread_name_set(&card_thread, "card");

	return worker_start;
}

/*
 * The deadline of the start: the cap from the worker's start, or earlier for
 * a request that the device keeps and that came after the latest bus reset. A
 * request from before the latest reset is stale: the host asks again.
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

/* Waits for @p bit until the deadline of the start; true once the worker has posted it. */
static bool deadline_wait(int64_t read_start, uint32_t bit)
{
	for (;;) {
		/* Read again after each slice: a newer request moves the deadline. */
		const int64_t deadline = card_deadline(read_start);
		const int64_t now = k_uptime_get();

		if (now >= deadline) {
			return false;
		}

		if (k_event_wait(&worker_events, bit, false,
				 K_TIMEOUT_ABS_MS(MIN(now + SLICE_MS, deadline))) != 0U) {
			return true;
		}
	}
}

bool start_card_wait(int64_t read_start, struct pnp_card_result *res)
{
	if (!deadline_wait(read_start, WORKER_READ_DONE)) {
		return false;
	}

	*res = card_result;

	return true;
}

/* After start_card_wait() returned true: the runner has seen the read's bit. */
const uint8_t *start_card_seed(struct pnp_card_result *res)
{
	*res = seed_result;

	return seed_head;
}

/* The runner gives its word once per start of the chip. */
void start_card_word(bool lend)
{
	lend_asked = lend;
	(void)k_event_post(&worker_events, lend ? WORKER_WORD_LEND : WORKER_WORD_END);
}

/* Until the lend has ended or the start's deadline has passed; at once without a lend. */
void start_card_lend_wait_deadline(void)
{
	if (lend_asked) {
		(void)deadline_wait(worker_start, WORKER_LEND_DONE);
	}
}

/*
 * Until the lend has ended: the card's own time-outs bound it. A second try of
 * the card's initialisation comes only after a first that failed in less than
 * CONFIG_PNP_CARD_INIT_RETRY_MS, so the longest wait grows by less than that
 * bound. At once without a lend.
 */
void start_card_lend_wait(void)
{
	if (lend_asked) {
		(void)k_event_wait(&worker_events, WORKER_LEND_DONE, false, K_FOREVER);
	}
}

/* A lend of the worker is asked and has not ended. */
bool start_card_lending(void)
{
	return lend_asked && (k_event_test(&worker_events, WORKER_LEND_DONE) == 0U);
}

/* The result of the worker's lend, once it has ended: true, and only once. */
bool start_card_lend_result(int *err)
{
	if (!lend_asked || lend_taken || (k_event_test(&worker_events, WORKER_LEND_DONE) == 0U)) {
		return false;
	}

	lend_taken = true;
	*err = lend_result;

	return true;
}
