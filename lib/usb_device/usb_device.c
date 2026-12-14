/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The image's one device context and the set of functions that it presents.
 * The configuration, the class triple and the message callback are set once.
 * A presentation shuts down the stack of the last one, adds the strings,
 * registers the classes of the set and initialises the stack, then writes the
 * identity and the drive's texts and enables the stack; a removal only
 * disables it, and refuses while the front disk under the drive is lent. Only
 * the thread that presents and removes writes the set, the identity and the
 * texts, and the stack reads them only while it is enabled. The predicates
 * read the set and the identity under a lock.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/usbd_msc.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbd_msg.h>

#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>

#include "usb_device_internal.h"

LOG_MODULE_REGISTER(pnp_usb_device, CONFIG_PNP_USB_DEVICE_LOG_LEVEL);

/* Without it the stack calls the listener from its own thread, not from the system work queue. */
BUILD_ASSERT(IS_ENABLED(CONFIG_USBD_MSG_DEFERRED_MODE),
	     "the device needs the stack's messages on the system work queue");

/* The classes' only instances. */
#define KEYBOARD_CLASS_NAME "hid_0"
#define DRIVE_CLASS_NAME    "msc_0"

#define FN_ALL (PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE)

/* The configuration's bMaxPower, in units of 2 mA: 200 mA. */
#define DEVICE_MAX_POWER 100U

/* The stack sends string bytes as UTF-16 units and asserts that each is printable ASCII. */
#define STR_PRINTABLE_FIRST 0x20U
#define STR_PRINTABLE_LAST  0x7EU
#define STR_REPLACEMENT     ((uint8_t)'?')

/* The bLength of a string descriptor of @p n code units: its header, then 2 bytes per unit. */
#define STR_DESC_LENGTH(n) ((uint8_t)(sizeof(struct usb_desc_header) + (2U * (n))))

/* Bits of device_state. */
#define STATE_INIT      0
/* Set as the last step of a successful pnp_usb_device_init(). */
#define STATE_INIT_DONE 1
/* The keyboard's HID device is registered. */
#define STATE_KEYBOARD  2

USBD_DEVICE_DEFINE(device_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 0x0000, 0x0000);

USBD_DESC_LANG_DEFINE(device_lang);

/* The strings, one printable byte per code unit, and a terminating NUL. */
static uint8_t manufacturer_str[PNP_USB_STR_MAX + 1U];
static uint8_t product_str[PNP_USB_STR_MAX + 1U];
static uint8_t serial_str[PNP_USB_STR_MAX + 1U];

/*
 * Built by hand, because their contents change at run time. utype takes a
 * value of enum usbd_str_desc_utype, which usbd.h keeps internal: check it on
 * every new Zephyr base. Each string starts empty.
 */
static struct usbd_desc_node manufacturer_desc = {
	.str.utype = USBD_DUT_STRING_MANUFACTURER,
	.str.ascii7 = true,
	.ptr = manufacturer_str,
	.bLength = STR_DESC_LENGTH(0U),
	.bDescriptorType = USB_DESC_STRING,
};

static struct usbd_desc_node product_desc = {
	.str.utype = USBD_DUT_STRING_PRODUCT,
	.str.ascii7 = true,
	.ptr = product_str,
	.bLength = STR_DESC_LENGTH(0U),
	.bDescriptorType = USB_DESC_STRING,
};

static struct usbd_desc_node serial_desc = {
	.str.utype = USBD_DUT_STRING_SERIAL_NUMBER,
	.str.ascii7 = true,
	.ptr = serial_str,
	.bLength = STR_DESC_LENGTH(0U),
	.bDescriptorType = USB_DESC_STRING,
};

/* Bus-powered, without remote wakeup, without a string. */
USBD_CONFIGURATION_DEFINE(device_fs_config, 0U, DEVICE_MAX_POWER, NULL);

/* The INQUIRY texts, each of exactly its length and a terminating NUL. */
static char drive_vendor[PNP_USB_DRIVE_VENDOR_LEN + 1U];
static char drive_product[PNP_USB_DRIVE_PRODUCT_LEN + 1U];
static char drive_revision[PNP_USB_DRIVE_REVISION_LEN + 1U];

#if defined(CONFIG_PNP_USB_DEVICE_DRIVE)
/* The image's only logical unit. The class reads the texts at each INQUIRY. */
USBD_DEFINE_MSC_LUN(drive, CONFIG_PNP_USB_DEVICE_DISK, drive_vendor, drive_product, drive_revision);
#endif

