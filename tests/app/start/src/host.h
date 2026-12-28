/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The USB host of the test: it drives Zephyr's virtual host controller through
 * the controller interface, one transfer at a time, from the test's thread.
 * The virtual bus loses its packets to a transfer that no device answers, so
 * the host never has a transfer queued while the device leaves the bus or
 * while the host resets it. Where the flow takes the device off the bus, the
 * test wraps usbd_disable() and pnp_usb_early_disconnect() at link time: the
 * wraps stop the host, take its transfer back, wait for it and only then call
 * the real function. The host starts again when the device connects again.
 * The test also wraps pnp_usb_keyboard_send(), to record when the flow submits
 * each report that the keyboard accepts and to refuse submits with errors,
 * from a list or without end, recording apart the time and the report of each
 * refused call, and pnp_usb_device_set_listener(), to withhold a message of the
 * device stack from the flow and to hand the flow one that the stack does not
 * send here.
 *
 * The host reaches the drive over bulk pipes, with the Bulk-Only Transport of
 * bot.c. Further wraps record what the flow's thread does: each look, through
 * the one call of pnp_usb_keyboard_suspended() that every look makes, each
 * lend, withdraw, wait for a pause of the host, presentation and removal of a
 * set, and each write and removal of a file on the card and each read of one
 * file's head alone, with the file that each took. They record these calls
 * of the card worker as well, with the thread that made each, and the stack
 * that the worker had used when its lend returned. The wrap of
 * pnp_usb_device_present() can also fail the flow's next presentation.
 */

#ifndef TEST_APP_START_HOST_H_
#define TEST_APP_START_HOST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd_msg.h>

#include "bot.h"

/* The address that the host gives the device. */
#define HOST_ADDRESS 4U

/*
 * The refused submits that the record keeps, the latest ones: more than a
 * case's refusal without end makes in its standstill, one try a tick.
 */
#define HOST_REFUSED_MAX 1024U

/*
 * A report that the host received, with the uptime at which it came; in the
 * record of the refused submits, a report that the flow submitted, with the
 * uptime of its call.
 */
struct host_report {
	int64_t ms;
	uint8_t data[8];
};

/* What the wraps saw of the flow's disconnects. */
struct host_disconnects {
	/* usbd_disable() calls. */
	uint32_t disables;
	/* pnp_usb_early_disconnect() calls. */
	uint32_t early;
	/* Uptime at the latest call, when the wrap was entered. */
	int64_t called_ms;
	/* Uptime of the latest real call, once the host had stopped. */
	int64_t real_ms;
	/* A transfer that a wrap took back did not come back. */
	bool stuck;
};

/*
 * The host's longest bulk transfer, a multiple of the bulk packet size. Its
 * buffers come from a heap of CONFIG_UHC_BUF_POOL_SIZE bytes that keeps its
 * own records in those bytes, so the host moves at most half of the pool at a
 * time.
 */
#define HOST_XFER_MAX 512U

/* What the flow's thread or the card worker called, recorded by the wraps. */
enum host_call_kind {
	/* pnp_drive_lend(). */
	HOST_CALL_LEND,
	/* pnp_drive_withdraw(). */
	HOST_CALL_WITHDRAW,
	/* pnp_drive_wait_quiet(). */
	HOST_CALL_QUIET,
	/* pnp_usb_device_remove(). */
	HOST_CALL_REMOVE,
	/* pnp_usb_device_present(), also one that the wrap failed. */
	HOST_CALL_PRESENT,
	/* pnp_card_write(); what it returned is the status of its result. */
	HOST_CALL_CARD_WRITE,
	/* pnp_card_remove(), the same. */
	HOST_CALL_CARD_REMOVE,
	/* pnp_card_read_head(), the same: the card writer's read of one byte. */
	HOST_CALL_CARD_READ_HEAD,
	HOST_CALL_KINDS,
};

/* The file that a card call took, as its record names it. */
enum host_file {
	/* Not a card call, or another path. */
	HOST_FILE_NONE,
	/* The payload's file. */
	HOST_FILE_PAYLOAD,
	/* The seed file. */
	HOST_FILE_SEED,
	/* The loot file. */
	HOST_FILE_LOOT,
};

