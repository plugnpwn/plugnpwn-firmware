/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief A USB HID boot keyboard whose identity is set at run time.
 *
 * The keyboard is the keyboard function of the USB device library
 * (plugnpwn/usb_device.h), whose device context is on the controller
 * zephyr_udc0, at full speed only, with the device class triple 0/0/0 and one
 * bus-powered configuration of 200 mA without remote wakeup. The keyboard's
 * interface is the image's only enabled zephyr,hid-device node, which the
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
 * another; each presentation starts the device stack afresh. It sends 8-byte
 * reports, one at a time, keeps the LED byte that the host sets and hands each
 * output report to a listener. A second listener hears each change of the
 * interface and each finished report.
 *
 * Every function but pnp_usb_keyboard_is_presented(), pnp_usb_keyboard_ready(),
 * pnp_usb_keyboard_suspended() and pnp_usb_keyboard_leds() is called from one
 * thread at a time. Those four may be called from any thread.
 * pnp_usb_keyboard_leds_listener() and pnp_usb_keyboard_wake_listener() too are
 * called from one thread at a time, at any time, before or after
 * pnp_usb_keyboard_init(). The listeners that they set must not block and may
 * call those four. The listener of output reports runs in the device stack's
 * thread, and so does the listener of changes, but for the leave of a removal,
 * which runs in the thread that removes.
 * pnp_usb_keyboard_init(), pnp_usb_keyboard_present() and
 * pnp_usb_keyboard_remove() are never called at the same time as
 * pnp_usb_device_init(), pnp_usb_device_present() or pnp_usb_device_remove().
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
 * Sets the device up with pnp_usb_device_init(), unless it was set up before,
 * registers the HID device with the library's report descriptor and
 * callbacks, and makes the keyboard available to the device library. It does
 * not initialise the device stack: each pnp_usb_keyboard_present() does.
 *
 * @retval 0 The keyboard is set up.
 * @retval -ENOTSUP The device stack supports high speed
 *         (CONFIG_USBD_MAX_SPEED_HIGH) and zephyr_udc0 is a high-speed
 *         controller; the keyboard has a full-speed configuration only.
 * @retval -EALREADY The function was called before.
 * @retval -errno The device library or the HID class refused a step; the
 *         keyboard cannot be presented.
 */
int pnp_usb_keyboard_init(void);

/**
 * @brief Present the keyboard to the host with an identity.
 *
 * Resets the semaphore of pnp_usb_keyboard_wait_change(), then presents the
 * keyboard set with pnp_usb_device_present(): it shuts down the device stack
 * of the last presentation, initialises the stack afresh with the keyboard,
 * sets the ids, writes each string into the device library's buffer, one byte
 * per code unit, a unit outside 0x20 to 0x7E as '?', and enables the stack,
 * and the device connects to the host.
 *
 * The caller chooses when the first call comes: the device stack must not be
 * initialised before it.
 *
 * @param id The identity. Its strings are copied.
 *
 * @retval 0 The device is enabled; the identity is presented.
 * @retval -EPERM pnp_usb_keyboard_init() has not completed, or the caller is an
 *         interrupt or the system work queue.
 * @retval -EINVAL @p id is NULL, a string is longer than PNP_USB_KEYBOARD_STR_MAX,
 *         or a string has a length but no code units.
 * @retval -EBUSY A set is presented, the keyboard's or another:
 *         pnp_usb_keyboard_remove() or pnp_usb_device_remove() comes first.
 * @retval -errno A step of the device stack failed; nothing is presented.
 */
int pnp_usb_keyboard_present(const struct pnp_usb_keyboard_identity *id);

/**
 * @brief Take the keyboard off the bus.
 *
 * Removes the keyboard set with pnp_usb_device_remove(): it disables the
 * device stack, and the device leaves the bus. A report in flight is
 * cancelled; its completion comes from the stack's thread, and
 * pnp_usb_keyboard_wait_sent() takes it and returns -ECANCELED. Once the stack
 * is disabled, whatever it reported, the identity is no longer presented; a
 * refusal changes nothing. A set that holds the drive as well is not removed
 * here, but with pnp_usb_device_remove(), after the disk is taken away from
 * the drive.
 *
 * @retval 0 The device has left the bus.
 * @retval -EALREADY No set is presented.
 * @retval -EBUSY A set with the drive is presented.
 * @retval -EPERM The caller is an interrupt or the system work queue.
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
 * @retval true A set with the keyboard is presented, the keyboard alone or
 *         with the drive, with @p id.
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
 * @retval true A host has configured the device (pnp_usb_device_configured())
 *         and the interface is in the active configuration.
 * @retval false The device is not configured, or the interface is not in the
 *         active configuration.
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
 * @retval true A set with the keyboard is presented, and the device stack
 *         reports the bus suspended (pnp_usb_device_suspended()).
 * @retval false No set with the keyboard is presented, or the device stack
 *         does not report the bus suspended.
 */
bool pnp_usb_keyboard_suspended(void);

