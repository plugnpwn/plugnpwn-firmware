/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A USB HID boot keyboard on the device stack. The device context, its
 * strings, its configuration and the HID interface are static. Presenting an
 * identity writes the ids and the strings into them while the stack is
 * disabled, then enables the stack; removing disables it again. The callbacks
 * of the HID class run on the stack's thread, except iface_ready(false) in a
 * removal, which usbd_disable() calls on the caller's thread. They only store,
 * copy and give semaphores.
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
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>

#include <plugnpwn/usb_keyboard.h>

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

#define KEYBOARD_CLASS_NAME "hid_0"

/* The configuration's bMaxPower, in units of 2 mA: 200 mA. */
#define KEYBOARD_MAX_POWER 100U

/* The stack sends string bytes as UTF-16 units and asserts that each is printable ASCII. */
#define STR_PRINTABLE_FIRST 0x20U
#define STR_PRINTABLE_LAST  0x7EU
#define STR_REPLACEMENT     ((uint8_t)'?')

/* The bLength of a string descriptor of @p n code units: its header, then 2 bytes per unit. */
#define STR_DESC_LENGTH(n) ((uint8_t)(sizeof(struct usb_desc_header) + (2U * (n))))

/* Bits of keyboard_state. */
#define STATE_INIT      0
#define STATE_IN_FLIGHT 1
/* Set as the last step of a successful pnp_usb_keyboard_init(). */
#define STATE_INIT_DONE 2

USBD_DEVICE_DEFINE(keyboard_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 0x0000, 0x0000);

USBD_DESC_LANG_DEFINE(keyboard_lang);

/* The strings, one printable byte per code unit, and a terminating NUL. */
static uint8_t manufacturer_str[PNP_USB_KEYBOARD_STR_MAX + 1U];
static uint8_t product_str[PNP_USB_KEYBOARD_STR_MAX + 1U];
static uint8_t serial_str[PNP_USB_KEYBOARD_STR_MAX + 1U];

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
USBD_CONFIGURATION_DEFINE(keyboard_fs_config, 0U, KEYBOARD_MAX_POWER, NULL);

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
/* The latest report that send() queued; GET_REPORT returns it. */
static uint8_t last_report[PNP_USB_KEYBOARD_REPORT_SIZE];
static bool iface_active;
static int64_t iface_active_ms;
/* The strings and the ids are written only while nothing is presented. */
static bool presented;
static uint16_t presented_vid;
static uint16_t presented_pid;

static atomic_t keyboard_state;
static atomic_t leds_byte;

/* Given by each iface_ready() and by each finished IN transfer. */
static K_SEM_DEFINE(ready_sem, 0, 1);
static K_SEM_DEFINE(sent_sem, 0, 1);

static void keyboard_iface_ready(const struct device *dev, const bool ready)
{
	k_spinlock_key_t key;

	ARG_UNUSED(dev);

	key = k_spin_lock(&keyboard_lock);
	iface_active = ready;
	if (ready) {
		iface_active_ms = k_uptime_get();
	}

	k_spin_unlock(&keyboard_lock, key);
	k_sem_give(&ready_sem);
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
		(void)atomic_set(&leds_byte, buf[0]);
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

/* Called for every finished IN transfer, a cancelled one included. */
static void keyboard_input_report_done(const struct device *dev, const uint8_t *const report)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(report);

	k_sem_give(&sent_sem);
}