/* The threads whose calls the wraps record. */
enum host_caller {
	/* The flow's thread: the payload's runner. */
	HOST_CALLER_FLOW,
	/* The card worker, the thread that the flow names "card". */
	HOST_CALLER_WORKER,
};

/* One call of the flow's thread or of the card worker. */
struct host_call {
	/* Uptimes at the call and at its return, and what it returned. */
	int64_t called_ms;
	int64_t returned_ms;
	int ret;
	/* At the call: the set presented, and whether the drive was lent. */
	uint32_t functions;
	bool lent;
	/* At the call: the host's storage countdown ran, with time left. */
	bool active;
	/* A card call's file, an enum host_file in one byte: the record keeps its size. */
	uint8_t file;
	/* At a read of one byte: the record of a card write was valid. */
	bool marked;
	/* The thread that made the call. */
	enum host_caller caller;
};

/* Enables the host controller. Once, before the flow starts. */
void host_init(void);

/* The thread whose looks and calls the wraps record: the flow's. */
void host_flow_thread(k_tid_t thread);

/* Waits for the device to connect, and lets the host send again. */
int host_wait_connect(k_timeout_t timeout);

/* Waits for the device to leave the bus. */
int host_wait_removed(k_timeout_t timeout);

/* The uptimes of the latest connect and of the latest removal of the device. */
int64_t host_connect_ms(void);
int64_t host_removed_ms(void);

/*
 * After the early connect: resets the bus, gives the device its address and
 * sends a request for the device descriptor, which the device keeps.
 */
void host_keep_request(void);

/* Waits for the kept request: 0 with the descriptor, or the transfer's error. */
int host_kept_result(struct usb_device_descriptor *desc, k_timeout_t timeout);

/* Takes the host's transfer back and waits for it; the host may send again. */
void host_take_back(void);

/* Resets the bus, with nothing queued: the device returns to address 0. */
void host_reset(void);

/* With nothing queued: resets the bus, reads the descriptor, sets the address. */
void host_enumerate(struct usb_device_descriptor *desc);

/*
 * With nothing queued: suspends the bus, and waits for the device to see it.
 * A suspended bus has no frames, and a transfer that the host takes back
 * comes back only at a frame.
 */
void host_suspend(void);

/* Resumes the bus, and waits for the device to see it. */
void host_resume(void);

/* Waits for a connect of the device stack, then enumerates the device. */
void host_attach(struct usb_device_descriptor *desc);

/* Checks the three strings of the device against their ASCII text. */
void host_check_strings(const struct usb_device_descriptor *desc, const char *manufacturer,
			const char *product, const char *serial);

/* Reads the configuration and sets it: the set's functions join it. */
void host_configure(void);

/*
 * Requests the configuration descriptor once, and nothing else: the reply is
 * dropped, and the configuration that host_configure() read stays.
 */
void host_request_config(void);

/*
 * The uptime of the first configuration that the host set, or -1: the time at
 * which the keyboard joined it, or for the drive alone, which reports no join,
 * the time at which the host sent the request.
 */
int64_t host_first_config_ms(void);

/* The uptime at which the host sent its latest SET_CONFIGURATION. */
int64_t host_config_ms(void);

/*
 * The uptime of the flow's first look once the host had sent its latest
 * SET_CONFIGURATION, or -1 while none has come. The configuration's message
 * wakes the flow, so the look that finds the set configured comes at once
 * after this one, when this one came too early to find it.
 */
int64_t host_configured_look_ms(void);

/*
 * The interfaces of the configuration that host_configure() read: copies up to
 * @p max of their classes, and returns their number.
 */
size_t host_interface_classes(uint8_t *classes, size_t max);

/* Sends the keyboard the host's lock LEDs with SET_REPORT on the control endpoint. */
void host_set_leds(uint8_t leds);

/* Sends the keyboard the host's lock LEDs as an output report on its interrupt OUT endpoint. */
void host_send_leds(uint8_t leds);

/*
 * The uptime at which the flow submitted its first report, of those that the
 * keyboard accepted, at or after @p from_ms; -1 when it submitted none.
 */
