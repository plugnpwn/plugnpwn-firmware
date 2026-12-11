/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The identities and the waits for the host. An identity is either OFF, with
 * the device off the bus, or the keyboard with its ids and strings. Before the
 * stack's first presentation the early connect holds the bus; afterwards the
 * keyboard library does. Every disconnect is timed, so that the device stays
 * off the bus long enough for every hub to report it.
 *
 * The keyboard wait ends when the host has configured the keyboard and one
 * second has passed since. While the keyboard is not configured, a time-out
 * runs: the first two reconnect the device, the third gives up and leaves the
 * bus. Only the runner's thread calls these functions; the suspend limit reads
 * the identity from the system work queue.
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
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* No report, no first step and no return of a statement earlier after a configuration. */
#define HOLD_OFF_MS 1000

/* The third time-out of a wait gives up. */
#define WAIT_ATTEMPTS 3U

BUILD_ASSERT(PNP_VM_STRING_MAX <= PNP_USB_KEYBOARD_STR_MAX,
	     "every string of a statement must fit the keyboard's strings");

enum identity_state {
	IDENTITY_NONE,
	IDENTITY_OFF,
	IDENTITY_HID,
};

static const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));

static const char *const wait_names[] = {
	[START_WAIT_FIRST] = "default keyboard",
	[START_WAIT_STATEMENT] = "attack mode statement",
	[START_WAIT_REPORT] = "report",
};

/* The strings of the default keyboard. */
static const uint16_t default_name[] = u"USB Input Device";
static const uint16_t default_serial[] = u"111111111111";

/* Read by the suspend limit on the system work queue. */
static atomic_t identity = ATOMIC_INIT(IDENTITY_NONE);
static atomic_t gave_up;

/* The identity presented last, or being presented. */
static struct start_identity current;

/* The latest disconnect; the next connect waits for the detach time from it. */
static bool detached;
static int64_t detached_ms;

/* The latest usbd_enable(), from which a presentation's time-out runs. */
static int64_t enabled_ms;

static void string_default(struct start_string *str, const uint16_t *text, size_t len)
{
	str->len = (uint8_t)len;
	memcpy(str->text, text, len * sizeof(text[0]));
}

static void string_from(struct start_string *str, const struct pnp_vm_string *from,
			const uint16_t *text, size_t len)
{
	if (!from->present) {
		string_default(str, text, len);
		return;
	}

	str->len = MIN(from->length, (uint8_t)PNP_VM_STRING_MAX);
	memcpy(str->text, from->text, str->len * sizeof(str->text[0]));
}

void start_identity_default(struct start_identity *id)
{
	id->mode = PNP_VM_MODE_HID;
	id->vid = CONFIG_PNP_USB_DEFAULT_VID;
	id->pid = CONFIG_PNP_USB_DEFAULT_PID;
	string_default(&id->manufacturer, default_name, ARRAY_SIZE(default_name) - 1U);
	string_default(&id->product, default_name, ARRAY_SIZE(default_name) - 1U);
	string_default(&id->serial, default_serial, ARRAY_SIZE(default_serial) - 1U);
}

void start_identity_from(const struct pnp_vm_attackmode *mode, struct start_identity *id)
{
	/* HID STORAGE presents the keyboard alone. */
	id->mode = (mode->mode == PNP_VM_MODE_OFF) ? PNP_VM_MODE_OFF : PNP_VM_MODE_HID;

	/*
	 * A register holds a literal id with its bytes reversed, and a variable's
	 * value is swapped the same way: the swap gives the id to present.
	 */
	id->vid = mode->has_vid ? BSWAP_16(mode->vid) : CONFIG_PNP_USB_DEFAULT_VID;
	id->pid = mode->has_pid ? BSWAP_16(mode->pid) : CONFIG_PNP_USB_DEFAULT_PID;

	string_from(&id->manufacturer, &mode->manufacturer, default_name,
		    ARRAY_SIZE(default_name) - 1U);
	string_from(&id->product, &mode->product, default_name, ARRAY_SIZE(default_name) - 1U);
	string_from(&id->serial, &mode->serial, default_serial, ARRAY_SIZE(default_serial) - 1U);
}

static struct pnp_usb_keyboard_str keyboard_str(const struct start_string *str)
{
	return (struct pnp_usb_keyboard_str){.chars = str->text, .len = str->len};
}

static void keyboard_identity(const struct start_identity *id,
			      struct pnp_usb_keyboard_identity *kid)
{
	kid->vid = id->vid;
	kid->pid = id->pid;
	kid->manufacturer = keyboard_str(&id->manufacturer);
	kid->product = keyboard_str(&id->product);
	kid->serial = keyboard_str(&id->serial);
}

void start_keyboard_init(void)
{
	const int err = pnp_usb_keyboard_init();

	if (err != 0) {
		/* Every presentation then fails, and the waits give up. */
		LOG_ERR("keyboard init failed (%d)", err);
	}
}

/* Notes a disconnect: the next connect keeps the detach time from now. */
static void note_detach(void)
{
	detached = true;
	detached_ms = k_uptime_get();
}

void start_leave_bus(void)
{
	/* The keyboard, when the stack has presented it: usbd_disable(). */
	int err = pnp_usb_keyboard_remove();

	if (err == -EALREADY) {
		/* Nothing presented: before the stack, the early connect holds the bus. */
		err = pnp_usb_early_disconnect(udc);
		if (err == -EALREADY) {
			/* The early connect had failed, or a leading OFF came first. */
			err = 0;
		}
	}

	note_detach();
	if (err != 0) {
		/* The device is off the bus all the same. */
		LOG_WRN("disconnect reported %d", err);
	}
}

/*
 * Presents the current identity: takes the keyboard off the bus if it is on,
 * keeps the detach time, and enables the stack with the new identity. The
 * first presentation initialises the stack, which takes the early connect over.
 */
