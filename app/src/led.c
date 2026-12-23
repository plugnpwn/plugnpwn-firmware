/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The status LED of the flow. The renderer paints the payload's colour, the
 * user layer, unless a category of the system layer is active and not hidden:
 * then the highest of them. The categories, the highest first: the two
 * terminal ones, boot, the change of persona, enumeration, the host's storage
 * transfer, exfiltrating, injecting, the host's storage activity with time
 * left and run out, processing and idle. The payload's five LED flags are the
 * renderer's gates 0 to 4. The two terminal categories have no gate, so that
 * they show through LED_OFF and the flags, and only the first one latched is
 * shown. Arming takes the payload's colour and flags back to their start: the
 * device's own categories show again, whatever the payload set.
 *
 * The exfiltrating category is opened by each captured lock key bit and
 * closed 200 ms after the last, by a delayed work item; the capture's bit is
 * handed over in the device stack's thread, which the LED library's own
 * spinlock and the work calls allow. Arming closes the category and cancels
 * its work item.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/status_led.h>
#include <plugnpwn/vm.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* The renderer paints the LED 50 times a second. */
#define LED_REFRESH_MS 20U

/* The payload's LED flags, $_LED_SHOW_STORAGE_ACTIVITY to $_EXFIL_LEDS_ENABLED. */
#define LED_FLAG_FIRST 0x4285U
#define LED_FLAG_LAST  0x4289U

#define GATE_SYSTEM    ((int8_t)(PNP_VM_ID_SYSTEM_LEDS_ENABLED - LED_FLAG_FIRST))
/* $_INJECTING_LEDS_ENABLED. */
#define GATE_INJECTING ((int8_t)(0x4288U - LED_FLAG_FIRST))
/* $_LED_SHOW_STORAGE_ACTIVITY and $_STORAGE_LEDS_ENABLED. */
#define GATE_ACTIVITY  ((int8_t)(0x4285U - LED_FLAG_FIRST))
#define GATE_STORAGE   ((int8_t)(0x4287U - LED_FLAG_FIRST))
/* $_EXFIL_LEDS_ENABLED. */
#define GATE_EXFIL     ((int8_t)(LED_FLAG_LAST - LED_FLAG_FIRST))

/* The blink periods: 2 Hz, 4 Hz and 5 Hz. */
#define PERIOD_2HZ_MS 500U
#define PERIOD_4HZ_MS 250U
#define PERIOD_5HZ_MS 200U

/* Injecting lasts one blink period after the last report. */
#define INJECTING_TAIL_MS PERIOD_4HZ_MS

/* Exfiltrating blinks at 10 Hz and lasts 200 ms after the last captured bit. */
#define PERIOD_10HZ_MS       (PERIOD_5HZ_MS / 2U)
#define EXFILTRATING_TAIL_MS PERIOD_5HZ_MS

/* No terminal category is latched. */
#define TERMINAL_NONE ((atomic_val_t)START_LED_COUNT)

BUILD_ASSERT(LED_FLAG_LAST - LED_FLAG_FIRST < PNP_STATUS_LED_GATES,
	     "each LED flag needs a gate of its own");
BUILD_ASSERT(START_LED_COUNT <= PNP_STATUS_LED_MAX_CATEGORIES,
	     "the status LED needs CONFIG_PNP_STATUS_LED_MAX_CATEGORIES=12");

/* clang-format off */
static const struct pnp_status_led_category categories[START_LED_COUNT] = {
	[START_LED_MISSING] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = 0U,
		.gate = PNP_STATUS_LED_NO_GATE,
	},
	[START_LED_INVALID] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_2HZ_MS,
		.gate = PNP_STATUS_LED_NO_GATE,
	},
	[START_LED_BOOT] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_5HZ_MS,
		.gate = GATE_SYSTEM,
	},
	/* The first presentation reaches usbd_enable() at once: it still shows. */
	[START_LED_ATTACKMODE] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_5HZ_MS,
		.gate = GATE_SYSTEM,
		.min_ms = PERIOD_5HZ_MS,
	},
	[START_LED_ENUMERATION] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_2HZ_MS,
		.gate = GATE_SYSTEM,
	},
	/* Red and green for 100 ms each. */
	[START_LED_STORAGE_TRANSFER] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_GREEN,
		.period_ms = PERIOD_5HZ_MS,
		.gate = GATE_STORAGE,
	},
	/* The captured lock keys' bit. */
	[START_LED_EXFILTRATING] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_10HZ_MS,
		.gate = GATE_EXFIL,
	},
	[START_LED_INJECTING] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_4HZ_MS,
		.gate = GATE_INJECTING,
	},
	[START_LED_STORAGE_ACTIVE] = {
		.colour = PNP_STATUS_LED_RED,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = 0U,
		.gate = GATE_ACTIVITY,
	},
	[START_LED_STORAGE_INACTIVE] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = 0U,
		.gate = GATE_ACTIVITY,
	},
	[START_LED_PROCESSING] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = PERIOD_4HZ_MS,
		.gate = GATE_INJECTING,
	},
	[START_LED_IDLE] = {
		.colour = PNP_STATUS_LED_GREEN,
		.alt = PNP_STATUS_LED_OFF,
		.period_ms = 0U,
		.gate = PNP_STATUS_LED_NO_GATE,
	},
};
/* clang-format on */

static struct pnp_status_led led;
/* Set once, before any other thread uses the LED. */
static bool led_ready;

/* The first terminal category latched, or TERMINAL_NONE. */
static atomic_t terminal = ATOMIC_INIT(TERMINAL_NONE);
/* The payload has issued an LED command. */
static atomic_t commanded;
/* The runner steps the payload. */
static atomic_t running;

