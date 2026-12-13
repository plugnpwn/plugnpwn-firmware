/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The start-up flow and the payload's runner. The device connects to the host
 * first, then the card is read under its deadline. A payload that loads is
 * run step by step on the caller's thread, after its keyboard identity is
 * presented: the default keyboard, or the one that the payload's leading
 * attack mode statement asks for. Before any identity, an error takes the
 * device off the bus; afterwards it ends the payload and the device stays.
 * Either way the LED latches a terminal indication.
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

#include <plugnpwn/card.h>
#include <plugnpwn/usb_early.h>
#include <plugnpwn/vm.h>

#include "start.h"
#include "start_priv.h"

LOG_MODULE_REGISTER(app, CONFIG_APP_LOG_LEVEL);

/* So many RUNNING or RESTART steps in a row, then one tick for the preemptible threads. */
#define RUNNING_BURST 1000U

static struct pnp_vm vm;

/*
 * The machine keeps a payload's registers in its image, and the card library
 * hands out its buffer read-only: the image is a copy.
 */
static uint8_t image[CONFIG_PNP_CARD_BUFFER_SIZE];

/* The first reason to stop, or START_STOP_NONE. */
static atomic_t stop_cause = ATOMIC_INIT(START_STOP_NONE);

void start_stop(enum start_stop cause)
{
	if (!atomic_cas(&stop_cause, START_STOP_NONE, (atomic_val_t)cause)) {
		return;
	}

	if ((cause == START_STOP_GAVE_UP) || (cause == START_STOP_SUSPEND)) {
		start_led_latch(START_LED_HOST_STOP);
	}
}

/* An error before any identity: the device leaves the bus. */
static enum pnp_start_end end_before_identity(enum start_led_cat cat, enum pnp_start_end end)
{
	start_led_latch(cat);
	start_leave_bus();

	return end;
}

/*
 * A fault or STORAGE after an identity: the device stays on the bus. The
 * indication latches before the release: a give-up while the release waits
 * for the host comes after the early end, and its indication is only logged.
 */
static enum pnp_start_end end_early(void)
{
	start_led_latch(START_LED_INVALID);
	start_release_keys();

	return PNP_START_EARLY_END;
}

static enum pnp_start_end runner_stopped(enum start_stop cause)
{
	start_led_running(false);
	start_suspend_watch(false);

	switch (cause) {
	case START_STOP_STORAGE:
		if (!start_has_identity()) {
			LOG_ERR("payload ends: ATTACKMODE STORAGE before any identity");
			return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
		}

		LOG_ERR("payload ends early: ATTACKMODE STORAGE after an identity");
		return end_early();
	case START_STOP_SUSPEND:
		/* The release waits for the host's return. */
		start_release_keys();
		return PNP_START_SUSPENDED;
	case START_STOP_GAVE_UP:
	default:
		/* The give-up has left the bus. */
		return PNP_START_GAVE_UP;
	}
}

static enum pnp_start_end runner_done(void)
{
	const enum pnp_vm_fault fault = pnp_vm_fault(&vm);

	start_led_running(false);
	start_suspend_watch(false);

	if (fault == PNP_VM_FAULT_NONE) {
		LOG_INF("payload complete");
		if (!start_led_commanded()) {
			start_led_open(START_LED_IDLE);
		}

		return PNP_START_COMPLETE;
	}

	if (!start_has_identity()) {
		LOG_ERR("payload ends at its first step: fault %d", (int)fault);
		return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
	}

	LOG_ERR("payload ends early: fault %d", (int)fault);

	return end_early();
}

/* The default keyboard, for a payload without a leading attack mode statement. */
static void present_default(void)
{
	struct start_identity id;

	start_identity_default(&id);
	(void)start_present(&id, START_WAIT_FIRST);
}

static enum pnp_start_end run(void)
{
	unsigned int burst = 0U;

	start_led_running(true);

	for (;;) {
		const enum start_stop cause = (enum start_stop)atomic_get(&stop_cause);
		enum pnp_vm_status status;

		if (cause != START_STOP_NONE) {
			return runner_stopped(cause);
		}

		status = pnp_vm_step(&vm, k_uptime_get());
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
			(void)k_sleep(K_TIMEOUT_ABS_MS(pnp_vm_deadline(&vm)));
			break;
		case PNP_VM_DONE:
			/* A stop that came during the last step comes first. */
			if (atomic_get(&stop_cause) != START_STOP_NONE) {
				break;
			}

			return runner_done();
		default:
			break;
		}
	}
}

/* Loads the image of a card read that succeeded. */
static enum pnp_start_end load(size_t len)
{
	int err;

	if ((len == 0U) || ((len % 2U) != 0U)) {
		LOG_ERR("payload file of %zu bytes: invalid", len);
		return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
	}

	memcpy(image, pnp_card_data(), len);
	err = pnp_vm_init(&vm, &start_port, NULL, image, len);
	if (err != 0) {
		LOG_ERR("payload refused (%d)", err);
		return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
	}

	/* A pool that never closes ends the machine before its first step. */
	if (pnp_vm_fault(&vm) != PNP_VM_FAULT_NONE) {
		LOG_ERR("payload ends before its first step: fault %d", (int)pnp_vm_fault(&vm));
		return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
	}

	LOG_INF("payload of %zu bytes loaded", len);
	if (!pnp_vm_mode_first(&vm)) {
		present_default();
	}

	return run();
}

enum pnp_start_end pnp_start_run(pnp_start_led_output_t led_output)
{
	const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));
	struct pnp_card_result res;
	int64_t read_start;
	int err;

	/* On the bus before anything else; on an error the stack connects later. */
	err = pnp_usb_early_connect(udc);
	if (err != 0) {
		LOG_ERR("early connect failed (%d)", err);
	}

	start_led_init(led_output);
	start_led_open(START_LED_BOOT);
	start_keyboard_init();

	read_start = start_card_begin();
	if (!start_card_wait(read_start, &res)) {
		start_led_close(START_LED_BOOT);
		LOG_ERR("no card: the read passed its deadline");
		return end_before_identity(START_LED_MISSING, PNP_START_NO_CARD);
	}

	start_led_close(START_LED_BOOT);

	switch (res.status) {
	case PNP_CARD_OK:
		return load(res.len);
	case PNP_CARD_NO_VOLUME:
	case PNP_CARD_NO_FILE:
		LOG_ERR("no payload (%d)", res.err);
		return end_before_identity(START_LED_MISSING, PNP_START_NO_PAYLOAD);
	case PNP_CARD_BAD_FILE:
		LOG_ERR("payload file unreadable (%d)", res.err);
		return end_before_identity(START_LED_INVALID, PNP_START_INVALID);
	case PNP_CARD_NO_CARD:
	default:
		LOG_ERR("no card (%d)", res.err);
		return end_before_identity(START_LED_MISSING, PNP_START_NO_CARD);
	}
}