/* Guards the state below it, which the presenting thread writes and any thread reads. */
static struct k_spinlock device_lock;
static uint32_t presented_functions;
static uint16_t presented_vid;
static uint16_t presented_pid;
static void (*device_listener)(const struct usbd_msg *msg);

static atomic_t device_state;

/* Whether the stack is initialised. Only the presenting thread reads and writes it. */
static bool stack_initialized;

/* Given by each message, presentation and removal. */
static K_SEM_DEFINE(event_sem, 0, 1);

/* Runs on the system work queue. */
static void device_msg_cb(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	void (*listener)(const struct usbd_msg *msg);
	k_spinlock_key_t key;

	ARG_UNUSED(ctx);

	LOG_DBG("%s", usbd_msg_type_string(msg->type));

	key = k_spin_lock(&device_lock);
	listener = device_listener;
	k_spin_unlock(&device_lock, key);

	if (listener != NULL) {
		listener(msg);
	}

	k_sem_give(&event_sem);
}

/*
 * present() and remove() may sleep, and the stack's messages, the listener
 * among them, run on the system work queue.
 */
bool pnp_usb_device_caller_is_allowed(void)
{
	return !k_is_in_isr() && (k_current_get() != k_work_queue_thread_get(&k_sys_work_q));
}

static bool str_is_valid(const struct pnp_usb_str *const str)
{
	return (str->len <= PNP_USB_STR_MAX) && ((str->chars != NULL) || (str->len == 0U));
}

static bool identity_is_valid(const struct pnp_usb_identity *const id)
{
	return (id != NULL) && str_is_valid(&id->manufacturer) && str_is_valid(&id->product) &&
	       str_is_valid(&id->serial);
}

static bool texts_are_valid(const struct pnp_usb_drive_texts *const texts)
{
	return (texts != NULL) && (texts->vendor != NULL) && (texts->product != NULL) &&
	       (texts->revision != NULL);
}

static uint8_t str_reduce(const uint16_t unit)
{
	if ((unit < STR_PRINTABLE_FIRST) || (unit > STR_PRINTABLE_LAST)) {
		return STR_REPLACEMENT;
	}

	return (uint8_t)unit;
}

static void str_write(struct usbd_desc_node *const node, uint8_t *const buf,
		      const struct pnp_usb_str *const str)
{
	for (size_t i = 0; i < str->len; i++) {
		buf[i] = str_reduce(str->chars[i]);
	}

	buf[str->len] = '\0';
	node->bLength = STR_DESC_LENGTH(str->len);
}

static bool str_equal(const struct usbd_desc_node *const node, const uint8_t *const buf,
		      const struct pnp_usb_str *const str)
{
	if (node->bLength != STR_DESC_LENGTH(str->len)) {
		return false;
	}

	for (size_t i = 0; i < str->len; i++) {
		if (buf[i] != str_reduce(str->chars[i])) {
			return false;
		}
	}

	return true;
}

/*
 * The class copies each text with strncpy() into a field of exactly its
 * length, so a shorter text would end in zero bytes: it is padded with spaces.
 */
static void text_write(char *const buf, const size_t len, const char *const text)
{
	size_t i = 0U;

	for (; (i < len) && (text[i] != '\0'); i++) {
		buf[i] = (char)str_reduce((uint8_t)text[i]);
	}

	for (; i < len; i++) {
		buf[i] = ' ';
	}

	buf[len] = '\0';
}

/*
 * The last removal cancelled the transfers in flight. The stack's thread hands
 * each one to its class, and the mass storage class takes it in its own thread,
 * at the system work queue's priority: a caller at that priority or a higher
 * one is not preempted for them. The sleep lets them run before the shutdown
 * takes the context from the classes.
 */
static void stack_shutdown(void)
{
	k_msleep(1);

	/* It removes the strings and the classes whatever the stack's state, and returns 0. */
	(void)usbd_shutdown(&device_usbd);
	stack_initialized = false;
}

