/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The personas, the look and the wait for the host. A persona is a mode with
 * the identity that it is presented with: OFF, with the device off the bus, or
 * a set of the USB device library, the keyboard, the drive or both. Before the
 * stack's first presentation the early connect holds the bus; afterwards the
 * device library does. Every disconnect is timed, so that the device stays off
 * the bus long enough for every hub to report it.
 *
 * The drive lends the card to the host through the front disk. Leaving a set
 * whose drive is lent waits for a pause of the host, within a limit, and
 * withdraws the card before the set is removed. A set with the drive lends the
 * card directly before its presentation, or after it with
 * CONFIG_PNP_START_DRIVE_LEND_FIRST off: at the first look after the
 * presentation that finds the set configured. The presentation that takes the
 * early connect over answers a request that the host is waiting for, so it
 * comes first, and the lend follows it.
 *
 * The look reads whether the set is configured: with the keyboard in the set,
 * the keyboard's ready state and the time of its latest join; with the drive
 * alone, the device's state, at the look's own time. It reads whether the bus
 * is suspended. It notes each configuration that it sees, and each that it
 * finds gone, and starts the one-second hold-off at the first configuration
 * after the chip's start, and at no later one. It keeps the LED's enumeration
 * category open while a set is presented and not configured, and through the
 * hold-off.
 *
 * Each presentation is followed by the wait for the host, which ends when the
 * set is configured and the hold-off has passed. While the set is not
 * configured, a time-out runs from the presentation, and again from each look
 * that finds a configuration gone; a suspend does not stop it. The first two
 * time-outs present the set again, the third requests arming.
 * Every configuration seen starts the count again.
 *
 * One slot keeps a persona that the payload saved, until the chip starts again.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/app_version.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>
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

/* The drive's revision: the application's major and minor version. */
#define DRIVE_REVISION STRINGIFY(APP_VERSION_MAJOR) "." STRINGIFY(APP_VERSION_MINOR)

BUILD_ASSERT(PNP_VM_STRING_MAX <= PNP_USB_STR_MAX,
	     "every string of a statement must fit the device's strings");
BUILD_ASSERT((sizeof(CONFIG_PNP_START_DRIVE_VENDOR) - 1U) <= PNP_USB_DRIVE_VENDOR_LEN,
	     "CONFIG_PNP_START_DRIVE_VENDOR is longer than the drive's vendor text");
BUILD_ASSERT((sizeof(CONFIG_PNP_START_DRIVE_PRODUCT) - 1U) <= PNP_USB_DRIVE_PRODUCT_LEN,
	     "CONFIG_PNP_START_DRIVE_PRODUCT is longer than the drive's product text");

enum identity_state {
	IDENTITY_NONE,
	IDENTITY_OFF,
	IDENTITY_SET,
};

static const struct device *const udc = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0));

static const char *const wait_names[] = {
	[START_WAIT_FIRST] = "default keyboard",
	[START_WAIT_STATEMENT] = "attack mode statement",
	[START_WAIT_RESTORE] = "restore of the attack mode",
};

/* The strings of the default keyboard. */
static const uint16_t default_name[] = u"USB Input Device";
static const uint16_t default_serial[] = u"111111111111";

/* The drive's INQUIRY texts, the same in every set with the drive. */
static const struct pnp_usb_drive_texts drive_texts = {
	.vendor = CONFIG_PNP_START_DRIVE_VENDOR,
	.product = CONFIG_PNP_START_DRIVE_PRODUCT,
	.revision = DRIVE_REVISION,
};

static enum identity_state identity = IDENTITY_NONE;

/* The device has armed: it presents nothing any more. */
static bool armed;

/* The persona presented last, or being presented. */
static struct start_identity current;

/* The saved persona; only a start of the chip empties the slot. */
static struct start_identity slot;
static bool slot_full;

/* The latest disconnect; the next connect waits for the detach time from it. */
static bool detached;
static int64_t detached_ms;

/* The latest usbd_enable(), from which a presentation's time-out runs. */
static int64_t enabled_ms;

/*
 * No set was presented and no OFF came since the chip's start: the next
 * presentation takes the early connect over.
 */
static bool takeover = true;

/* The set presented last lends the card at the first look that finds it configured. */
static bool lend_due;

/* What the looks found. */
static struct {
	/* The set was configured at the latest look. */
	bool ready;
	/* The keyboard's latest join at the latest look that read the keyboard. */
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

/* The functions of the device library that a mode presents. */
static uint32_t mode_functions(enum pnp_vm_mode mode)
{
	switch (mode) {
	case PNP_VM_MODE_HID:
		return PNP_USB_FN_KEYBOARD;
	case PNP_VM_MODE_STORAGE:
		return PNP_USB_FN_DRIVE;
	case PNP_VM_MODE_HID_STORAGE:
		return PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE;
	case PNP_VM_MODE_OFF:
	default:
		return 0U;
	}
}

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
	id->mode = mode->mode;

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

