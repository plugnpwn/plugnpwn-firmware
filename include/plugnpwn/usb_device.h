/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The USB device and the set of functions that it presents.
 *
 * The library defines the image's one device context of the USB device stack,
 * on the controller zephyr_udc0, at full speed only, with the device class
 * triple 0/0/0 and one bus-powered configuration of 200 mA without remote
 * wakeup and without a string. It presents a set of functions to the host:
 * the keyboard, the drive, or both. When no set is presented, the device is
 * off the bus.
 *
 * Every set is presented with an identity: the vendor and product ids and the
 * manufacturer, product and serial number strings. The device release number
 * is the device stack's, the same in every set. The keyboard is interface 0
 * in every set that holds it, and the drive comes after it.
 *
 * Each presentation starts the device stack afresh, because the stack fixes
 * its classes while it is initialised: it shuts down the stack of the last
 * presentation, registers the classes of the new set and initialises the
 * stack again, which also clears the protocol state that the host left. A
 * removal only disables the stack, and the device leaves the bus. The next
 * presentation first sleeps for a millisecond, so that the stack's thread and
 * the class threads take every transfer that the removal cancelled, and only
 * then shuts the stack down.
 *
 * That millisecond serves the drain of the controller's events, not the
 * detach. How long the device stays off the bus between a removal, or the
 * early connect's disconnect, and the next presentation is the caller's to
 * keep, long enough for the host to see the device go.
 *
 * The keyboard function is the HID interface of the keyboard library
 * (CONFIG_PNP_USB_KEYBOARD): a set with the keyboard can be presented once
 * pnp_usb_keyboard_init() has completed. The drive function
 * (CONFIG_PNP_USB_DEVICE_DRIVE) is the mass storage class's only logical unit,
 * on the disk that CONFIG_PNP_USB_DEVICE_DISK names, with INQUIRY texts that
 * each presentation sets. With it, the library counts the command blocks that
 * the host sends to the drive.
 *
 * pnp_usb_device_init(), pnp_usb_device_present() and pnp_usb_device_remove()
 * are called from one thread at a time, and never at the same time as
 * pnp_usb_keyboard_init(), pnp_usb_keyboard_present() or
 * pnp_usb_keyboard_remove(), which call them. The other functions may be
 * called from any thread.
 *
 * Available with CONFIG_PNP_USB_DEVICE.
 */