/* Every step of a presentation after the shutdown of the last one. */
static int stack_start(const uint32_t functions, const struct pnp_usb_identity *const id,
		       const struct pnp_usb_drive_texts *const texts)
{
	/* All four in every set: the device descriptor keeps the string indexes of the first. */
	struct usbd_desc_node *const strings[] = {
		&device_lang,
		&manufacturer_desc,
		&product_desc,
		&serial_desc,
	};
	int err;

	/* The language descriptor comes first. */
	ARRAY_FOR_EACH(strings, i) {
		err = usbd_add_descriptor(&device_usbd, strings[i]);
		if (err != 0) {
			return err;
		}
	}

	/* In this order, so that the keyboard is interface 0 in every set that holds it. */
	if ((functions & PNP_USB_FN_KEYBOARD) != 0U) {
		err = usbd_register_class(&device_usbd, KEYBOARD_CLASS_NAME, USBD_SPEED_FS, 1U);
		if (err != 0) {
			return err;
		}
	}

	if ((functions & PNP_USB_FN_DRIVE) != 0U) {
		err = usbd_register_class(&device_usbd, DRIVE_CLASS_NAME, USBD_SPEED_FS, 1U);
		if (err != 0) {
			return err;
		}
	}

	err = usbd_init(&device_usbd);
	if (err != 0) {
		return err;
	}

	stack_initialized = true;

	/* The stack is disabled, and reads none of these until it is enabled. */
	err = usbd_device_set_vid(&device_usbd, id->vid);
	if (err != 0) {
		return err;
	}

	err = usbd_device_set_pid(&device_usbd, id->pid);
	if (err != 0) {
		return err;
	}

	str_write(&manufacturer_desc, manufacturer_str, &id->manufacturer);
	str_write(&product_desc, product_str, &id->product);
	str_write(&serial_desc, serial_str, &id->serial);

	/* Without the drive function, present() refused a set with the drive before. */
	if (IS_ENABLED(CONFIG_PNP_USB_DEVICE_DRIVE) && ((functions & PNP_USB_FN_DRIVE) != 0U)) {
		text_write(drive_vendor, PNP_USB_DRIVE_VENDOR_LEN, texts->vendor);
		text_write(drive_product, PNP_USB_DRIVE_PRODUCT_LEN, texts->product);
		text_write(drive_revision, PNP_USB_DRIVE_REVISION_LEN, texts->revision);
	}

	/* The last step, and one that leaves the stack disabled when it fails. */
	return usbd_enable(&device_usbd);
}

int pnp_usb_device_init(void)
{
	int err;

	/*
	 * The device has a full-speed configuration only. The stack offers
	 * high-speed descriptors under the same condition, so this is when a
	 * high-speed link would need a configuration that the device lacks. The
	 * controller's driver sets its capabilities at boot, before usbd_init().
	 */
	if (USBD_SUPPORTS_HIGH_SPEED && (usbd_caps_speed(&device_usbd) == USBD_SPEED_HS)) {
		return -ENOTSUP;
	}

	if (atomic_test_and_set_bit(&device_state, STATE_INIT)) {
		return -EALREADY;
	}

	/* A shutdown of the stack keeps the configuration, the triple and the callback. */
	err = usbd_add_configuration(&device_usbd, USBD_SPEED_FS, &device_fs_config);
	if (err != 0) {
		return err;
	}

	/* No function has an interface association, so the device needs none. */
	err = usbd_device_set_code_triple(&device_usbd, USBD_SPEED_FS, 0U, 0U, 0U);
	if (err != 0) {
		return err;
	}

	err = usbd_msg_register_cb(&device_usbd, device_msg_cb);
	if (err != 0) {
		return err;
	}

	atomic_set_bit(&device_state, STATE_INIT_DONE);

	return 0;
}

int pnp_usb_device_keyboard_available(void)
{
	/* The -EALREADY that the keyboard accepted may follow an init that failed. */
	if (!atomic_test_bit(&device_state, STATE_INIT_DONE)) {
		return -EPERM;
	}

	atomic_set_bit(&device_state, STATE_KEYBOARD);

	return 0;
}

