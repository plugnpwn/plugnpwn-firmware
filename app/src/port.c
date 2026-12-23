/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The machine's port: what a payload does, carried out on the device.
 * A report of a persona with the keyboard waits until the host can
 * take it, however long that takes: the keyboard configured, the bus
 * awake and the hold-off passed. It then waits until it has finished,
 * and goes again when the keyboard library reports it cancelled rather
 * than taken. Without the keyboard a report is dropped at once. An
 * attack mode statement presents its persona. The LED commands and
 * flags go to the status LED, and the current persona answers
 * the reserved variables that describe it. The storage state answers the
 * storage time-out with the time left and the storage activity, and takes a
 * write of the time-out.
 *
 * A save and a restore of the attack mode go to the slot that keeps one.
 *
 * A hide and a restore of the payload's file go to the card writer, which
 * writes at once when it may and keeps the request otherwise.
 *
 * The host's request count reads as the value the payload wrote last, plus the
 * host's requests for the configuration descriptor since, and stops at the
 * largest value of the variable.
 *
 * The button's press variable is the application's: every read answers it, a
 * press that counts sets it, and the payload's write stores its value.
 *
 * The seed answers $_RANDOM_SEED, and every draw of the machine, a random
 * value or a gap while jitter is on, comes from the seed's one generator. The
 * port tells the card writer whether its last report, if any, let every key go.
 *
 * The lock state answers the host's lock keys, their saved state and whether
 * the host has reported them, which the payload only reads, and a save of the
 * lock keys copies the state to the saved state. A restore needs nothing of
 * the port beyond those reads: the machine strikes the keys itself. A wait of
 * the payload is only logged: the runner's looks deliver its events.
 *
 * The exfil statement appends its two bytes to the exfiltration buffer, and
 * a buffer that it leaves full is written now. A write of $_EXFIL_MODE_ENABLED
 * turns the capture of the lock keys on, and a write of 0 that finds it on
 * ends it, the buffer's bytes then being written now if any are pending.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* $_HOST_CONFIGURATION_REQUEST_COUNT. */
#define RESERVED_REQUEST_COUNT 0x429FU

/* The reserved variables that describe the identity: $_CURRENT_VID, _PID and _ATTACKMODE. */
#define RESERVED_CURRENT_VID        0x429BU
#define RESERVED_CURRENT_PID        0x429CU
#define RESERVED_CURRENT_ATTACKMODE 0x42A0U

/* The host's lock keys, their saved values and $_RECEIVED_HOST_LOCK_LED_REPLY. */
#define RESERVED_LOCK_FIRST 0x4290U
#define RESERVED_LOCK_LAST  0x4296U

/* $_STORAGE_ACTIVITY_TIMEOUT and $_STORAGE_ACTIVE. */
#define RESERVED_STORAGE_TIMEOUT 0x4298U
#define RESERVED_STORAGE_ACTIVE  0x42A4U

/* $_BUTTON_PUSH_RECEIVED. */
#define RESERVED_BUTTON_PUSH 0x4284U

/* $_RANDOM_SEED. */
#define RESERVED_RANDOM_SEED 0x42F2U

/* $_EXFIL_MODE_ENABLED. */
#define RESERVED_EXFIL_MODE 0x4297U

BUILD_ASSERT(PNP_VM_REPORT_SIZE == PNP_USB_KEYBOARD_REPORT_SIZE,
	     "the machine's reports must be the keyboard's");

static const uint8_t empty_report[PNP_VM_REPORT_SIZE];

/*
 * The last report submitted let every key go; so does the state before the
 * first. The card writer asks it too: a first seed waits while a key is down.
 */
static bool last_empty = true;

/*
 * The request count as the payload wrote it last, and the library's count at
 * that write. Both stay 0 until the first write: the count starts at the boot.
 */
static uint16_t request_written;
static uint32_t request_base;