int64_t host_first_submit_ms(int64_t from_ms);

/*
 * The uptime at which the flow submitted report @p index, counted from 0, of
 * those that the keyboard accepted; -1 when it submitted fewer.
 */
int64_t host_submit_ms(size_t index);

/* The flow's submits that the keyboard accepted so far. */
size_t host_submit_count(void);

/*
 * The flow's next @p count submits, counted from this call, return the
 * errors of @p errs in turn instead of reaching the keyboard; a 0 lets that
 * submit through. Every submit after them passes, unless the case calls
 * host_refuse_repeat().
 */
void host_refuse_submits(const int *errs, size_t count);

/*
 * Every submit after the list of host_refuse_submits() returns the list's
 * last entry, without end: an error refuses them all, a 0 lets them through.
 */
void host_refuse_repeat(void);

/*
 * Copies the latest of the flow's submits that the wrap refused, at most @p max
 * and at most the HOST_REFUSED_MAX that the record keeps, oldest first, each
 * with the uptime of its call and its report. Returns how many the wrap
 * refused in all. @p out may be NULL when @p max is 0.
 */
size_t host_refused(struct host_report *out, size_t max);

/* The next message of @p type that the device stack sends does not reach the flow. */
void host_withhold_message(enum usbd_msg_type type);

/* The messages withheld from the flow so far. */
uint32_t host_withheld(void);

/*
 * Hands the flow's listener an error of the controller, which no case of the
 * suite causes on the virtual controller, and returns once the listener has
 * run.
 */
void host_udc_error(void);

/* Forgets the reports received so far. */
void host_clear_reports(void);

/*
 * Polls the keyboard's endpoint until @p count reports in all have come since
 * host_clear_reports(), until @p until_ms, or until a wrap stops the host.
 *
 * @retval 0 The reports have come.
 * @retval -ETIMEDOUT @p until_ms passed.
 * @retval -ECANCELED The device is leaving the bus.
 */
int host_poll(size_t count, int64_t until_ms);

/* The reports received since host_clear_reports(); returns their number. */
size_t host_reports(const struct host_report **reports);

/* What the wraps have seen. */
void host_disconnects(struct host_disconnects *out);

/*
 * The drive's logical unit in the configuration that host_configure() read:
 * its bulk endpoints, over the host's pipes.
 */
void host_drive_lun(struct bot_lun *lun);

/*
 * Reads the drive's first block again and again, each command at once after
 * the one before, until a command fails or the device leaves the bus. Returns
 * the commands that passed.
 */
uint32_t host_drive_read_on(struct bot_lun *lun);

/*
 * The uptime at which the host sent its latest command block to the drive, and
 * at which the status that ended a command came last, or -1 before the first.
 */
int64_t host_drive_sent_ms(void);
int64_t host_drive_done_ms(void);

/*
 * Copies up to @p max of the calls of @p kind that the flow's thread and the
 * card worker made, oldest first, and returns their number, which may be
 * larger than @p max.
 */
size_t host_calls(enum host_call_kind kind, struct host_call *out, size_t max);

/*
 * The stack that the card worker had used when its lend returned, and the
 * stack's size: the worker ends after its lend without a release of the disk.
 * Returns false before a lend of the worker has returned.
 */
bool host_worker_stack(size_t *used, size_t *size);

/*
 * The flow's next pnp_usb_device_present() returns @p err without reaching the
 * device library, so nothing is presented; the presentations after it go on
 * as usual.
 */
void host_fail_present(int err);

/*
 * The flow's looks from @p from_ms to @p to_ms: returns their number, and in
 * @p gap_max the longest time without a look, from @p from_ms to the first,
 * between two of them, or from the last to @p to_ms.
 */
size_t host_looks(int64_t from_ms, int64_t to_ms, int64_t *gap_max);

/* The test's own removal of the set, once the payload has ended: the drive is withdrawn first. */
void host_down(void);

/* After a case: takes everything back and the device off the bus, without asserting. */
void host_cleanup(void);

#endif /* TEST_APP_START_HOST_H_ */