int pnp_usb_device_present(uint32_t functions, const struct pnp_usb_identity *id,
			   const struct pnp_usb_drive_texts *texts)
{
	const bool keyboard = (functions & PNP_USB_FN_KEYBOARD) != 0U;
	const bool drive = (functions & PNP_USB_FN_DRIVE) != 0U;
	k_spinlock_key_t key;
	int err;

	if (!pnp_usb_device_caller_is_allowed() ||
	    !atomic_test_bit(&device_state, STATE_INIT_DONE)) {
		return -EPERM;
	}

	if ((functions == 0U) || ((functions & ~FN_ALL) != 0U)) {
		return -EINVAL;
	}

	if (drive && !IS_ENABLED(CONFIG_PNP_USB_DEVICE_DRIVE)) {
		return -ENOTSUP;
	}

	if (keyboard && !atomic_test_bit(&device_state, STATE_KEYBOARD)) {
		return -EPERM;
	}

	if (!identity_is_valid(id)) {
		return -EINVAL;
	}

	/* A set with the drive always has a serial number. */
	if (drive && (!texts_are_valid(texts) || (id->serial.len == 0U))) {
		return -EINVAL;
	}

	if (pnp_usb_device_functions() != 0U) {
		return -EBUSY;
	}

	if (stack_initialized) {
		stack_shutdown();
	}

	err = stack_start(functions, id, texts);
	if (err != 0) {
		LOG_ERR("set 0x%x not presented: %d", (unsigned int)functions, err);
		/* No string or class stays linked, and the next presentation starts clean. */
		stack_shutdown();
		return err;
	}

	key = k_spin_lock(&device_lock);
	presented_functions = functions;
	presented_vid = id->vid;
	presented_pid = id->pid;
	k_spin_unlock(&device_lock, key);

	k_sem_give(&event_sem);

	return 0;
}

int pnp_usb_device_remove(void)
{
	k_spinlock_key_t key;
	uint32_t functions;
	int err;

	if (!pnp_usb_device_caller_is_allowed()) {
		return -EPERM;
	}

	functions = pnp_usb_device_functions();
	if (functions == 0U) {
		return -EALREADY;
	}

	/*
	 * While the front disk is lent, the class's thread may be inside a call of
	 * the card, and the stack cannot wait for it to leave.
	 */
	if (IS_ENABLED(CONFIG_PNP_DRIVE) && ((functions & PNP_USB_FN_DRIVE) != 0U) &&
	    pnp_drive_is_lent()) {
		return -EBUSY;
	}

	/*
	 * Configuration 0 disables the classes and cancels their transfers. The
	 * device leaves the bus only where the controller's driver drops its
	 * pull-up in its disable function, and no test can show it, since every
	 * USB suite runs on the virtual controller pair: check the driver on every
	 * new Zephyr base.
	 */
	err = usbd_disable(&device_usbd);
	if (err != 0) {
		LOG_ERR("disable failed: %d", err);
	}

	/* Waits for a comparison in progress, before a presentation writes another identity. */
	key = k_spin_lock(&device_lock);
	presented_functions = 0U;
	k_spin_unlock(&device_lock, key);

	k_sem_give(&event_sem);

	return err;
}

uint32_t pnp_usb_device_functions(void)
{
	k_spinlock_key_t key;
	uint32_t functions;

	key = k_spin_lock(&device_lock);
	functions = presented_functions;
	k_spin_unlock(&device_lock, key);

	return functions;
}

bool pnp_usb_device_is_presented(uint32_t functions, const struct pnp_usb_identity *id)
{
	k_spinlock_key_t key;
	bool same;

	if ((functions == 0U) || !identity_is_valid(id)) {
		return false;
	}

	/* Held over the comparison: remove() waits for it before a new identity is written. */
	key = k_spin_lock(&device_lock);
	same = (presented_functions == functions) && (id->vid == presented_vid) &&
	       (id->pid == presented_pid) &&
	       str_equal(&manufacturer_desc, manufacturer_str, &id->manufacturer) &&
	       str_equal(&product_desc, product_str, &id->product) &&
	       str_equal(&serial_desc, serial_str, &id->serial);
	k_spin_unlock(&device_lock, key);

	return same;
}

bool pnp_usb_device_configured(void)
{
	/*
	 * The stack has no public accessor for its protocol state. The context
	 * is public, and the state an aligned enum that the stack writes whole,
	 * so a read without a lock sees one value or the next: check the member
	 * on every new Zephyr base. A removal leaves the state as it was, and
	 * the next usbd_init() clears it.
	 */
	return (pnp_usb_device_functions() != 0U) &&
	       (device_usbd.ch9_data.state == USBD_STATE_CONFIGURED);
}

bool pnp_usb_device_suspended(void)
{
	return (pnp_usb_device_functions() != 0U) && usbd_is_suspended(&device_usbd);
}

int pnp_usb_device_wait_event(k_timeout_t timeout)
{
	/* k_sem_take() returns -EBUSY rather than -EAGAIN when it does not wait. */
	return (k_sem_take(&event_sem, timeout) == 0) ? 0 : -EAGAIN;
}

void pnp_usb_device_set_listener(void (*cb)(const struct usbd_msg *msg))
{
	k_spinlock_key_t key;

	key = k_spin_lock(&device_lock);
	device_listener = cb;
	k_spin_unlock(&device_lock, key);
}
