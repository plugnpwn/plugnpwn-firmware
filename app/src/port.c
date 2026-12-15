/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The machine's port: what a payload does, carried out on the device. A report
 * goes to the keyboard once the host has it configured, and the port waits for
 * the host to take it. An attack mode statement presents its identity. The LED
 * commands and flags go to the status LED, and the current identity answers
 * the reserved variables that describe it.
 *
 * The suspend limit is kept here as well: a work item reads the bus state
 * every 10 ms while the payload runs, from the keyboard's first configuration
 * on, and stops the payload when a suspend lasts too long.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* The reserved variables that describe the identity: $_CURRENT_VID, _PID and _ATTACKMODE. */
#define RESERVED_CURRENT_VID        0x429BU
#define RESERVED_CURRENT_PID        0x429CU
#define RESERVED_CURRENT_ATTACKMODE 0x42A0U

/* The host's lock keys, their saved values and $_RECEIVED_HOST_LOCK_LED_REPLY. */
#define RESERVED_LOCK_FIRST 0x4290U
#define RESERVED_LOCK_LAST  0x4296U

/* How often a wait reads the bus state again. */
#define SLICE_MS 10

/* How long a cancelled report's completion may take to come back. */
#define CANCEL_MS 1000

BUILD_ASSERT(PNP_VM_REPORT_SIZE == PNP_USB_KEYBOARD_REPORT_SIZE,
	     "the machine's reports must be the keyboard's");

static const uint8_t empty_report[PNP_VM_REPORT_SIZE];

/*
 * The time-outs of the reports' wait. They add up over reports that the host
 * does not take, so that a host which configures the keyboard and never polls
 * it meets the give-up, and start again when a report is taken. A report that
 * completes as the keyboard leaves the configuration may not have been taken:
 * it leaves the count as it is.
 */
static unsigned int report_timeouts;

/* The last report submitted let every key go; so does the state before the first. */
static bool last_empty = true;

/* The suspend limit's watch: the poll runs, and once it has ended it never starts again. */
static atomic_t watching;
static atomic_t watch_ended;
static bool suspend_seen;
static int64_t suspend_from;

static bool report_is_empty(const uint8_t report[PNP_VM_REPORT_SIZE])
{
	for (size_t i = 0U; i < PNP_VM_REPORT_SIZE; i++) {
		if (report[i] != 0U) {
			return false;
		}
	}

	return true;
}

/* Waits for the report in flight; a host that never takes it counts as a time-out. */
static void report_finish(void)
{
	int64_t from = k_uptime_get();

	while (pnp_usb_keyboard_wait_sent(K_MSEC(SLICE_MS)) == -EAGAIN) {
		const int64_t now = k_uptime_get();

		if (pnp_usb_keyboard_suspended()) {
			/* A queued report leaves at the resume or at the reset. */
			from = now;
			continue;
		}

		if ((now - from) < CONFIG_PNP_START_ENUM_TIMEOUT_MS) {
			continue;
		}

		/* The reconnect, or the give-up, cancels the transfer; the next report waits. */
		(void)start_keyboard_timeout(START_WAIT_REPORT, &report_timeouts);
		if (pnp_usb_keyboard_wait_sent(K_MSEC(CANCEL_MS)) == -EAGAIN) {
			LOG_ERR("cancelled report did not complete");
		}

		LOG_WRN("report not taken by the host: lost");
		start_led_injecting(false);
		return;
	}

	start_led_injecting(false);
	if (!pnp_usb_keyboard_ready(NULL)) {
		/*
		 * A bus reset cancelled the transfer, or came after the host had
		 * taken it: the class does not tell which.
		 */
		LOG_WRN("report may be lost: the keyboard left the configuration");
		return;
	}

	report_timeouts = 0U;
}

static void port_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	int err;

	ARG_UNUSED(ctx);

	/* Identity OFF, or the flow gave up: the report is lost. */
	if (!start_keyboard_presented(NULL, NULL)) {
		return;
	}

	for (;;) {
		if (start_keyboard_wait(START_WAIT_REPORT, &report_timeouts) != 0) {
			LOG_WRN("report dropped: the flow gave up");
			return;
		}

		err = pnp_usb_keyboard_send(report);
		if (err == 0) {
			break;
		}

		if (err == -EPERM) {
			/* Suspended: send again once the host resumes or resets the bus. */
			while (pnp_usb_keyboard_suspended()) {
				(void)k_msleep(SLICE_MS);
			}

			continue;
		}

		if ((err == -EACCES) || !pnp_usb_keyboard_ready(NULL)) {
			/* The keyboard left the configuration: wait for it again. */
			continue;
		}

		LOG_WRN("report lost (%d)", err);
		return;
	}

	last_empty = report_is_empty(report);
	start_led_injecting(true);
	report_finish();
}

