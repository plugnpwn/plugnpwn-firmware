/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief A USB HID boot keyboard whose identity is set at run time.
 *
 * The library defines a device context of the USB device stack on the
 * controller zephyr_udc0, at full speed only, with the device class triple
 * 0/0/0 and one bus-powered configuration of 200 mA without remote wakeup. Its
 * one interface is the image's only enabled zephyr,hid-device node, which the
 * image declares: protocol-code "keyboard", in-report-size 8,
 * in-polling-period-us 1000, out-report-size 8, out-polling-period-us 1000,
 * and no label, so that the interface has no string. The report descriptor is
 * the boot keyboard's, with key usages up to 0xE7.
 *
 * The LED report is one byte. In an OUT endpoint of one byte it would be a
 * full packet, after which the controller drivers wait for more data before
 * they end the transfer: the class's buffers are larger than the report. An
 * endpoint of 8 bytes makes the report a short packet, which ends it.
 *
 * The vendor and product ids and the manufacturer, product and serial number
 * strings are set each time the keyboard is presented to the host. The
 * keyboard can be removed and presented again, with the same identity or
 * another, without a shutdown of the device stack. It sends 8-byte reports,
 * one at a time, and keeps the LED byte that the host sets.
 *
 * Every function but pnp_usb_keyboard_is_presented(), pnp_usb_keyboard_ready(),
 * pnp_usb_keyboard_suspended() and pnp_usb_keyboard_leds() is called from one
 * thread at a time. Those four may be called from any thread.
 *
 * Available with CONFIG_PNP_USB_KEYBOARD.
 */