static bool report_is_empty(const uint8_t report[PNP_VM_REPORT_SIZE])
{
	for (size_t i = 0U; i < PNP_VM_REPORT_SIZE; i++) {
		if (report[i] != 0U) {
			return false;
		}
	}

	return true;
}

/*
 * The first wait of a report: until the keyboard is ready, the bus awake and
 * the hold-off passed. Returns false when an end is requested.
 */
static bool report_wait_host(void)
{
	int64_t deadline;

	start_look();
	while (!start_requested()) {
		if (start_keyboard_can_send(&deadline)) {
			return true;
		}

		start_wait(deadline);
	}

	return false;
}

/*
 * The second wait: until the report has finished. Returns what the keyboard
 * library reports of it, or -EAGAIN when an end is requested first.
 */
static int report_wait_finished(void)
{
	int err = pnp_usb_keyboard_wait_sent(K_NO_WAIT);

	while ((err == -EAGAIN) && !start_requested()) {
		start_wait(START_NO_DEADLINE);
		err = pnp_usb_keyboard_wait_sent(K_NO_WAIT);
	}

	return err;
}

static void port_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	int err;

	ARG_UNUSED(ctx);

	/*
	 * No identity yet, OFF, the drive alone, the device armed, or an end that
	 * waits to be carried out.
	 */
	if (!start_keyboard_presented() || start_requested()) {
		return;
	}

	for (;;) {
		if (!report_wait_host()) {
			return;
		}

		err = pnp_usb_keyboard_send(report);
		if ((err == -EACCES) || (err == -EPERM)) {
			/* The keyboard left the configuration, or the bus suspended. */
			continue;
		}

		if (err != 0) {
			/* No state to wait for: the report is lost. */
			LOG_WRN("report dropped (%d)", err);
			return;
		}

		last_empty = report_is_empty(report);
		start_led_injecting(true);
		err = report_wait_finished();
		start_led_injecting(false);
		if (err != -ECANCELED) {
			return;
		}

		/* Reported cancelled: it goes again once the host can take it. */
		LOG_WRN("report cancelled: sending it again");
	}
}

static void port_led(void *ctx, enum pnp_vm_led led)
{
	ARG_UNUSED(ctx);

	start_led_user(led);
}

/* The exfil statement: the value's two bytes; a buffer that it leaves full is written now. */
static void port_exfil(void *ctx, uint16_t value)
{
	ARG_UNUSED(ctx);

	if (start_loot_exfil(value)) {
		start_usb_write();
	}
}

static void port_attackmode(void *ctx, const struct pnp_vm_attackmode *mode)
{
	struct start_identity id;

	ARG_UNUSED(ctx);

	start_identity_from(mode, &id);
	start_present(&id, START_WAIT_STATEMENT);
}

/*
 * The value the payload wrote last, plus the host's requests for the
 * configuration descriptor since, up to the variable's largest value.
 */
static uint16_t request_count(void)
{
	/* In 32 bits, the difference stays right across a wrap of the library's count. */
	const uint32_t since = pnp_usb_early_request_count() - request_base;

	if (since >= (uint32_t)(UINT16_MAX - request_written)) {
		return UINT16_MAX;
	}

	return (uint16_t)(request_written + since);
}