static int keyboard_connect(void)
{
	struct pnp_usb_keyboard_identity kid;
	int err;

	start_led_open(START_LED_ATTACKMODE);

	if (pnp_usb_keyboard_remove() != -EALREADY) {
		note_detach();
	}

	if (detached && (k_uptime_get() < (detached_ms + CONFIG_PNP_USB_DETACH_MS))) {
		(void)k_sleep(K_TIMEOUT_ABS_MS(detached_ms + CONFIG_PNP_USB_DETACH_MS));
	}

	keyboard_identity(&current, &kid);
	err = pnp_usb_keyboard_present(&kid);
	enabled_ms = k_uptime_get();
	start_led_close(START_LED_ATTACKMODE);

	if (err != 0) {
		/* The wait times out, and its reconnects try again. */
		LOG_ERR("keyboard %04x:%04x not presented (%d)", kid.vid, kid.pid, err);
	} else {
		LOG_INF("keyboard %04x:%04x presented", kid.vid, kid.pid);
	}

	return err;
}

static bool identity_presented(const struct start_identity *id)
{
	struct pnp_usb_keyboard_identity kid;

	if (id->mode == PNP_VM_MODE_OFF) {
		return atomic_get(&identity) == IDENTITY_OFF;
	}

	keyboard_identity(id, &kid);

	return (atomic_get(&identity) == IDENTITY_HID) && pnp_usb_keyboard_is_presented(&kid);
}

int start_present(const struct start_identity *id, enum start_wait kind)
{
	unsigned int timeouts = 0U;

	if (atomic_get(&gave_up) != 0) {
		return -ECANCELED;
	}

	/* A restart's usual path: the same identity again. */
	if (identity_presented(id)) {
		return 0;
	}

	current = *id;

	if (id->mode == PNP_VM_MODE_OFF) {
		/* The change shows for its minimum time only. */
		start_led_open(START_LED_ATTACKMODE);
		start_led_close(START_LED_ATTACKMODE);
		start_leave_bus();
		(void)atomic_set(&identity, IDENTITY_OFF);
		LOG_INF("identity OFF");
		return 0;
	}

	(void)keyboard_connect();
	(void)atomic_set(&identity, IDENTITY_HID);

	return start_keyboard_wait(kind, &timeouts);
}

int start_keyboard_timeout(enum start_wait kind, unsigned int *timeouts)
{
	(*timeouts)++;
	if (*timeouts < WAIT_ATTEMPTS) {
		LOG_WRN("%s: enumeration time-out %u, reconnecting", wait_names[kind], *timeouts);
		(void)keyboard_connect();
		return 0;
	}

	LOG_ERR("%s: %u enumeration time-outs, giving up", wait_names[kind], *timeouts);
	(void)atomic_set(&gave_up, 1);
	start_leave_bus();
	start_stop(START_STOP_GAVE_UP);

	return -ECANCELED;
}

/*
 * The keyboard is configured, and its hold-off has passed. @p since receives
 * the time of its latest join, also when it is not configured.
 */
static bool keyboard_ready(int64_t *since)
{
	if (!pnp_usb_keyboard_ready(since)) {
		return false;
	}

	/* The suspend limit counts from the first configuration on. */
	start_suspend_watch(true);

	return k_uptime_get() >= (*since + HOLD_OFF_MS);
}

int start_keyboard_wait(enum start_wait kind, unsigned int *timeouts)
{
	int64_t timeout_from = (kind == START_WAIT_REPORT) ? k_uptime_get() : enabled_ms;
	bool was_ready = false;
	/* The latest join that the wait knows of. */
	int64_t seen;
	int err = 0;

	if (atomic_get(&gave_up) != 0) {
		return -ECANCELED;
	}

	/* The usual case of a report: nothing to wait for, and the LED stays as it is. */
	if (keyboard_ready(&seen)) {
		return 0;
	}

	start_led_waiting(true);

	for (;;) {
		int64_t now;
		int64_t since;
		k_timeout_t until;

		if (atomic_get(&gave_up) != 0) {
			err = -ECANCELED;
			break;
		}

		if (pnp_usb_keyboard_ready(&since)) {
			start_suspend_watch(true);
			was_ready = true;
			now = k_uptime_get();
			if (now >= (since + HOLD_OFF_MS)) {
				break;
			}

			until = K_TIMEOUT_ABS_MS(since + HOLD_OFF_MS);
		} else {
			now = k_uptime_get();
			/*
			 * The keyboard left: its time-out starts again. A join and a
			 * leave between two wakes give one wake, and only the time of
			 * the join tells of them.
			 */
			if (was_ready || (since != seen)) {
				was_ready = false;
				seen = since;
				timeout_from = now;
			}

			if (now >= (timeout_from + CONFIG_PNP_START_ENUM_TIMEOUT_MS)) {
				err = start_keyboard_timeout(kind, timeouts);
				if (err != 0) {
					break;
				}

				timeout_from = enabled_ms;
				continue;
			}

			until = K_TIMEOUT_ABS_MS(timeout_from + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
		}

		/* A change of the configuration, or the end of the hold-off or the time-out. */
		(void)pnp_usb_keyboard_wait_change(until);
	}

	start_led_waiting(false);

	return err;
}

bool start_has_identity(void)
{
	return atomic_get(&identity) != IDENTITY_NONE;
}

bool start_keyboard_presented(uint16_t *vid, uint16_t *pid)
{
	if ((atomic_get(&identity) != IDENTITY_HID) || (atomic_get(&gave_up) != 0)) {
		return false;
	}

	if (vid != NULL) {
		*vid = current.vid;
	}

	if (pid != NULL) {
		*pid = current.pid;
	}

	return true;
}
