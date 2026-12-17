/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The identities, the keyboard's part of the look and the wait for the host.
 * An identity is either OFF, with the device off the bus, or the keyboard with
 * its ids and strings. Before the stack's first presentation the early connect
 * holds the bus; afterwards the keyboard library does. Every disconnect is
 * timed, so that the device stays off the bus long enough for every hub to
 * report it.
 *
 * The look reads whether the keyboard is ready, the time of its latest join
 * and whether the bus is suspended. It notes each configuration that it sees,
 * and each that it finds gone, and starts the one-second hold-off at the first
 * configuration after the chip's start, and at no later one. It keeps the
 * LED's enumeration category open while the keyboard is presented and not
 * ready, and through the hold-off.
 *
 * Each presentation of the keyboard is followed by the wait for the host,
 * which ends when the keyboard is ready and the hold-off has passed. While the
 * keyboard is not ready, a time-out runs from the presentation, and again from
 * each look that finds a configuration gone; a suspend does not stop it. The
 * first two time-outs present the keyboard again, the third requests arming.
 * Every configuration seen starts the count again.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

/* No report, no first step and no return of a statement earlier after the first configuration. */
#define HOLD_OFF_MS 1000

/* The third time-out of a wait for the host requests arming. */
#define WAIT_ATTEMPTS 3U

/*
 * While the bus is suspended, a report's wait looks again this often: the
 * resume reaches the runner only as a message of the stack, which drops a
 * message when its pool is full.
 */
#define SUSPENDED_LOOK_MS 500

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
};

/* The strings of the default keyboard. */
static const uint16_t default_name[] = u"USB Input Device";
static const uint16_t default_serial[] = u"111111111111";

static enum identity_state identity = IDENTITY_NONE;

/* The device has armed: it presents nothing any more. */
static bool armed;

/* The identity presented last, or being presented. */
static struct start_identity current;

/* The latest disconnect; the next connect waits for the detach time from it. */
static bool detached;
static int64_t detached_ms;

/* The latest usbd_enable(), from which a presentation's time-out runs. */
static int64_t enabled_ms;

/* What the looks found. */
static struct {
	/* The keyboard was ready at the latest look, and its latest join then. */
	bool ready;
	int64_t join_ms;
	/* The bus was suspended at the latest look. */
	bool suspended;
	/* Changed by each look that sees a configuration, and by each that finds one gone. */
	uint32_t seen;
	uint32_t gone;
	/* The look that found the latest one gone. */
	int64_t gone_ms;
	/* The first configuration was seen, and its hold-off ends then. */
	bool held;
	int64_t hold_until;
	/* The LED's enumeration category is open. */
	bool enumeration;
} look;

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
		/* Every presentation then fails, and the wait for the host requests arming. */
		LOG_ERR("keyboard init failed (%d)", err);
	}
}

/*
 * Notes a disconnect: the next connect keeps the detach time from now. The
 * configuration that the device leaves is no host's doing, so the next look
 * does not find it gone.
 */
static void note_detach(void)
{
	detached = true;
	detached_ms = k_uptime_get();
	look.ready = false;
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
		/* The wait for the host times out, and presents the keyboard again. */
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
		return identity == IDENTITY_OFF;
	}

	keyboard_identity(id, &kid);

	return (identity == IDENTITY_HID) && pnp_usb_keyboard_is_presented(&kid);
}

void start_keyboard_look(void)
{
	const int64_t now = k_uptime_get();
	int64_t join_ms;
	const bool ready = pnp_usb_keyboard_ready(&join_ms);
	/* A join and a leave between two looks: only the time of the join tells of them. */
	const bool came_and_went = !ready && (join_ms != look.join_ms);
	bool enumeration;

	if (ready || came_and_went) {
		look.seen++;
		if (!look.held) {
			/*
			 * From the join that the library reports, its latest: never
			 * early, and late by the time between two joins.
			 */
			look.held = true;
			look.hold_until = join_ms + HOLD_OFF_MS;
			LOG_INF("first configuration: hold-off until %lld ms", look.hold_until);
		}
	}

	if ((look.ready && !ready) || came_and_went) {
		look.gone++;
		look.gone_ms = now;
	}

	look.ready = ready;
	look.join_ms = join_ms;
	look.suspended = pnp_usb_keyboard_suspended();

	enumeration = start_keyboard_presented(NULL, NULL) && (!ready || (now < look.hold_until));
	if (enumeration != look.enumeration) {
		look.enumeration = enumeration;
		start_led_waiting(enumeration);
	}
}

bool start_keyboard_can_send(int64_t *deadline_ms)
{
	const int64_t now = k_uptime_get();

	*deadline_ms = START_NO_DEADLINE;

	if (look.suspended) {
		*deadline_ms = now + SUSPENDED_LOOK_MS;
		return false;
	}

	if (!look.ready) {
		return false;
	}

	if (now < look.hold_until) {
		*deadline_ms = look.hold_until;
		return false;
	}

	return true;
}

/*
 * The wait for the host after a presentation: until the keyboard is ready and
 * the hold-off has passed, or until an end is requested.
 */
static void keyboard_wait(enum start_wait kind)
{
	int64_t timeout_from = enabled_ms;
	unsigned int timeouts = 0U;
	uint32_t seen;
	uint32_t gone;

	start_look();
	seen = look.seen;
	gone = look.gone;

	for (;;) {
		const int64_t now = k_uptime_get();
		int64_t deadline;

		if (start_requested()) {
			return;
		}

		if (look.seen != seen) {
			seen = look.seen;
			timeouts = 0U;
		}

		if (look.gone != gone) {
			gone = look.gone;
			timeout_from = look.gone_ms;
		}

		if (look.ready) {
			if (now >= look.hold_until) {
				return;
			}

			deadline = look.hold_until;
		} else if (now >= (timeout_from + CONFIG_PNP_START_ENUM_TIMEOUT_MS)) {
			timeouts++;
			if (timeouts >= WAIT_ATTEMPTS) {
				LOG_ERR("%s: %u enumeration time-outs: no host", wait_names[kind],
					timeouts);
				start_request(START_REQUEST_NO_HOST);
				return;
			}

			LOG_WRN("%s: enumeration time-out %u, presenting again", wait_names[kind],
				timeouts);
			(void)keyboard_connect();
			timeout_from = enabled_ms;
			continue;
		} else {
			deadline = timeout_from + CONFIG_PNP_START_ENUM_TIMEOUT_MS;
		}

		start_wait(deadline);
	}
}

void start_present(const struct start_identity *id, enum start_wait kind)
{
	/* A restart's usual path: the same identity again. */
	if (identity_presented(id)) {
		return;
	}

	if (identity == IDENTITY_NONE) {
		start_running();
	}

	current = *id;

	if (id->mode == PNP_VM_MODE_OFF) {
		/* The change shows for its minimum time only. */
		start_led_open(START_LED_ATTACKMODE);
		start_led_close(START_LED_ATTACKMODE);
		start_leave_bus();
		identity = IDENTITY_OFF;
		LOG_INF("identity OFF");
		return;
	}

	(void)keyboard_connect();
	identity = IDENTITY_HID;
	keyboard_wait(kind);
}

void start_keyboard_arm(void)
{
	armed = true;
	start_leave_bus();
}

bool start_has_identity(void)
{
	return identity != IDENTITY_NONE;
}

bool start_keyboard_presented(uint16_t *vid, uint16_t *pid)
{
	if ((identity != IDENTITY_HID) || armed) {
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
