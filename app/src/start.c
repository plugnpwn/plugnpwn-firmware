/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The start-up flow and the payload's runner. The device connects to the host
 * first, then the card is read under its deadline. A payload that loads is
 * run step by step on the caller's thread, after its first persona is
 * presented: the default keyboard, or the set that the payload's leading
 * attack mode statement asks for.
 *
 * The flow reports its state and latches the first error. An error of the
 * start, a payload that ends before its first identity and a host that never
 * configures the set presented arm the device: it leaves the bus, or stays off
 * it. A payload that ends early after an identity lets its keys go, and the
 * device stays. The LED latches a terminal indication for each of these ends.
 *
 * The runner waits on one event object, which the device stack's messages and
 * the keyboard's changes post to, until an optional deadline; after each wake
 * it looks at the sources again. Under the drive alone every wait ends within
 * half a second and looks again: the configuration reaches the runner only as
 * a message of the stack, which can drop it. Some pauses are not waits on the
 * event object: the card read of the start, which has its own wait, the time
 * off the bus before a presentation, the one tick that the run loop leaves the
 * other threads after a burst of steps, and the lend, the withdraw and the
 * wait for a pause of the host, which the drive library ends by itself. A wait
 * or the port can request an end, which the run loop carries out before the
 * machine's next step. After the end the runner goes on waiting and looking,
 * for as long as the device is powered.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd_msg.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "start.h"
#include "start_priv.h"

LOG_MODULE_REGISTER(app, CONFIG_APP_LOG_LEVEL);

/* So many RUNNING or RESTART steps in a row, then one tick for the preemptible threads. */
#define RUNNING_BURST 1000U

/* The device stack's messages and the keyboard's changes. */
#define EVENT_USB BIT(0)

/* Under the drive alone, the longest wait before the runner looks again. */
#define DRIVE_LOOK_MS 500

static K_EVENT_DEFINE(events);

static struct pnp_vm vm;

/*
 * The machine keeps a payload's registers in its image, and the card library
 * hands out its buffer read-only: the image is a copy.
 */
static uint8_t image[CONFIG_PNP_CARD_BUFFER_SIZE];

/* Written by the runner's thread, read by any thread. */
static atomic_t state = ATOMIC_INIT(PNP_START_BOOT);
static atomic_t error = ATOMIC_INIT(PNP_START_ERROR_NONE);

/* The first end requested, and whether the run loop has taken it up. */
static enum start_request request = START_REQUEST_NONE;
static bool request_taken;

/* The controller's errors so far, counted on the system work queue. */
static unsigned int udc_errors;

static const char *const state_names[] = {
	[PNP_START_BOOT] = "BOOT",
	[PNP_START_RUNNING] = "RUNNING",
	[PNP_START_COMPLETE] = "COMPLETE",
	[PNP_START_ARMING] = "ARMING",
};

static const char *const error_names[] = {
	[PNP_START_ERROR_NONE] = "none",
	[PNP_START_ERROR_NO_CARD] = "no card",
	[PNP_START_ERROR_NO_PAYLOAD] = "no payload",
	[PNP_START_ERROR_INVALID] = "invalid",
};

enum pnp_start_state pnp_start_state(void)
{
	return (enum pnp_start_state)atomic_get(&state);
}

enum pnp_start_error pnp_start_error(void)
{
	return (enum pnp_start_error)atomic_get(&error);
}

static void enter(enum pnp_start_state next, const char *reason)
{
	(void)atomic_set(&state, (atomic_val_t)next);
	LOG_INF("state %s: %s", state_names[next], reason);
}

void start_running(void)
{
	enter(PNP_START_RUNNING, "the first identity is decided");
}

/* Latches the first error, and the LED's terminal indication with it. */
static void latch(enum pnp_start_error err)
{
	if (!atomic_cas(&error, PNP_START_ERROR_NONE, (atomic_val_t)err)) {
		LOG_WRN("error %s not latched: %s holds", error_names[err],
			error_names[atomic_get(&error)]);
		return;
	}

	LOG_INF("error %s latched", error_names[err]);
	start_led_latch((err == PNP_START_ERROR_INVALID) ? START_LED_INVALID : START_LED_MISSING);
}