	/* The device library presents a set with the drive only with a serial number. */
	if (((mode_functions(id->mode) & PNP_USB_FN_DRIVE) != 0U) && (id->serial.len == 0U)) {
		string_default(&id->serial, default_serial, ARRAY_SIZE(default_serial) - 1U);
	}
}

static struct pnp_usb_str device_str(const struct start_string *str)
{
	return (struct pnp_usb_str){.chars = str->text, .len = str->len};
}

static void device_identity(const struct start_identity *id, struct pnp_usb_identity *uid)
{
	uid->vid = id->vid;
	uid->pid = id->pid;
	uid->manufacturer = device_str(&id->manufacturer);
	uid->product = device_str(&id->product);
	uid->serial = device_str(&id->serial);
}

void start_keyboard_init(void)
{
	const int err = pnp_usb_keyboard_init();

	if (err != 0) {
		/* Every presentation of a set with the keyboard then fails, and its wait arms. */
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

/*
 * Lends the card to the host. At run time nobody else holds the card's token,
 * and at the first presentation the start's read has given it back.
 */
static void drive_lend(void)
{
	const int err = pnp_drive_lend(K_NO_WAIT);

	if (err != 0) {
		/* The drive stays withdrawn: the host sees no medium, and the payload goes on. */
		LOG_ERR("card not lent (%d)", err);
		return;
	}

	LOG_INF("card lent");
}

static void drive_withdraw(void)
{
	const int err = pnp_drive_withdraw();

	if (err != 0) {
		/* The drive is withdrawn all the same. */
		LOG_WRN("card withdraw reported %d", err);
		return;
	}

	LOG_INF("card withdrawn");
}

/*
 * Takes the set presented off the bus. A lent drive is withdrawn first, after
 * a pause of the host when one comes within the limit, and without it
 * otherwise: the device library refuses to remove the drive while it is lent.
 * Then the detach time starts.
 */
static void leave_set(void)
{
	const uint32_t functions = pnp_usb_device_functions();
	int err;

	lend_due = false;

	if (((functions & PNP_USB_FN_DRIVE) != 0U) && pnp_drive_is_lent()) {
		err = pnp_drive_wait_quiet(K_MSEC(CONFIG_PNP_START_DRIVE_QUIET_MS),
					   K_MSEC(CONFIG_PNP_START_DRIVE_QUIET_LIMIT_MS));
		if (err != 0) {
			/* The host may see the command that it is in fail. */
			LOG_WRN("no pause of the host within %d ms",
				CONFIG_PNP_START_DRIVE_QUIET_LIMIT_MS);
		}

		drive_withdraw();
	}

	err = pnp_usb_device_remove();
	note_detach();
	if (err != 0) {
		/* Once the stack is disabled, no set is presented, whatever it reported. */
		LOG_WRN("removal reported %d", err);
	}
}

void start_leave_bus(void)
{
	int err;

	takeover = false;

	if (pnp_usb_device_functions() != 0U) {
		leave_set();
		return;
	}

	/* No set presented: before the stack, the early connect holds the bus. */
	err = pnp_usb_early_disconnect(udc);
	if (err == -EALREADY) {
		/* The early connect failed, ended at an OFF, or the stack took it over. */
		err = 0;
	}

	note_detach();
	if (err != 0) {
		/* The device is off the bus all the same. */
		LOG_WRN("disconnect reported %d", err);
	}
}

/*
 * Presents the current persona's set: takes the set presented off the bus,
 * keeps the detach time, and enables the stack with the new set. The first
 * presentation initialises the stack, which takes the early connect over.
 */
static int set_connect(void)
{
	const uint32_t functions = mode_functions(current.mode);
	const bool drive = (functions & PNP_USB_FN_DRIVE) != 0U;
	const bool first = takeover;
	struct pnp_usb_identity uid;
	int err;

	start_led_open(START_LED_ATTACKMODE);

	if (pnp_usb_device_functions() != 0U) {
		leave_set();
	}

	if (detached && (k_uptime_get() < (detached_ms + CONFIG_PNP_USB_DETACH_MS))) {
		(void)k_sleep(K_TIMEOUT_ABS_MS(detached_ms + CONFIG_PNP_USB_DETACH_MS));
	}

	if (drive && !first && IS_ENABLED(CONFIG_PNP_START_DRIVE_LEND_FIRST)) {
		/*
		 * The mass storage class makes no call of the disk from here to
		 * the presentation. The withdraw waited for its call in flight;
		 * the removal cancelled its transfers and disabled it, after which
		 * its thread starts no command. That thread and the stack's are
		 * cooperative, so both took every completion before this thread
		 * went on, and the class has no shutdown callback for the
		 * presentation to run.
		 */
		drive_lend();
	}

	device_identity(&current, &uid);
	err = pnp_usb_device_present(functions, &uid, drive ? &drive_texts : NULL);
	enabled_ms = k_uptime_get();
	takeover = false;
	start_led_close(START_LED_ATTACKMODE);

	if (err != 0) {
		/* The wait for the host times out, and presents the set again. */
		LOG_ERR("set 0x%x %04x:%04x not presented (%d)", (unsigned int)functions, uid.vid,
			uid.pid, err);
		if (drive && pnp_drive_is_lent()) {
			/*
			 * No set holds the card: it goes back at once, without the
			 * wait for a pause that a removal makes.
			 */
			drive_withdraw();
		}

		return err;
	}

	LOG_INF("set 0x%x %04x:%04x presented", (unsigned int)functions, uid.vid, uid.pid);

	if (!drive) {
		return 0;
	}

	if (!IS_ENABLED(CONFIG_PNP_START_DRIVE_LEND_FIRST)) {
		/* At the first look after this presentation that finds the set configured. */
		lend_due = true;
	} else if (first) {
		/* The request that the host waits for comes first; the lend may take long. */
		drive_lend();
	}

	return 0;
}

static bool identity_presented(const struct start_identity *id)
{
	struct pnp_usb_identity uid;

	if (id->mode == PNP_VM_MODE_OFF) {
		return identity == IDENTITY_OFF;
	}

	device_identity(id, &uid);

	return (identity == IDENTITY_SET) &&
	       pnp_usb_device_is_presented(mode_functions(id->mode), &uid);
}

void start_usb_look(void)
{
	const int64_t now = k_uptime_get();
	const bool keyboard = (pnp_usb_device_functions() & PNP_USB_FN_KEYBOARD) != 0U;
	int64_t join_ms = now;
	bool came_and_went = false;
	bool enumeration;
	bool ready;

	if (keyboard) {
		ready = pnp_usb_keyboard_ready(&join_ms);
		/* A join and a leave between two looks: only the time of the join tells of them. */
		came_and_went = !ready && (join_ms != look.join_ms);
		look.join_ms = join_ms;
	} else {
		/*
		 * The drive alone has no join time: a configuration counts from the
		 * look that sees it. One that comes and goes between two looks is
		 * not seen, so the hold-off starts at the next configuration
		 * instead, and a time-out runs on from the presentation.
		 */
		ready = pnp_usb_device_configured();
	}

	if (ready || came_and_went) {
		look.seen++;
		if (!look.held) {
			/*
			 * From the join that the keyboard library reports, its latest,
			 * or from this look: never early, and late by the time between
			 * two joins or two looks.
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
	/* Read in every set: only reports need it, and they need the keyboard. */
	look.suspended = pnp_usb_keyboard_suspended();

	enumeration = (identity == IDENTITY_SET) && !armed && (!ready || (now < look.hold_until));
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
 * The wait for the host after a presentation: until the set is configured and
 * the hold-off has passed, or until an end is requested.
 */
static void host_wait(enum start_wait kind)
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
			if (lend_due) {
				/* Once per presentation; the hold-off runs on meanwhile. */
				lend_due = false;
				drive_lend();
				start_look();
				continue;
			}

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
			(void)set_connect();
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
	/* The same persona again, a restart's usual path, changes nothing. */
	if (identity_presented(id)) {
		return;
	}

	if (identity == IDENTITY_NONE) {
		start_running();
	}

	current = *id;

	if (id->mode == PNP_VM_MODE_OFF) {
		/* Open through the leave, and shown for its minimum time at least. */
		start_led_open(START_LED_ATTACKMODE);
		start_leave_bus();
		start_led_close(START_LED_ATTACKMODE);
		identity = IDENTITY_OFF;
		LOG_INF("identity OFF");
		return;
	}

	(void)set_connect();
	identity = IDENTITY_SET;
	host_wait(kind);
}

void start_usb_arm(void)
{
	armed = true;
	start_leave_bus();
}

void start_slot_save(void)
{
	/* The first step follows the first identity, or is the leading statement. */
	if (identity == IDENTITY_NONE) {
		LOG_WRN("save: no persona yet");
		return;
	}

	slot = current;
	slot_full = true;
	LOG_INF("persona saved: mode %d", (int)slot.mode);
}

void start_slot_restore(void)
{
	if (!slot_full) {
		LOG_INF("restore: the slot is empty");
		return;
	}

	start_present(&slot, START_WAIT_RESTORE);
}

bool start_has_identity(void)
{
	return identity != IDENTITY_NONE;
}

bool start_keyboard_presented(void)
{
	return (identity == IDENTITY_SET) && !armed &&
	       ((mode_functions(current.mode) & PNP_USB_FN_KEYBOARD) != 0U);
}

bool start_drive_alone(void)
{
	return (identity == IDENTITY_SET) && !armed && (current.mode == PNP_VM_MODE_STORAGE);
}

enum pnp_vm_mode start_persona(uint16_t *vid, uint16_t *pid)
{
	if ((identity != IDENTITY_SET) || armed) {
		*vid = 0U;
		*pid = 0U;
		return PNP_VM_MODE_OFF;
	}

	*vid = current.vid;
	*pid = current.pid;

	return current.mode;
}
