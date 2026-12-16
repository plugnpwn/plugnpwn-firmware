/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The keyboard function of the USB device: a USB HID boot keyboard. The device
 * library owns the device context, its strings and its configuration, and
 * presents and removes the sets; this library registers the HID interface once
 * and presents the keyboard set through the device library. The callbacks of
 * the HID class run on the stack's thread, except iface_ready(false) in a
 * removal, which usbd_disable() calls on the caller's thread. They only store,
 * copy, give semaphores and call the library's two listeners.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/usb/usb_buf.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/zassert.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/class/usbd_hid.h>

#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_keyboard.h>

#include "usb_device_internal.h"

/* The identity is handed to the device library unchanged. */
BUILD_ASSERT(PNP_USB_KEYBOARD_STR_MAX == PNP_USB_STR_MAX,
	     "the keyboard's strings and the device's have the same longest length");

/* The HID class numbers its instances; the only one is instance 0. */
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(zephyr_hid_device) == 1,
	     "the keyboard needs exactly one enabled zephyr,hid-device node");

/* The image's HID node: the keyboard's interface, as the header requires it. */
#define KEYBOARD_HID_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_hid_device)

BUILD_ASSERT(DT_ENUM_HAS_VALUE(KEYBOARD_HID_NODE, protocol_code, keyboard),
	     "the keyboard's HID node needs protocol-code \"keyboard\"");
BUILD_ASSERT(DT_PROP(KEYBOARD_HID_NODE, in_report_size) == PNP_USB_KEYBOARD_REPORT_SIZE,
	     "the keyboard's HID node needs in-report-size 8");
/* With a smaller output endpoint the LED report would end no transfer. */
BUILD_ASSERT(DT_PROP_OR(KEYBOARD_HID_NODE, out_report_size, 0) == PNP_USB_KEYBOARD_REPORT_SIZE,
	     "the keyboard's HID node needs out-report-size 8");

/* Bits of keyboard_state. */
#define STATE_INIT      0
#define STATE_IN_FLIGHT 1
/* Set as the last step of a successful pnp_usb_keyboard_init(). */
#define STATE_INIT_DONE 2

/*
 * The boot keyboard's report descriptor, HID_KEYBOARD_REPORT_DESC(), with the
 * key array widened from usage 0x65 to 0xE7, so that the host accepts every
 * key usage up to 0xE7, the last modifier usage. A Logical Maximum is signed,
 * so 0xE7 takes a 16-bit item. The report stays 8 bytes, as the boot protocol
 * has it.
 */
static const uint8_t keyboard_rdesc[] = {
	HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP),
	HID_USAGE(HID_USAGE_GEN_DESKTOP_KEYBOARD),
	HID_COLLECTION(HID_COLLECTION_APPLICATION),
	/* The modifier byte: Left Control to Right GUI. */
	HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP_KEYPAD),
	HID_USAGE_MIN8(0xE0),
	HID_USAGE_MAX8(0xE7),
	HID_LOGICAL_MIN8(0),
	HID_LOGICAL_MAX8(1),
	HID_REPORT_SIZE(1),
	HID_REPORT_COUNT(8),
	HID_INPUT(0x02),
	/* The reserved byte. */
	HID_REPORT_SIZE(8),
	HID_REPORT_COUNT(1),
	HID_INPUT(0x03),
	/* The LEDs, Num Lock to Kana, and three bits of padding. */
	HID_REPORT_SIZE(1),
	HID_REPORT_COUNT(5),
	HID_USAGE_PAGE(HID_USAGE_GEN_LEDS),
	HID_USAGE_MIN8(1),
	HID_USAGE_MAX8(5),
	HID_OUTPUT(0x02),
	HID_REPORT_SIZE(3),
	HID_REPORT_COUNT(1),
	HID_OUTPUT(0x03),
	/* Six key usages, 0 to 0xE7. */
	HID_REPORT_SIZE(8),
	HID_REPORT_COUNT(6),
	HID_LOGICAL_MIN8(0),
	HID_LOGICAL_MAX16(0xE7, 0x00),
	HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP_KEYPAD),
	HID_USAGE_MIN8(0),
	HID_USAGE_MAX16(0xE7, 0x00),
	HID_INPUT(0x00),
	HID_END_COLLECTION,
};