/* Arming: the device leaves the bus, or stays off it. */
static void arm(enum pnp_start_error err, const char *reason)
{
	if (err != PNP_START_ERROR_NONE) {
		latch(err);
	}

	start_usb_arm();
	enter(PNP_START_ARMING, reason);
}

/*
 * The early end, after an identity: the device stays on the bus, and the keys
 * are let go once the state and the error are set. The release waits for the
 * host like any report.
 */
static void end_early(const char *reason)
{
	latch(PNP_START_ERROR_INVALID);
	enter(PNP_START_COMPLETE, reason);
	start_release_keys();
}

void start_request(enum start_request req)
{
	/* The first request holds. */
	if (request == START_REQUEST_NONE) {
		request = req;
	}
}

bool start_requested(void)
{
	return (request != START_REQUEST_NONE) && !request_taken;
}

/* Carries out the end that was requested. */
static void carry_out(void)
{
	request_taken = true;
	start_led_running(false);

	switch (request) {
	case START_REQUEST_NO_HOST:
		/* The one terminal indication that no error latches. */
		start_led_latch(START_LED_HOST_STOP);
		arm(PNP_START_ERROR_NONE, "no host configured the set");
		break;
	default:
		break;
	}
}

/* Runs on the system work queue, for every message of the device stack. */
static void usb_message(const struct usbd_msg *msg)
{
	if (msg->type == USBD_MSG_UDC_ERROR) {
		/*
		 * Counted and logged only: what the error disturbed shows in the
		 * state of the set, which the next look reads.
		 */
		udc_errors++;
		LOG_WRN("controller error %d, %u since the start", msg->status, udc_errors);
	}

	(void)k_event_post(&events, EVENT_USB);
}

/* Runs in the device stack's thread, or in the runner's at the leave of a removal. */
static void keyboard_wake(void *user_data)
{
	ARG_UNUSED(user_data);

	(void)k_event_post(&events, EVENT_USB);
}

void start_look(void)
{
	start_usb_look();
}

void start_wait(int64_t deadline_ms)
{
	k_timeout_t timeout = K_FOREVER;

	/* A message of the stack may be lost, and the drive alone sends the runner nothing else. */
	if (start_drive_alone()) {
		deadline_ms = MIN(deadline_ms, k_uptime_get() + DRIVE_LOOK_MS);
	}

	/* From a request until the run loop takes it up, every wait returns at once. */
	if (!start_requested()) {
		if (deadline_ms != START_NO_DEADLINE) {
			timeout = (deadline_ms > k_uptime_get()) ? K_TIMEOUT_ABS_MS(deadline_ms)
								 : K_NO_WAIT;
		}

		/*
		 * The bits that the wait returns are cleared with it, and only
		 * those: a bit posted since then ends the next wait at once.
		 */
		(void)k_event_wait_safe(&events, EVENT_USB, false, timeout);
	}

	start_look();
}

static void runner_done(void)
{
	const enum pnp_vm_fault fault = pnp_vm_fault(&vm);

	start_led_running(false);

	if (fault == PNP_VM_FAULT_NONE) {
		if (!start_led_commanded()) {
			start_led_open(START_LED_IDLE);
		}

		enter(PNP_START_COMPLETE, "the payload ran to its end");
		return;
	}

	if (!start_has_identity()) {
		LOG_ERR("payload ends at its first step: fault %d", (int)fault);
		arm(PNP_START_ERROR_INVALID, "a fault before any identity");
		return;
	}

	LOG_ERR("payload ends early: fault %d", (int)fault);
	end_early("a fault after the first identity");
}

/* The default keyboard, for a payload without a leading attack mode statement. */
static void present_default(void)
{
	struct start_identity id;

	start_identity_default(&id);
	start_present(&id, START_WAIT_FIRST);
}