static void injecting_end(struct k_work *work)
{
	ARG_UNUSED(work);

	start_led_close(START_LED_INJECTING);
}

static K_WORK_DELAYABLE_DEFINE(injecting_work, injecting_end);

static void exfiltrating_end(struct k_work *work)
{
	ARG_UNUSED(work);

	start_led_close(START_LED_EXFILTRATING);
}

static K_WORK_DELAYABLE_DEFINE(exfiltrating_work, exfiltrating_end);

void start_led_init(pnp_start_led_output_t led_output)
{
	struct pnp_status_led_output output;
	int err;

	err = led_output(&output);
	if (err == 0) {
		err = pnp_status_led_init(&led, categories, ARRAY_SIZE(categories), &output);
	}

	if (err == 0) {
		err = pnp_status_led_start(&led, K_MSEC(LED_REFRESH_MS));
	}

	if (err != 0) {
		LOG_ERR("status LED unavailable (%d)", err);
		return;
	}

	led_ready = true;
}

void start_led_open(enum start_led_cat cat)
{
	if (led_ready) {
		pnp_status_led_activate(&led, cat, k_uptime_get());
	}
}

void start_led_close(enum start_led_cat cat)
{
	if (led_ready) {
		pnp_status_led_deactivate(&led, cat, k_uptime_get());
	}
}

void start_led_latch(enum start_led_cat cat)
{
	if (!atomic_cas(&terminal, TERMINAL_NONE, (atomic_val_t)cat)) {
		LOG_WRN("terminal indication %d not shown: %d holds", (int)cat,
			(int)atomic_get(&terminal));
		return;
	}

	start_led_open(cat);
}

void start_led_user(enum pnp_vm_led colour)
{
	/* Any LED command ends processing, and the end shows no idle green. */
	(void)atomic_set(&commanded, 1);
	start_led_close(START_LED_PROCESSING);

	if (!led_ready) {
		return;
	}

	switch (colour) {
	case PNP_VM_LED_OFF:
		/* Also hides every category with a flag, until the payload sets it again. */
		pnp_status_led_off(&led);
		break;
	case PNP_VM_LED_RED:
		pnp_status_led_user(&led, PNP_STATUS_LED_RED);
		break;
	case PNP_VM_LED_GREEN:
		pnp_status_led_user(&led, PNP_STATUS_LED_GREEN);
		break;
	default:
		break;
	}
}

bool start_led_commanded(void)
{
	return atomic_get(&commanded) != 0;
}

void start_led_flag(uint16_t id, uint16_t value)
{
	if (led_ready && (id >= LED_FLAG_FIRST) && (id <= LED_FLAG_LAST)) {
		pnp_status_led_gate(&led, (uint8_t)(id - LED_FLAG_FIRST), value != 0U);
	}
}

void start_led_running(bool on)
{
	(void)atomic_set(&running, on ? 1 : 0);
	if (on && !start_led_commanded()) {
		start_led_open(START_LED_PROCESSING);
	} else {
		start_led_close(START_LED_PROCESSING);
	}
}

void start_led_waiting(bool waiting)
{
	if (waiting) {
		/* Enumeration replaces processing and injecting while it is open. */
		start_led_open(START_LED_ENUMERATION);
		start_led_close(START_LED_PROCESSING);
		(void)k_work_cancel_delayable(&injecting_work);
		start_led_close(START_LED_INJECTING);
		return;
	}

	start_led_close(START_LED_ENUMERATION);
	if ((atomic_get(&running) != 0) && !start_led_commanded()) {
		start_led_open(START_LED_PROCESSING);
	}
}

void start_led_injecting(bool sending)
{
	if (sending) {
		(void)k_work_cancel_delayable(&injecting_work);
		start_led_open(START_LED_INJECTING);
		return;
	}

	(void)k_work_reschedule(&injecting_work, K_MSEC(INJECTING_TAIL_MS));
}

/* Each captured lock key bit: the category opens and stays open 200 ms after the last. */
void start_led_exfiltrating(void)
{
	if (!led_ready) {
		return;
	}

	/*
	 * A bit that the listener took just before arming: the listener runs in
	 * the device stack's thread, and the armed device shows no capture. The
	 * check is before the cancel and the open, and start_led_arm() cancels
	 * the work and closes the category after the state is ARMING.
	 */
	if (pnp_start_state() == PNP_START_ARMING) {
		return;
	}

	(void)k_work_cancel_delayable(&exfiltrating_work);
	start_led_open(START_LED_EXFILTRATING);
	(void)k_work_reschedule(&exfiltrating_work, K_MSEC(EXFILTRATING_TAIL_MS));
}

void start_led_arm(void)
{
	/* The categories of a running or ended payload, and the start's own. */
	(void)k_work_cancel_delayable(&exfiltrating_work);
	start_led_close(START_LED_EXFILTRATING);
	start_led_close(START_LED_PROCESSING);
	start_led_close(START_LED_IDLE);
	start_led_close(START_LED_BOOT);

	if (!led_ready) {
		return;
	}

	/*
	 * The renderer keeps the payload's colour as its user colour, and the
	 * payload's flags and LED_OFF as its gates: the colour goes back to off
	 * and every gate to open, as the renderer starts. A latched terminal
	 * category has no gate, and stays.
	 */
	pnp_status_led_user(&led, PNP_STATUS_LED_OFF);
	for (uint8_t gate = 0U; gate < PNP_STATUS_LED_GATES; gate++) {
		pnp_status_led_gate(&led, gate, true);
	}
}