static void port_led(void *ctx, enum pnp_vm_led led)
{
	ARG_UNUSED(ctx);

	start_led_user(led);
}

static void port_attackmode(void *ctx, const struct pnp_vm_attackmode *mode)
{
	struct start_identity id;

	ARG_UNUSED(ctx);

	if (mode->mode == PNP_VM_MODE_STORAGE) {
		/* Nothing to present: the payload stops before its next step. */
		LOG_WRN("ATTACKMODE STORAGE is not supported");
		start_stop(START_STOP_STORAGE);
		return;
	}

	start_identity_from(mode, &id);
	(void)start_present(&id, START_WAIT_STATEMENT);
}

static bool port_reserved_get(void *ctx, uint16_t id, uint16_t *value)
{
	uint16_t vid;
	uint16_t pid;
	const bool keyboard = start_keyboard_presented(&vid, &pid);

	ARG_UNUSED(ctx);

	switch (id) {
	case RESERVED_CURRENT_ATTACKMODE:
		*value = keyboard ? (uint16_t)PNP_VM_MODE_HID : 0U;
		return true;
	case RESERVED_CURRENT_VID:
		/* The register form, as an attack mode statement hands it over. */
		*value = keyboard ? BSWAP_16(vid) : 0U;
		return true;
	case RESERVED_CURRENT_PID:
		*value = keyboard ? BSWAP_16(pid) : 0U;
		return true;
	default:
		break;
	}

	if ((id >= RESERVED_LOCK_FIRST) && (id <= RESERVED_LOCK_LAST)) {
		/* The host's lock keys are kept, but not decoded. */
		*value = 0U;
		return true;
	}

	/* The machine's own value: the LED flags and the host's request count among them. */
	return false;
}

static void port_reserved_set(void *ctx, uint16_t id, uint16_t value)
{
	ARG_UNUSED(ctx);

	start_led_flag(id, value);
}

const struct pnp_vm_port start_port = {
	.report = port_report,
	.led = port_led,
	.exfil = NULL,
	.attackmode = port_attackmode,
	.reserved_get = port_reserved_get,
	.reserved_set = port_reserved_set,
	.trace = NULL,
};

void start_release_keys(void)
{
	/* A key that stays down at the host would repeat there. */
	if (start_keyboard_presented(NULL, NULL) && !last_empty) {
		port_report(NULL, empty_report);
	}
}

static void suspend_poll(struct k_work *work);

static K_WORK_DELAYABLE_DEFINE(suspend_work, suspend_poll);

static void suspend_poll(struct k_work *work)
{
	const int64_t now = k_uptime_get();
	bool suspended;

	ARG_UNUSED(work);

	if (atomic_get(&watching) == 0) {
		return;
	}

	suspended = start_keyboard_presented(NULL, NULL) && pnp_usb_keyboard_suspended();
	if (suspended && !suspend_seen) {
		suspend_from = now;
	}

	suspend_seen = suspended;
	if (suspended && ((now - suspend_from) > CONFIG_PNP_SUSPEND_LIMIT_MS)) {
		/* The device stays attached and suspended. */
		LOG_ERR("bus suspended for over %d ms: the payload stops",
			CONFIG_PNP_SUSPEND_LIMIT_MS);
		(void)atomic_set(&watch_ended, 1);
		(void)atomic_set(&watching, 0);
		start_stop(START_STOP_SUSPEND);
		return;
	}

	(void)k_work_reschedule(&suspend_work, K_MSEC(SLICE_MS));
}

void start_suspend_watch(bool on)
{
	if (!on) {
		(void)atomic_set(&watch_ended, 1);
		(void)atomic_set(&watching, 0);
		(void)k_work_cancel_delayable(&suspend_work);
		return;
	}

	if ((atomic_get(&watch_ended) == 0) && atomic_cas(&watching, 0, 1)) {
		(void)k_work_reschedule(&suspend_work, K_MSEC(SLICE_MS));
	}
}