/* Steps the machine until it is done or an end is carried out. */
static void run(void)
{
	unsigned int burst = 0U;

	start_led_running(true);

	for (;;) {
		enum pnp_vm_status status;

		start_look();
		if (start_requested()) {
			carry_out();
			return;
		}

		status = pnp_vm_step(&vm, k_uptime_get());

		/*
		 * A request made inside a step that ends, waits or restarts is
		 * carried out before the runner acts on that result.
		 */
		if (start_requested()) {
			carry_out();
			return;
		}

		switch (status) {
		case PNP_VM_RUNNING:
		case PNP_VM_RESTART:
			if ((status == PNP_VM_RESTART) && !pnp_vm_mode_first(&vm)) {
				/* A no-op while the default keyboard is presented. */
				present_default();
			}

			burst++;
			if (burst >= RUNNING_BURST) {
				burst = 0U;
				(void)k_sleep(K_TICKS(1));
			}

			break;
		case PNP_VM_WAITING:
			burst = 0U;
			/* A wake before the deadline changes nothing for the payload. */
			start_wait(pnp_vm_deadline(&vm));
			break;
		case PNP_VM_BLOCKED:
			/* The port has no wait member, so no statement of a payload blocks it. */
			burst = 0U;
			start_wait(START_NO_DEADLINE);
			break;
		case PNP_VM_DONE:
			runner_done();
			return;
		default:
			break;
		}
	}
}

/* Loads the image of a card read that succeeded, and runs it. */
static void load(size_t len)
{
	int err;

	if ((len == 0U) || ((len % 2U) != 0U)) {
		LOG_ERR("payload file of %zu bytes: invalid", len);
		arm(PNP_START_ERROR_INVALID, "the payload file is invalid");
		return;
	}

	memcpy(image, pnp_card_data(), len);
	err = pnp_vm_init(&vm, &start_port, NULL, image, len);
	if (err != 0) {
		LOG_ERR("payload refused (%d)", err);
		arm(PNP_START_ERROR_INVALID, "the payload is refused");
		return;
	}

	/* A pool that never closes ends the machine before its first step. */
	if (pnp_vm_fault(&vm) != PNP_VM_FAULT_NONE) {
		LOG_ERR("payload ends before its first step: fault %d", (int)pnp_vm_fault(&vm));
		arm(PNP_START_ERROR_INVALID, "a fault before the first step");
		return;
	}

	LOG_INF("payload of %zu bytes loaded", len);
	if (!pnp_vm_mode_first(&vm)) {
		present_default();
	}

	run();
}

/* The flow, up to the payload's end or the device's arming. */
static void flow(pnp_start_led_output_t led_output)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	struct pnp_card_result res;
	int64_t read_start;
	int err;

	/* Every message of the stack and every change of the keyboard wakes the runner. */
	pnp_usb_device_set_listener(usb_message);
	pnp_usb_keyboard_wake_listener(keyboard_wake, NULL);

	/* On the bus before anything else; on an error the stack connects later. */
	err = pnp_usb_early_connect(udc);
	if (err != 0) {
		LOG_ERR("early connect failed (%d)", err);
	}

	start_led_init(led_output);
	start_led_open(START_LED_BOOT);
	start_keyboard_init();
	err = pnp_drive_init();
	if (err != 0) {
		/* Every lend then fails: a set with the drive shows the host no medium. */
		LOG_ERR("drive init failed (%d)", err);
	}

	read_start = start_card_begin();
	if (!start_card_wait(read_start, &res)) {
		start_led_close(START_LED_BOOT);
		LOG_ERR("no card: the read passed its deadline");
		arm(PNP_START_ERROR_NO_CARD, "no card");
		return;
	}

	start_led_close(START_LED_BOOT);

	switch (res.status) {
	case PNP_CARD_OK:
		load(res.len);
		break;
	case PNP_CARD_NO_VOLUME:
	case PNP_CARD_NO_FILE:
		LOG_ERR("no payload (%d)", res.err);
		arm(PNP_START_ERROR_NO_PAYLOAD, "no payload");
		break;
	case PNP_CARD_BAD_FILE:
		LOG_ERR("payload file unreadable (%d)", res.err);
		arm(PNP_START_ERROR_INVALID, "the payload file is too long or unreadable");
		break;
	case PNP_CARD_NO_CARD:
	default:
		LOG_ERR("no card (%d)", res.err);
		arm(PNP_START_ERROR_NO_CARD, "no card");
		break;
	}
}

FUNC_NORETURN void pnp_start_run(pnp_start_led_output_t led_output)
{
	flow(led_output);

	/* The end is carried out; the looks keep the LED in step with the bus. */
	start_look();
	for (;;) {
		start_wait(START_NO_DEADLINE);
	}
}