static const struct device *const hid_dev = DEVICE_DT_GET_ONE(zephyr_hid_device);

/* Guards the state below it, which the stack's thread and any caller share. */
static struct k_spinlock keyboard_lock;
/* The listener of output reports and its argument, set and read together. */
static pnp_usb_keyboard_leds_cb_t leds_cb;
static void *leds_user_data;
/*
 * The latest report that send() kept since the interface joined the active
 * configuration, all bytes 0 before the first; GET_REPORT returns it.
 */
static uint8_t last_report[PNP_USB_KEYBOARD_REPORT_SIZE];
/*
 * Set by send() as it marks a report queued, and cleared when the interface
 * leaves the configuration: a report that send() is still queueing then
 * belongs to the configuration left, so it does not replace the empty report
 * of the join that follows.
 */
static bool report_keep;
static bool iface_active;
static int64_t iface_active_ms;
/*
 * The class completes a report that the host took and one that the stack
 * cancelled alike. Leaving the configuration cancels a queued report, so a
 * report still queued at that moment is marked cancelled.
 */
static bool report_queued;
static bool report_cancelled;
/* The listener of changes and finished reports and its argument, set and read together. */
static pnp_usb_keyboard_wake_cb_t wake_cb;
static void *wake_user_data;

static atomic_t keyboard_state;
static atomic_t leds_byte;

/* Given by each iface_ready() and by each finished IN transfer. */
static K_SEM_DEFINE(ready_sem, 0, 1);
static K_SEM_DEFINE(sent_sem, 0, 1);

/* Marks the queued report, if any, as cancelled; called with keyboard_lock held. */
static void report_cancel_queued(void)
{
	if (report_queued) {
		report_cancelled = true;
	}
}

/* Calls the listener of changes and finished reports, if one is set. */
static void wake_listener_call(void)
{
	pnp_usb_keyboard_wake_cb_t cb;
	void *user_data;
	k_spinlock_key_t key;

	key = k_spin_lock(&keyboard_lock);
	cb = wake_cb;
	user_data = wake_user_data;
	k_spin_unlock(&keyboard_lock, key);

	/* Called outside the lock, so that the listener may call this library. */
	if (cb != NULL) {
		cb(user_data);
	}
}

static void keyboard_iface_ready(const struct device *dev, const bool ready)
{
	k_spinlock_key_t key;

	ARG_UNUSED(dev);

	key = k_spin_lock(&keyboard_lock);
	iface_active = ready;
	if (ready) {
		iface_active_ms = k_uptime_get();
		/*
		 * The host reads no key of the time before the join, from a
		 * report that it took or one that was cancelled.
		 */
		memset(last_report, 0, sizeof(last_report));
	} else {
		report_keep = false;
		/* At a bus reset or a new configuration the completion comes after this. */
		report_cancel_queued();
	}

	k_spin_unlock(&keyboard_lock, key);
	k_sem_give(&ready_sem);

	/* Last, so that a thread that the listener wakes finds the change recorded. */
	wake_listener_call();
}

/*
 * With this callback the class sizes a GET_REPORT reply by the report, not by
 * the host's wLength, and stalls a report type or a report ID that the callback
 * refuses.
 */
static int keyboard_get_report_size(const struct device *dev, const uint8_t type, const uint8_t id)
{
	ARG_UNUSED(dev);

	/* The report descriptor declares no report ID, so 0 is the only one. */
	if (id != 0U) {
		return -ENOTSUP;
	}

	switch (type) {
	case HID_REPORT_TYPE_INPUT:
		return (int)PNP_USB_KEYBOARD_REPORT_SIZE;
	case HID_REPORT_TYPE_OUTPUT:
		/* The LED byte. */
		return 1;
	default:
		return -ENOTSUP;
	}
}