/* Its presence also makes the class arm the OUT endpoint again. */
static void keyboard_output_report(const struct device *dev, const uint16_t len,
				   const uint8_t *const buf)
{
	ARG_UNUSED(dev);

	if (len > 0U) {
		(void)atomic_set(&leds_byte, buf[0]);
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

static uint8_t str_reduce(const uint16_t unit)
{
	if ((unit < STR_PRINTABLE_FIRST) || (unit > STR_PRINTABLE_LAST)) {
		return STR_REPLACEMENT;
	}

	return (uint8_t)unit;
}

static void str_write(struct usbd_desc_node *const node, uint8_t *const buf,
		      const struct pnp_usb_keyboard_str *const str)
{
	for (size_t i = 0; i < str->len; i++) {
		buf[i] = str_reduce(str->chars[i]);
	}

	buf[str->len] = '\0';
	node->bLength = STR_DESC_LENGTH(str->len);
}

static bool str_equal(const struct usbd_desc_node *const node, const uint8_t *const buf,
		      const struct pnp_usb_keyboard_str *const str)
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

int pnp_usb_keyboard_init(void)
{
	struct usbd_desc_node *const strings[] = {
		&keyboard_lang,
		&manufacturer_desc,
		&product_desc,
		&serial_desc,
	};
	int err;

	/*
	 * The keyboard has a full-speed configuration only. The stack offers
	 * high-speed descriptors under the same condition, so this is when a
	 * high-speed link would need a configuration that the keyboard lacks.
	 * The controller's driver sets its capabilities at boot, before
	 * usbd_init().
	 */
	if (USBD_SUPPORTS_HIGH_SPEED && (usbd_caps_speed(&keyboard_usbd) == USBD_SPEED_HS)) {
		return -ENOTSUP;
	}

	if (atomic_test_and_set_bit(&keyboard_state, STATE_INIT)) {
		return -EALREADY;
	}

	/* The language descriptor comes first. */
	ARRAY_FOR_EACH(strings, i) {
		err = usbd_add_descriptor(&keyboard_usbd, strings[i]);
		if (err != 0) {
			return err;
		}
	}

	err = usbd_add_configuration(&keyboard_usbd, USBD_SPEED_FS, &keyboard_fs_config);
	if (err != 0) {
		return err;
	}

	/* The only interface tells the class: the device needs no association. */
	err = usbd_device_set_code_triple(&keyboard_usbd, USBD_SPEED_FS, 0U, 0U, 0U);
	if (err != 0) {
		return err;
	}

	/* The class refuses to initialise a HID device that was not registered. */
	err = hid_device_register(hid_dev, keyboard_rdesc, sizeof(keyboard_rdesc), &keyboard_ops);
	if (err != 0) {
		return err;
	}

	err = usbd_register_class(&keyboard_usbd, KEYBOARD_CLASS_NAME, USBD_SPEED_FS, 1U);
	if (err != 0) {
		return err;
	}

	atomic_set_bit(&keyboard_state, STATE_INIT_DONE);

	return 0;
}

int pnp_usb_keyboard_present(const struct pnp_usb_keyboard_identity *id)
{
	/* The stack is initialised once and never shut down. */
	static bool stack_initialized;
	k_spinlock_key_t key;
	bool busy;
	int err;

	if (!atomic_test_bit(&keyboard_state, STATE_INIT_DONE)) {
		return -EPERM;
	}

	if (!identity_is_valid(id)) {
		return -EINVAL;
	}

	key = k_spin_lock(&keyboard_lock);
	busy = presented;
	k_spin_unlock(&keyboard_lock, key);
	if (busy) {
		return -EBUSY;
	}

	err = usbd_device_set_vid(&keyboard_usbd, id->vid);
	if (err != 0) {
		return err;
	}

	err = usbd_device_set_pid(&keyboard_usbd, id->pid);
	if (err != 0) {
		return err;
	}

	/* The device is off the bus, so the stack reads none of these now. */
	str_write(&manufacturer_desc, manufacturer_str, &id->manufacturer);
	str_write(&product_desc, product_str, &id->product);
	str_write(&serial_desc, serial_str, &id->serial);

	/* What the stack reported before this identity is of no interest to its caller. */
	k_sem_reset(&ready_sem);

	if (!stack_initialized) {
		err = usbd_init(&keyboard_usbd);
		if (err != 0) {
			return err;
		}

		stack_initialized = true;
	}

	err = usbd_enable(&keyboard_usbd);
	if (err != 0) {
		return err;
	}

	key = k_spin_lock(&keyboard_lock);
	presented = true;
	presented_vid = id->vid;
	presented_pid = id->pid;
	k_spin_unlock(&keyboard_lock, key);

	return 0;
}

int pnp_usb_keyboard_remove(void)
{
	k_spinlock_key_t key;
	bool was_presented;
	int err;

	key = k_spin_lock(&keyboard_lock);
	was_presented = presented;
	k_spin_unlock(&keyboard_lock, key);
	if (!was_presented) {
		return -EALREADY;
	}

	/* Configuration 0 cancels a report in flight; the stack's thread completes it. */
	err = usbd_disable(&keyboard_usbd);

	key = k_spin_lock(&keyboard_lock);
	presented = false;
	k_spin_unlock(&keyboard_lock, key);

	return err;
}

bool pnp_usb_keyboard_is_presented(const struct pnp_usb_keyboard_identity *id)
{
	k_spinlock_key_t key;
	bool same;

	if (!identity_is_valid(id)) {
		return false;
	}

	/* Held over the comparison: remove() waits for it before a new identity is written. */
	key = k_spin_lock(&keyboard_lock);
	same = presented && (id->vid == presented_vid) && (id->pid == presented_pid) &&
	       str_equal(&manufacturer_desc, manufacturer_str, &id->manufacturer) &&
	       str_equal(&product_desc, product_str, &id->product) &&
	       str_equal(&serial_desc, serial_str, &id->serial);
	k_spin_unlock(&keyboard_lock, key);

	return same;
}

bool pnp_usb_keyboard_ready(int64_t *since_ms)
{
	k_spinlock_key_t key;
	bool ready;

	key = k_spin_lock(&keyboard_lock);
	ready = iface_active;
	if (since_ms != NULL) {
		*since_ms = iface_active_ms;
	}

	k_spin_unlock(&keyboard_lock, key);

	return ready;
}

int pnp_usb_keyboard_wait_change(k_timeout_t timeout)
{
	/* k_sem_take() returns -EBUSY rather than -EAGAIN when it does not wait. */
	return (k_sem_take(&ready_sem, timeout) == 0) ? 0 : -EAGAIN;
}

bool pnp_usb_keyboard_suspended(void)
{
	return usbd_is_suspended(&keyboard_usbd);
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
	err = hid_device_submit_report(hid_dev, PNP_USB_KEYBOARD_REPORT_SIZE, tx_buf);
	if (err != 0) {
		return err;
	}

	atomic_set_bit(&keyboard_state, STATE_IN_FLIGHT);

	key = k_spin_lock(&keyboard_lock);
	memcpy(last_report, report, PNP_USB_KEYBOARD_REPORT_SIZE);
	k_spin_unlock(&keyboard_lock, key);

	return 0;
}

int pnp_usb_keyboard_wait_sent(k_timeout_t timeout)
{
	if (!atomic_test_bit(&keyboard_state, STATE_IN_FLIGHT)) {
		return 0;
	}

	/* Exactly one completion comes for each report that the class accepted. */
	if (k_sem_take(&sent_sem, timeout) != 0) {
		return -EAGAIN;
	}

	atomic_clear_bit(&keyboard_state, STATE_IN_FLIGHT);

	return 0;
}

uint8_t pnp_usb_keyboard_leds(void)
{
	return (uint8_t)atomic_get(&leds_byte);
}