#ifndef PLUGNPWN_USB_DEVICE_H_
#define PLUGNPWN_USB_DEVICE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/usb/usbd_msg.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_usb_device USB device with a set of functions
 * @{
 */

/** The keyboard function. */
#define PNP_USB_FN_KEYBOARD BIT(0)

/** The drive function. */
#define PNP_USB_FN_DRIVE BIT(1)

/** Largest number of code units in a string of the identity. */
#define PNP_USB_STR_MAX 32U

/** Length of the drive's vendor identification in INQUIRY data. */
#define PNP_USB_DRIVE_VENDOR_LEN 8U

/** Length of the drive's product identification in INQUIRY data. */
#define PNP_USB_DRIVE_PRODUCT_LEN 16U

/** Length of the drive's product revision level in INQUIRY data. */
#define PNP_USB_DRIVE_REVISION_LEN 4U

/** A string of the identity. */
struct pnp_usb_str {
	/** UTF-16 code units; may be NULL when @p len is 0. */
	const uint16_t *chars;
	/** Number of code units, at most PNP_USB_STR_MAX. */
	size_t len;
};

/** What the host sees of the device in every set: its ids and its three strings. */
struct pnp_usb_identity {
	/** Vendor id. */
	uint16_t vid;
	/** Product id. */
	uint16_t pid;
	/** Manufacturer string. */
	struct pnp_usb_str manufacturer;
	/** Product string. */
	struct pnp_usb_str product;
	/** Serial number string. */
	struct pnp_usb_str serial;
};

/**
 * @brief What the drive answers to INQUIRY.
 *
 * Each text is a C string. It is stored truncated, or padded with spaces, to
 * exactly its length, and a character outside 0x20 to 0x7E becomes '?'.
 */
struct pnp_usb_drive_texts {
	/** Vendor identification, PNP_USB_DRIVE_VENDOR_LEN characters. */
	const char *vendor;
	/** Product identification, PNP_USB_DRIVE_PRODUCT_LEN characters. */
	const char *product;
	/** Product revision level, PNP_USB_DRIVE_REVISION_LEN characters. */
	const char *revision;
};

/**
 * @brief Set the device up in the device stack.
 *
 * Adds the configuration, sets the device class triple to 0/0/0, because no
 * function has an interface association, and registers the library's message
 * callback. It does not initialise the device stack: each
 * pnp_usb_device_present() does.
 *
 * @retval 0 The device is set up.
 * @retval -ENOTSUP The device stack supports high speed
 *         (CONFIG_USBD_MAX_SPEED_HIGH) and zephyr_udc0 is a high-speed
 *         controller; the device has a full-speed configuration only. The
 *         call may be repeated, with the same result.
 * @retval -EALREADY The function was called before.
 * @retval -errno The device stack refused a step; no set can be presented.
 */
int pnp_usb_device_init(void);

/**
 * @brief Present a set of functions to the host with an identity.
 *
 * If the device stack was initialised by an earlier presentation, sleeps for a
 * millisecond and shuts the stack down. Then adds the language descriptor and
 * the manufacturer, product and serial number strings, registers the
 * keyboard's class if @p functions holds it, then the drive's, and initialises
 * the stack.
 * Then sets the ids, writes each string, one byte per code unit and a unit
 * outside 0x20 to 0x7E as '?', writes the drive's texts if @p functions holds
 * the drive, and enables the stack: the device connects to the host.
 *
 * When a step fails, the stack is shut down again before the call returns, so
 * that nothing is presented and the next call starts clean. With the early
 * connect (CONFIG_PNP_USB_EARLY), the stack's enabling of the controller is
 * the hand-over of the bus from the early connect. A first presentation that
 * fails before the stack enables the controller leaves the early connect
 * holding the bus, and pnp_usb_early_disconnect() ends it. One that fails in
 * the stack's enable after the hand-over leaves the device off the bus, and
 * pnp_usb_early_disconnect() then returns -EALREADY.
 *
 * @param functions The set: PNP_USB_FN_KEYBOARD, PNP_USB_FN_DRIVE, or both.
 * @param id The identity. Its strings are copied.
 * @param texts The drive's texts, copied; needed only for a set with the
 *        drive, and may be NULL otherwise.
 *
 * @retval 0 The device is enabled; the set is presented with @p id.
 * @retval -EPERM pnp_usb_device_init() has not completed, the caller is an
 *         interrupt or the system work queue, or @p functions holds the
 *         keyboard and pnp_usb_keyboard_init() has not completed.
 * @retval -EINVAL @p functions is 0 or holds an unknown function; @p id is
 *         NULL, a string of it is longer than PNP_USB_STR_MAX, or a string has
 *         a length but no code units; or @p functions holds the drive and
 *         @p texts or one of its texts is NULL, or the serial number string is
 *         empty.
 * @retval -ENOTSUP @p functions holds the drive, and the image has no drive
 *         function (CONFIG_PNP_USB_DEVICE_DRIVE).
 * @retval -EBUSY A set is presented: pnp_usb_device_remove() comes first.
 * @retval -errno The device stack refused a step; nothing is presented.
 */
int pnp_usb_device_present(uint32_t functions, const struct pnp_usb_identity *id,
			   const struct pnp_usb_drive_texts *texts);

/**
 * @brief Take the device off the bus.
 *
 * Disables the device stack, which cancels the transfers in flight, and the
 * device leaves the bus. The stack stays initialised until the next
 * pnp_usb_device_present(). Once the stack is disabled, whatever it reported,
 * no set is presented any more; a refusal changes nothing.
 *
 * The device leaves the bus only where the controller's driver drops its
 * pull-up in its disable function, which no test of this repository can show:
 * every USB suite runs on the virtual controller pair.
 *
 * A set with the drive is removed only when the class is not inside a call of
 * the disk, because the class cannot be told to wait for it: the caller first
 * takes the disk away from the drive. With the front disk (CONFIG_PNP_DRIVE),
 * the removal is refused while the set holds the drive and the front disk is
 * lent: pnp_drive_withdraw() comes first, and it waits for a call of the card
 * that the class has in flight. The check is not a lock: a pnp_drive_lend() in
 * another thread during the removal is the caller's to prevent.
 *
 * @retval 0 The device has left the bus.
 * @retval -EPERM The caller is an interrupt or the system work queue.
 * @retval -EALREADY No set is presented.
 * @retval -EBUSY The set holds the drive and the front disk is lent
 *         (CONFIG_PNP_DRIVE); the set stays presented.
 * @retval -errno usbd_disable() reported an error.
 */
int pnp_usb_device_remove(void);

/**
 * @brief Tell which set is presented.
 *
 * @return PNP_USB_FN_KEYBOARD, PNP_USB_FN_DRIVE or both, or 0 when no set is
 *         presented.
 */
uint32_t pnp_usb_device_functions(void);

/**
 * @brief Tell whether a set is presented with an identity.
 *
 * Compares the set, the ids, and the strings as they were presented: after the
 * reduction of pnp_usb_device_present(), so that two code units that both
 * become '?' compare equal.
 *
 * @param functions The set to compare.
 * @param id The identity to compare.
 *
 * @retval true Exactly the set @p functions is presented, with @p id.
 * @retval false Another set or no set is presented, another identity is, or
 *         @p functions is 0, or @p id is NULL or not valid for
 *         pnp_usb_device_present().
 */
bool pnp_usb_device_is_presented(uint32_t functions, const struct pnp_usb_identity *id);

/**
 * @brief Tell whether a host has configured the device.
 *
 * The one test of a configured device: a set is presented and the device
 * stack's protocol state is Configured. At SET_CONFIGURATION the stack enables
 * the classes first and changes the state after, in its own thread, which is
 * cooperative.
 *
 * @retval true A set is presented and the host has configured it.
 * @retval false No set is presented, or the host has not configured it.
 */
bool pnp_usb_device_configured(void);

/**
 * @brief Tell whether the host has suspended the bus.
 *
 * The device stack changes its suspend state only at a bus reset, a suspend
 * and a resume. After a presentation, this may therefore report the
 * suspension of the last presentation until the host first resets the bus.
 *
 * @retval true A set is presented, and the device stack reports the bus
 *         suspended.
 * @retval false No set is presented, or the device stack does not report the
 *         bus suspended.
 */
bool pnp_usb_device_suspended(void);

/**
 * @brief Wait for the next message of the device stack, presentation or removal.
 *
 * Each of them gives a semaphore with a limit of one, which this function
 * takes. A message may come from an earlier presentation, and the stack drops
 * messages when its pool is full: read the predicates, such as
 * pnp_usb_device_configured(), again after each return.
 *
 * @param timeout How long to wait.
 *
 * @retval 0 A message, a presentation or a removal came.
 * @retval -EAGAIN Nothing came within @p timeout.
 */
int pnp_usb_device_wait_event(k_timeout_t timeout);

/**
 * @brief Set the function that receives each message of the device stack.
 *
 * There is one listener; a second call replaces it, and NULL removes it. It is
 * called on the system work queue with each message. It may receive messages
 * of an earlier presentation and may miss messages. It must not block, and
 * must not call pnp_usb_device_present() or pnp_usb_device_remove().
 *
 * @param cb The listener, or NULL.
 */
void pnp_usb_device_set_listener(void (*cb)(const struct usbd_msg *msg));

/**
 * @brief What the host has asked of the drive.
 *
 * A command block is one SCSI command of the host to the drive, as the mass
 * storage class takes it from a command block wrapper: one that moves no data,
 * such as TEST UNIT READY, and one that the class refuses count as well. A
 * wrapper that the class rejects whole, as not valid or not meaningful, carries
 * no command block. The counts begin at boot, nothing resets them, not even a
 * new presentation, and each wraps to 0 after 2^32 - 1.
 */
struct pnp_usb_device_storage_stats {
	/** Command blocks of every kind. */
	uint32_t commands;
	/**
	 * Of those, the READ (10) and WRITE (10) command blocks, refused ones
	 * included, at 10 bytes or padded to 12, as the class takes them. A block
	 * with the operation code of either at another length is no read or write.
	 */
	uint32_t read_writes;
	/** Uptime in milliseconds when the last command block came; 0 before the first. */
	int64_t last_ms;
};

/**
 * @brief Read what the host has asked of the drive.
 *
 * The class hands each command block to its SCSI layer once, in its own
 * thread, and the library counts it there, before the class acts on it. The
 * device's own calls of the drive's disk, or of a disk below it, do not pass
 * through the class and never count. The three values are read under one lock,
 * as one command block left them.
 *
 * A NULL @p stats breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once.
 *
 * Available with CONFIG_PNP_USB_DEVICE_DRIVE.
 *
 * @param[out] stats The counts, and the uptime of the last command block.
 */
void pnp_usb_device_storage_stats(struct pnp_usb_device_storage_stats *stats);

/**
 * @brief Set the function that hears of each command block of the host.
 *
 * There is one listener; a second call replaces it, and NULL removes it. It is
 * called once for each command block that pnp_usb_device_storage_stats()
 * counts, after the counts include it and before the class acts on it, with
 * @p read_write true for a READ (10) or a WRITE (10). It runs in the mass
 * storage class's thread, usbd_msc, which goes on with the command only once
 * the listener returns: the listener must not block, and must not call
 * pnp_usb_device_present() or pnp_usb_device_remove(). It may call
 * pnp_usb_device_storage_stats().
 *
 * A command block that the class hands on after this function has returned
 * reaches @p cb. The listener that @p cb replaces may still be called, even
 * after the return, for a command block that the class handed on before.
 *
 * Available with CONFIG_PNP_USB_DEVICE_DRIVE.
 *
 * @param cb The listener, or NULL.
 */
void pnp_usb_device_storage_listener(void (*cb)(bool read_write));

/**
 * @brief Set the function that hears of each piece of a read or write of the host.
 *
 * The mass storage class hands the data of a READ (10) or a WRITE (10) to its
 * SCSI layer in pieces of at most one buffer of the class,
 * CONFIG_USBD_MSC_SCSI_BUFFER_SIZE bytes. For a read the layer reads each
 * piece from the disk, and the class then sends it to the host; for a write
 * the class hands on each piece once the host has sent it, and the layer
 * writes it to the disk and synchronises the disk after the last. A piece
 * belongs to a command block that pnp_usb_device_storage_stats() has counted
 * already, and changes nothing there.
 *
 * There is one listener; a second call replaces it, and NULL removes it. It is
 * called once for each piece, one that the disk failed included, once the SCSI
 * layer is done with it. It comes then so that the disk's part of the piece is
 * over when the listener hears of it: after the call for the last piece of a
 * command, the disk has no more work for that command, the synchronisation of
 * a write included. It runs in the mass storage class's thread, usbd_msc,
 * which goes on with the command only once the listener returns: the listener
 * must not block, and must not call pnp_usb_device_present() or
 * pnp_usb_device_remove(). It may call pnp_usb_device_storage_stats().
 *
 * A piece that the class hands on after this function has returned reaches
 * @p cb. The listener that @p cb replaces may still be called, even after the
 * return, for a piece that the class handed on before.
 *
 * Available with CONFIG_PNP_USB_DEVICE_DRIVE.
 *
 * @param cb The listener, or NULL.
 */
void pnp_usb_device_storage_data_listener(void (*cb)(void));

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_USB_DEVICE_H_ */