#ifndef PLUGNPWN_USB_KEYBOARD_H_
#define PLUGNPWN_USB_KEYBOARD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_usb_keyboard USB keyboard with a run-time identity
 * @{
 */

/** Size of a report: the modifier byte, a reserved byte and six key usages. */
#define PNP_USB_KEYBOARD_REPORT_SIZE 8U

/** Largest number of code units in a string of the identity. */
#define PNP_USB_KEYBOARD_STR_MAX 32U

/** A string of the identity. */
struct pnp_usb_keyboard_str {
	/** UTF-16 code units; may be NULL when @p len is 0. */
	const uint16_t *chars;
	/** Number of code units, at most PNP_USB_KEYBOARD_STR_MAX. */
	size_t len;
};

/** What the host sees of the keyboard: its ids and its three strings. */
struct pnp_usb_keyboard_identity {
	/** Vendor id. */
	uint16_t vid;
	/** Product id. */
	uint16_t pid;
	/** Manufacturer string. */
	struct pnp_usb_keyboard_str manufacturer;
	/** Product string. */
	struct pnp_usb_keyboard_str product;
	/** Serial number string. */
	struct pnp_usb_keyboard_str serial;
};

/**
 * @brief Set the keyboard up in the device stack.
 *
 * Adds the language descriptor and the manufacturer, product and serial number
 * strings to the device context, then the configuration and the class triple,
 * registers the HID device with the library's report descriptor and callbacks,
 * and registers its class in the configuration. It does not initialise the
 * device stack: the first pnp_usb_keyboard_present() does.
 *
 * @retval 0 The keyboard is set up.
 * @retval -ENOTSUP The device stack supports high speed
 *         (CONFIG_USBD_MAX_SPEED_HIGH) and zephyr_udc0 is a high-speed
 *         controller; the keyboard has a full-speed configuration only.
 * @retval -EALREADY The function was called before.
 * @retval -errno The device stack or the HID class refused a step; the keyboard
 *         cannot be presented.
 */
int pnp_usb_keyboard_init(void);

/**
 * @brief Present the keyboard to the host with an identity.
 *
 * Sets the ids, then writes each string into the library's buffer, one byte
 * per code unit, a unit outside 0x20 to 0x7E as '?', and resets the semaphore
 * of pnp_usb_keyboard_wait_change(). The first call then initialises the device
 * stack, which stays initialised. Every call then enables the stack, and the
 * device connects to the host.
 *
 * The caller chooses when the first call comes: the device stack must not be
 * initialised before it.
 *
 * @param id The identity. Its strings are copied.
 *
 * @retval 0 The device is enabled; the identity is presented.
 * @retval -EPERM pnp_usb_keyboard_init() has not completed.
 * @retval -EINVAL @p id is NULL, a string is longer than PNP_USB_KEYBOARD_STR_MAX,
 *         or a string has a length but no code units.
 * @retval -EBUSY An identity is presented: pnp_usb_keyboard_remove() comes first.
 * @retval -errno Setting an id, usbd_init() or usbd_enable() failed; nothing is
 *         presented.
 */
int pnp_usb_keyboard_present(const struct pnp_usb_keyboard_identity *id);

/**
 * @brief Take the keyboard off the bus.
 *
 * Disables the device stack, and the device leaves the bus. A report in flight
 * is cancelled; its completion comes from the stack's thread, and
 * pnp_usb_keyboard_wait_sent() takes it. Whatever the result, the identity is
 * no longer presented.
 *
 * @retval 0 The device has left the bus.
 * @retval -EALREADY No identity is presented.
 * @retval -errno usbd_disable() reported an error.
 */
int pnp_usb_keyboard_remove(void);

/**
 * @brief Tell whether the keyboard is presented with an identity.
 *
 * Compares the ids, and the strings as they were presented: after the
 * reduction of pnp_usb_keyboard_present(), so that two code units that both
 * become '?' compare equal.
 *
 * @param id The identity to compare.
 *
 * @retval true The keyboard is presented, with @p id.
 * @retval false Nothing is presented, another identity is, or @p id is NULL or
 *         not valid for pnp_usb_keyboard_present().
 */
bool pnp_usb_keyboard_is_presented(const struct pnp_usb_keyboard_identity *id);

/**
 * @brief Tell whether the host has configured the keyboard.
 *
 * @param since_ms If not NULL, receives the uptime in milliseconds at which the
 *        interface last joined the active configuration, or 0 if it never did.
 *
 * @retval true The interface is in the active configuration.
 * @retval false The interface is not in the active configuration.
 */
bool pnp_usb_keyboard_ready(int64_t *since_ms);

/**
 * @brief Wait until the interface joins or leaves the active configuration.
 *
 * Each such change gives a semaphore with a limit of one, which this function
 * takes. pnp_usb_keyboard_present() resets it. Read pnp_usb_keyboard_ready()
 * after each take.
 *
 * @param timeout How long to wait.
 *
 * @retval 0 A change came.
 * @retval -EAGAIN No change came within @p timeout.
 */
int pnp_usb_keyboard_wait_change(k_timeout_t timeout);

/**
 * @brief Tell whether the host has suspended the bus.
 *
 * @retval true The device stack reports the bus suspended.
 * @retval false The device stack does not report the bus suspended.
 */
bool pnp_usb_keyboard_suspended(void);

/**
 * @brief Send one report to the host.
 *
 * Copies the report into the library's transmit buffer and queues it on the
 * interrupt IN endpoint. The report is then in flight until
 * pnp_usb_keyboard_wait_sent() takes its completion. Only a report that this
 * function queued becomes the one that a GET_REPORT of the host returns.
 *
 * @param report The modifier byte, a reserved byte and six key usages.
 *
 * @retval 0 The report is in flight.
 * @retval -EBUSY A report is in flight.
 * @retval -EACCES The interface is not in the active configuration.
 * @retval -EPERM The bus is suspended.
 * @retval -ENOMEM The class had no buffer for the transfer.
 * @retval -errno The endpoint refused the transfer.
 */
int pnp_usb_keyboard_send(const uint8_t report[PNP_USB_KEYBOARD_REPORT_SIZE]);

/**
 * @brief Wait until the report in flight has finished.
 *
 * A report finishes when the host has taken it or when its transfer was
 * cancelled, for example by pnp_usb_keyboard_remove(); the class does not tell
 * which.
 *
 * @param timeout How long to wait.
 *
 * @retval 0 Nothing is in flight.
 * @retval -EAGAIN The report is still in flight after @p timeout.
 */
int pnp_usb_keyboard_wait_sent(k_timeout_t timeout);

/**
 * @brief Read the LED byte that the host set.
 *
 * @return The last byte the host sent as an output report, through the
 *         interrupt OUT endpoint or a SET_REPORT; 0 before the first. Bit 0 is
 *         Num Lock, bit 1 Caps Lock, bit 2 Scroll Lock, bit 3 Compose and
 *         bit 4 Kana.
 */
uint8_t pnp_usb_keyboard_leds(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_USB_KEYBOARD_H_ */