static bool port_reserved_get(void *ctx, uint16_t id, uint16_t *value)
{
	uint16_t vid;
	uint16_t pid;
	/* OFF, with both ids 0, before the first identity, under OFF and after arming. */
	const enum pnp_vm_mode mode = start_persona(&vid, &pid);

	ARG_UNUSED(ctx);

	switch (id) {
	case RESERVED_REQUEST_COUNT:
		*value = request_count();
		return true;
	case RESERVED_CURRENT_ATTACKMODE:
		*value = (uint16_t)mode;
		return true;
	case RESERVED_CURRENT_VID:
		/* The register form, as an attack mode statement hands it over. */
		*value = BSWAP_16(vid);
		return true;
	case RESERVED_CURRENT_PID:
		*value = BSWAP_16(pid);
		return true;
	case RESERVED_STORAGE_TIMEOUT:
		/* The time left, which the countdown moves between two reads. */
		*value = start_storage_left();
		return true;
	case RESERVED_STORAGE_ACTIVE:
		*value = start_storage_active() ? 1U : 0U;
		return true;
	case RESERVED_BUTTON_PUSH:
		*value = start_button_push();
		return true;
	case RESERVED_RANDOM_SEED:
		/* A read with no seed yet makes one. */
		*value = start_seed_value();
		return true;
	default:
		break;
	}

	if ((id >= RESERVED_LOCK_FIRST) && (id <= RESERVED_LOCK_LAST)) {
		*value = start_locks_read((uint16_t)(id - RESERVED_LOCK_FIRST));
		return true;
	}

	/* The machine's own value: the LED flags among them. */
	return false;
}

static void port_reserved_set(void *ctx, uint16_t id, uint16_t value)
{
	ARG_UNUSED(ctx);

	if (id == RESERVED_REQUEST_COUNT) {
		/* The count goes on from the value written. */
		request_written = value;
		request_base = pnp_usb_early_request_count();
	}

	start_led_flag(id, value);

	if (id == RESERVED_STORAGE_TIMEOUT) {
		/* Also a write of the value that the variable holds. */
		start_storage_timeout(value);
	}

	if (id == RESERVED_BUTTON_PUSH) {
		start_button_push_set(value);
	}

	if (id == RESERVED_EXFIL_MODE) {
		if (value != 0U) {
			start_loot_capture_on();
		} else if (start_loot_capture_end() && start_loot_pending()) {
			start_usb_write();
		}
	}
}

/* The machine is blocked before the call; the looks deliver the events. */
static void port_wait(void *ctx, uint32_t events)
{
	ARG_UNUSED(ctx);

	LOG_DBG("wait for the events 0x%03x", events);
}

static void port_lock_save(void *ctx)
{
	ARG_UNUSED(ctx);

	start_locks_save();
}

/* A random value's draw, or a gap's: one generator for both. */
static uint32_t port_random(void *ctx, uint32_t bound)
{
	ARG_UNUSED(ctx);

	return start_seed_random(bound);
}

/* Returns once the persona has changed, if it does: the step does nothing after the call. */
static void port_mode_slot(void *ctx, enum pnp_vm_mode_slot what)
{
	ARG_UNUSED(ctx);

	if (what == PNP_VM_MODE_SLOT_SAVE) {
		start_slot_save();
	} else {
		start_slot_restore();
	}
}

/*
 * Returns once the request is written, kept, or carried out through the same
 * set entered again. No report is in flight here: port_report() returns only
 * once its report has finished, or with an end requested, which the run loop
 * carries out before the next step. So a removal of the set cancels none.
 */
static void port_payload_file(void *ctx, enum pnp_vm_payload_file what)
{
	ARG_UNUSED(ctx);

	if (what == PNP_VM_PAYLOAD_FILE_HIDE) {
		start_write_hide();
	} else {
		start_write_restore();
	}

	start_usb_write();
	start_write_keep();
}

const struct pnp_vm_port start_port = {
	.report = port_report,
	.led = port_led,
	.exfil = port_exfil,
	.attackmode = port_attackmode,
	.reserved_get = port_reserved_get,
	.reserved_set = port_reserved_set,
	.trace = NULL,
	.wait = port_wait,
	.lock_save = port_lock_save,
	.random = port_random,
	.payload_file = port_payload_file,
	.mode_slot = port_mode_slot,
};

/*
 * The flag alone, whatever set is presented: at the leave of a set the
 * keyboard's state already describes the next one, and a key that the last
 * report left down counts as down until a report lets it go.
 */
bool start_keys_up(void)
{
	return last_empty;
}

void start_release_keys(void)
{
	/* A key that stays down at the host would repeat there. */
	if (start_keyboard_presented() && !last_empty) {
		port_report(NULL, empty_report);
	}
}