static int keyboard_get_report(const struct device *dev, const uint8_t type, const uint8_t id,
			       const uint16_t len, uint8_t *const buf)
{
	k_spinlock_key_t key;
	size_t n;

	ARG_UNUSED(dev);
	ARG_UNUSED(id);

	switch (type) {
	case HID_REPORT_TYPE_INPUT:
		n = MIN((size_t)len, sizeof(last_report));
		key = k_spin_lock(&keyboard_lock);
		memcpy(buf, last_report, n);
		k_spin_unlock(&keyboard_lock, key);
		return (int)n;
	case HID_REPORT_TYPE_OUTPUT:
		if (len == 0U) {
			return 0;
		}

		buf[0] = (uint8_t)atomic_get(&leds_byte);
		return 1;
	default:
		return -ENOTSUP;
	}
}

/* Stores the LED byte of an output report, then hands it to the listener. */
static void leds_report(const uint8_t leds)
{
	pnp_usb_keyboard_leds_cb_t cb;
	void *user_data;
	k_spinlock_key_t key;

	(void)atomic_set(&leds_byte, leds);

	key = k_spin_lock(&keyboard_lock);
	cb = leds_cb;
	user_data = leds_user_data;
	k_spin_unlock(&keyboard_lock, key);

	/* Called outside the lock, so that the listener may call this library. */
	if (cb != NULL) {
		cb(leds, user_data);
	}
}

static int keyboard_set_report(const struct device *dev, const uint8_t type, const uint8_t id,
			       const uint16_t len, const uint8_t *const buf)
{
	ARG_UNUSED(dev);

	/* Report ID 0 is the only one; for another the LED byte stays as it is. */
	if (id != 0U) {
		return -ENOTSUP;
	}

	if (type != HID_REPORT_TYPE_OUTPUT) {
		return -ENOTSUP;
	}

	if (len > 0U) {
		leds_report(buf[0]);
	}

	return 0;
}

/*
 * Without this callback the class refuses SET_IDLE. The class keeps the rate of
 * report ID 0, the only ID of this descriptor, and answers GET_IDLE for it
 * itself; with no get_idle callback it stalls GET_IDLE for another ID. Nothing
 * is sent again at the idle rate.
 */
static void keyboard_set_idle(const struct device *dev, const uint8_t id, const uint32_t duration)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(id);
	ARG_UNUSED(duration);
}

/*
 * The class refuses a boot interface without this callback. Both protocols use
 * the same 8-byte report, and the class answers GET_PROTOCOL itself, so there
 * is nothing to record.
 */
static void keyboard_set_protocol(const struct device *dev, const uint8_t proto)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(proto);
}

/* Called for every finished IN transfer, a cancelled one included, without its result. */
static void keyboard_input_report_done(const struct device *dev, const uint8_t *const report)
{
	k_spinlock_key_t key;

	ARG_UNUSED(dev);
	ARG_UNUSED(report);

	key = k_spin_lock(&keyboard_lock);
	report_queued = false;
	k_spin_unlock(&keyboard_lock, key);

	k_sem_give(&sent_sem);

	/* Last, so that a thread that the listener wakes can take the report's result. */
	wake_listener_call();
}

/* Its presence also makes the class arm the OUT endpoint again. */
static void keyboard_output_report(const struct device *dev, const uint16_t len,
				   const uint8_t *const buf)
{
	ARG_UNUSED(dev);

	if (len > 0U) {
		leds_report(buf[0]);
	}
}

static const struct hid_device_ops keyboard_ops = {
	.iface_ready = keyboard_iface_ready,
	.get_report_size = keyboard_get_report_size,
	.get_report = keyboard_get_report,
	.verify_set_report = NULL,
	.set_report = keyboard_set_report,
	.set_idle = keyboard_set_idle,
	.get_idle = NULL,
	.set_protocol = keyboard_set_protocol,
	.input_report_done = keyboard_input_report_done,
	.output_report = keyboard_output_report,
	.sof = NULL,
};

static bool str_is_valid(const struct pnp_usb_keyboard_str *const str)
{
	return (str->len <= PNP_USB_KEYBOARD_STR_MAX) && ((str->chars != NULL) || (str->len == 0U));
}