/**
 * @brief Send one report to the host.
 *
 * Copies the report into the library's transmit buffer and queues it on the
 * interrupt IN endpoint. The report is then in flight until
 * pnp_usb_keyboard_wait_sent() takes its completion. Only a report that this
 * function queued since the interface joined the active configuration becomes
 * the one that a GET_REPORT of the host returns.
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
 * A report finishes when the host has taken it, or when the device stack has
 * cancelled its transfer before the host took it. The HID class completes both
 * alike, so a report that is still queued when the interface leaves the active
 * configuration counts as cancelled: at a bus reset or a Set Configuration of
 * the host, which the class reports, and as pnp_usb_keyboard_remove() starts.
 * A GET_REPORT of the host returns the last report queued since the interface
 * joined the active configuration, and the empty report, all bytes 0, before
 * the first one. It never returns a report that pnp_usb_keyboard_send() was
 * still queueing when the interface left the configuration, even one that the
 * host then takes.
 *
 * A report that the host takes while pnp_usb_keyboard_remove() runs, before the
 * stack has stopped the endpoint, is reported cancelled, and so may be a report
 * that is queued while the stack handles a Set Configuration of the host, which
 * the host then takes. Two cancellations are reported as taken: a Set Interface
 * of the host restarts the endpoint while the interface stays in the
 * configuration, which the class does not report; and pnp_usb_device_remove(),
 * which removes a set with the drive, does not pass through this library, so
 * the stack may complete the report before the class reports that the
 * interface left.
 *
 * @param timeout How long to wait.
 *
 * @retval 0 The host took the report, or nothing is in flight.
 * @retval -ECANCELED The report was cancelled before the host took it; nothing
 *         is in flight any more.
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

/**
 * @brief A listener of the host's output reports.
 *
 * Runs in the device stack's thread and must not block. Of this library it may
 * call only the four functions that any thread may call.
 *
 * @param leds The report's first byte, which pnp_usb_keyboard_leds() already
 *        returns.
 * @param user_data The argument that was set with the listener.
 */
typedef void (*pnp_usb_keyboard_leds_cb_t)(uint8_t leds, void *user_data);

/**
 * @brief Set the one listener of output reports; NULL removes it.
 *
 * The listener is called for every output report of at least one byte that the
 * host sends, through a SET_REPORT of the output report with report ID 0 or
 * through the interrupt OUT endpoint, in the order in which the reports arrive,
 * each time after the report's first byte is stored. Two equal reports are two
 * calls; a report of no byte is none. A report that the stack handles after
 * this function has returned goes to the new listener, and to none after NULL.
 *
 * The listener and its argument are stored and read together under the
 * library's lock, and the listener is called outside the lock. The function may
 * be called at any time, before or after pnp_usb_keyboard_init().
 *
 * @param cb The listener, or NULL for none. It runs in the device stack's
 *        thread and must not block.
 * @param user_data Passed to @p cb with each report.
 */
void pnp_usb_keyboard_leds_listener(pnp_usb_keyboard_leds_cb_t cb, void *user_data);

/**
 * @brief A listener of the keyboard's changes and finished reports.
 *
 * Runs in the device stack's thread, but for the leave of a removal, which runs
 * in the thread that removes the set. It must not block. Of this library it may
 * call only the four functions that any thread may call.
 *
 * @param user_data The argument that was set with the listener.
 */
typedef void (*pnp_usb_keyboard_wake_cb_t)(void *user_data);

/**
 * @brief Set the one listener of changes and finished reports; NULL removes it.
 *
 * The listener is called once after each change of the interface, each time
 * the HID class reports that the interface joined or left the active
 * configuration, and once after each report in flight has finished, whether
 * the host took it or its transfer ended without the host taking it. It is not
 * called for an output report: that is the other listener's. No call means no
 * change: the removal of a keyboard that no host has configured is no leave.
 *
 * Each call comes after the library has recorded the change and given the
 * semaphore of pnp_usb_keyboard_wait_change() or pnp_usb_keyboard_wait_sent(),
 * so a thread that the listener wakes reads the new state with
 * pnp_usb_keyboard_ready() and takes a finished report's result with
 * pnp_usb_keyboard_wait_sent(K_NO_WAIT). Inside the call for a leave,
 * pnp_usb_keyboard_ready() already returns false. Inside the call for a join it
 * still returns false when the device was only addressed: the class reports the
 * join while the stack carries out the host's Set Configuration, and the stack
 * marks the device configured after the call has returned, in the same thread,
 * which is cooperative. A thread that the call wakes runs after that and reads
 * true, unless the listener yields: a thread that runs inside the call still
 * reads false. When the host sets the configuration again while the device is
 * configured, the device stays configured, so inside the call for that join it
 * returns true.
 *
 * The listener runs in the device stack's thread, but for the leave of a
 * removal, which runs in the thread that removes the set with
 * pnp_usb_keyboard_remove() or pnp_usb_device_remove(). The listener and its
 * argument are stored and read together under the library's lock, and the
 * listener is called outside the lock. The function may be called at any time,
 * before or after pnp_usb_keyboard_init(). A change that the stack handles
 * after this function has returned goes to the new listener, and to none after
 * NULL. A listener that was replaced or removed may still be called once, for a
 * change that was on its way when this function ran.
 *
 * @param cb The listener, or NULL for none. It must not block.
 * @param user_data Passed to @p cb with each call.
 */
void pnp_usb_keyboard_wake_listener(pnp_usb_keyboard_wake_cb_t cb, void *user_data);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_USB_KEYBOARD_H_ */