static bool identity_is_valid(const struct pnp_usb_keyboard_identity *const id)
{
	return (id != NULL) && str_is_valid(&id->manufacturer) && str_is_valid(&id->product) &&
	       str_is_valid(&id->serial);
}

static struct pnp_usb_str str_convert(const struct pnp_usb_keyboard_str *const str)
{
	return (struct pnp_usb_str){.chars = str->chars, .len = str->len};
}

static void identity_convert(struct pnp_usb_identity *const out,
			     const struct pnp_usb_keyboard_identity *const id)
{
	*out = (struct pnp_usb_identity){
		.vid = id->vid,
		.pid = id->pid,
		.manufacturer = str_convert(&id->manufacturer),
		.product = str_convert(&id->product),
		.serial = str_convert(&id->serial),
	};
}

int pnp_usb_keyboard_init(void)
{
	int err;

	/* It refuses a high-speed controller at every call, and sets the device up once. */
	err = pnp_usb_device_init();
	if ((err != 0) && (err != -EALREADY)) {
		return err;
	}

	if (atomic_test_and_set_bit(&keyboard_state, STATE_INIT)) {
		return -EALREADY;
	}

	/*
	 * The class refuses to initialise a HID device that was not registered.
	 * The registration survives every shutdown of the stack.
	 */
	err = hid_device_register(hid_dev, keyboard_rdesc, sizeof(keyboard_rdesc), &keyboard_ops);
	if (err != 0) {
		return err;
	}

	/* -EPERM when the device was never set up: an earlier init of it failed. */
	err = pnp_usb_device_keyboard_available();
	if (err != 0) {
		return err;
	}

	atomic_set_bit(&keyboard_state, STATE_INIT_DONE);

	return 0;
}

int pnp_usb_keyboard_present(const struct pnp_usb_keyboard_identity *id)
{
	struct pnp_usb_identity identity;

	/* Every refusal comes before the reset below, which would drop a change not taken yet. */
	if (!pnp_usb_device_caller_is_allowed() ||
	    !atomic_test_bit(&keyboard_state, STATE_INIT_DONE)) {
		return -EPERM;
	}

	if (!identity_is_valid(id)) {
		return -EINVAL;
	}

	if (pnp_usb_device_functions() != 0U) {
		return -EBUSY;
	}

	identity_convert(&identity, id);

	/* What the stack reported before this identity is of no interest to its caller. */
	k_sem_reset(&ready_sem);

	return pnp_usb_device_present(PNP_USB_FN_KEYBOARD, &identity, NULL);
}

int pnp_usb_keyboard_remove(void)
{
	k_spinlock_key_t key;
	uint32_t functions;

	/* Refused first, as the device library does, so that -EALREADY keeps its one meaning. */
	if (!pnp_usb_device_caller_is_allowed()) {
		return -EPERM;
	}

	functions = pnp_usb_device_functions();
	if (functions == 0U) {
		return -EALREADY;
	}

	/*
	 * A set with the drive is removed with pnp_usb_device_remove(), after the
	 * disk is taken away from the drive, never through the keyboard.
	 */
	if ((functions & PNP_USB_FN_DRIVE) != 0U) {
		return -EBUSY;
	}

	/*
	 * Configuration 0 cancels a report in flight. The stack's thread may
	 * complete it before the class reports that the interface left the
	 * configuration, so the report is marked here, before the removal starts.
	 */
	key = k_spin_lock(&keyboard_lock);
	report_cancel_queued();
	k_spin_unlock(&keyboard_lock, key);

	return pnp_usb_device_remove();
}

bool pnp_usb_keyboard_is_presented(const struct pnp_usb_keyboard_identity *id)
{
	struct pnp_usb_identity identity;

	if (!identity_is_valid(id)) {
		return false;
	}

	identity_convert(&identity, id);

	return pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD, &identity) ||
	       pnp_usb_device_is_presented(PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE, &identity);
}

bool pnp_usb_keyboard_ready(int64_t *since_ms)
{
	k_spinlock_key_t key;
	bool active;

	key = k_spin_lock(&keyboard_lock);
	active = iface_active;
	if (since_ms != NULL) {
		*since_ms = iface_active_ms;
	}

	k_spin_unlock(&keyboard_lock, key);

	/*
	 * At SET_CONFIGURATION the stack's thread, which is cooperative, enables
	 * the interface first and marks the device configured after, so a caller
	 * sees both change together.
	 */
	return active && pnp_usb_device_configured();
}

int pnp_usb_keyboard_wait_change(k_timeout_t timeout)
{
	/* k_sem_take() returns -EBUSY rather than -EAGAIN when it does not wait. */
	return (k_sem_take(&ready_sem, timeout) == 0) ? 0 : -EAGAIN;
}

bool pnp_usb_keyboard_suspended(void)
{
	return ((pnp_usb_device_functions() & PNP_USB_FN_KEYBOARD) != 0U) &&
	       pnp_usb_device_suspended();
}

int pnp_usb_keyboard_send(const uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE])
{
	/* The class sends from this buffer, not from a copy, and needs it aligned. */
	UDC_STATIC_BUF_DEFINE(tx_buf, PNP_USB_KEYBOARD_REPORT_SIZE);
	k_spinlock_key_t key;
	int err;

	ZASSERT_NORMAL(report != NULL);

	/* Until wait_sent() takes the completion, the class may still read tx_buf. */
	if (atomic_test_bit(&keyboard_state, STATE_IN_FLIGHT)) {
		return -EBUSY;
	}

	memcpy(tx_buf, report, PNP_USB_KEYBOARD_REPORT_SIZE);

	/*
	 * Set first: the completion may come before the submission returns, and
	 * the interface may leave the configuration before the report is kept.
	 */
	key = k_spin_lock(&keyboard_lock);
	report_queued = true;
	report_cancelled = false;
	report_keep = true;
	k_spin_unlock(&keyboard_lock, key);

	err = hid_device_submit_report(hid_dev, PNP_USB_KEYBOARD_REPORT_SIZE, tx_buf);
	if (err != 0) {
		/* A report that the class refused gets no completion. */
		key = k_spin_lock(&keyboard_lock);
		report_queued = false;
		k_spin_unlock(&keyboard_lock, key);
		return err;
	}

	atomic_set_bit(&keyboard_state, STATE_IN_FLIGHT);

	/* Kept only if the interface has not left the configuration since it was marked queued. */
	key = k_spin_lock(&keyboard_lock);
	if (report_keep) {
		memcpy(last_report, report, PNP_USB_KEYBOARD_REPORT_SIZE);
	}

	k_spin_unlock(&keyboard_lock, key);

	return 0;
}

int pnp_usb_keyboard_wait_sent(k_timeout_t timeout)
{
	k_spinlock_key_t key;
	bool cancelled;

	if (!atomic_test_bit(&keyboard_state, STATE_IN_FLIGHT)) {
		return 0;
	}

	/* Exactly one completion comes for each report that the class accepted. */
	if (k_sem_take(&sent_sem, timeout) != 0) {
		return -EAGAIN;
	}

	key = k_spin_lock(&keyboard_lock);
	cancelled = report_cancelled;
	report_cancelled = false;
	k_spin_unlock(&keyboard_lock, key);

	atomic_clear_bit(&keyboard_state, STATE_IN_FLIGHT);

	return cancelled ? -ECANCELED : 0;
}

uint8_t pnp_usb_keyboard_leds(void)
{
	return (uint8_t)atomic_get(&leds_byte);
}

void pnp_usb_keyboard_leds_listener(pnp_usb_keyboard_leds_cb_t cb, void *user_data)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&keyboard_lock);
	leds_cb = cb;
	leds_user_data = user_data;
	k_spin_unlock(&keyboard_lock, key);
}

void pnp_usb_keyboard_wake_listener(pnp_usb_keyboard_wake_cb_t cb, void *user_data)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&keyboard_lock);
	wake_cb = cb;
	wake_user_data = user_data;
	k_spin_unlock(&keyboard_lock, key);
}
