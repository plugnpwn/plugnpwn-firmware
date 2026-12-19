/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The early connect of the USB device.
 *
 * The library connects the USB device controller to the host before the
 * device stack is initialised, so that the device is on the bus while the
 * firmware does slow work. Until usbd_init(), and again after a
 * usbd_shutdown() that gives the controller back, the library completes the
 * host's Set Address itself. The controller keeps any other request of the
 * host, and a Set Address that comes between usbd_init() and usbd_enable(),
 * unanswered for the stack, so usbd_enable() should follow usbd_init()
 * closely. The stack is then initialised and enabled as usual: usbd_enable()
 * takes the connected controller over, at the address that the host gave, and
 * answers the request that was kept.
 *
 * The library intercepts udc_init(), udc_enable(), udc_shutdown(),
 * udc_setup_received() and usbd_enable() at link time. It counts the host's
 * requests for the configuration descriptor on every controller, and acts
 * otherwise only for the controller given to pnp_usb_early_connect(). It
 * serves one controller and one context of the device stack, on one core,
 * and its functions are called from thread context. That controller is the
 * RP2350's or Zephyr's virtual controller, and pnp_usb_early_connect()
 * refuses a controller with high speed, with VBUS detection, or that expects
 * its address before the status stage.
 *
 * Available with CONFIG_PNP_USB_EARLY.
 */

#ifndef PLUGNPWN_USB_EARLY_H_
#define PLUGNPWN_USB_EARLY_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_usb_early Early connect of the USB device
 * @{
 */

/** Who holds the controller. */
enum pnp_usb_early_state {
	/** The library holds nothing: every call goes to the controller layer. */
	PNP_USB_EARLY_STATE_OFF,
	/** The library has connected the controller and receives its events. */
	PNP_USB_EARLY_STATE_EARLY,
	/** usbd_init() has run: usbd_enable() hands the controller to the stack. */
	PNP_USB_EARLY_STATE_CLAIMED,
};

/** What the library has seen and what it holds. The counters count from boot. */
struct pnp_usb_early_status {
	/** The state. */
	enum pnp_usb_early_state state;

	/** Bus resets while the library received the controller's events. */
	uint32_t resets;
	/** Bus suspends while the library received the controller's events. */
	uint32_t suspends;
	/** Bus resumes while the library received the controller's events. */
	uint32_t resumes;
	/** VBUS events while the library received the controller's events. */
	uint32_t vbus_events;
	/** Error events, and calls of the library to the controller layer that failed. */
	uint32_t errors;
	/** Start-of-frame events; only with CONFIG_UDC_ENABLE_SOF. */
	uint32_t sofs;
	/** Finished transfers of buffers that the library did not queue. */
	uint32_t foreign_transfers;
	/** Uptime in ms of the first reset; 0 until it comes. */
	uint32_t first_reset_ms;
	/** Uptime in ms of the latest reset; 0 until one comes. */
	uint32_t last_reset_ms;

	/** Calls of udc_init() that the library kept in EARLY. */
	uint32_t kept_inits;
	/** Hand-overs of the controller to the device stack. */
	uint32_t handovers;
	/** Calls of udc_init() passed to the controller layer, for any device. */
	uint32_t passed_inits;
	/** Calls of udc_enable() passed to the controller layer, for any device. */
	uint32_t passed_enables;
	/** Calls of udc_shutdown() passed to the controller layer, for any device. */
	uint32_t passed_shutdowns;

	/**
	 * The controller keeps a request that no SETUP buffer has taken yet. Read
	 * in every state; false before the first early connect.
	 */
	bool kept;
	/** The kept request, when it is valid; zeros otherwise. */
	uint8_t kept_setup[8];

	/**
	 * Uptime in ms when the kept request arrived. 0 when no request is kept,
	 * and in OFF, where the library does not see requests arrive.
	 */
	uint32_t kept_ms;
	/** The address that the host gave in the early phase; 0 if none, or after a reset. */
	uint8_t early_address;
	/** The early address at the latest hand-over; 0 if it had none. */
	uint8_t handed_address;
	/** Set Address requests whose address the library applied in the early phase. */
	uint32_t early_set_addresses;
	/** The library's own buffers, allocated and not yet freed. */
	uint32_t buffers_in_use;
};

/**
 * @brief Connect the USB device controller before the device stack starts.
 *
 * Initialises and enables the controller with the library's own event
 * handler, and sets address 0: the device signals attach. A request that the
 * controller layer still caches from an earlier session is discarded.
 * Afterwards the descriptors, configurations and classes are registered and
 * usbd_init() and usbd_enable() are called as usual, for a context on this
 * controller.
 *
 * When the controller has run since boot, call it from a preemptible thread
 * that does not hold the scheduler lock, or first let the controller's and the
 * stack's threads run, for example with k_msleep(1): an event that they still
 * hold would otherwise reach this connection.
 *
 * @param dev The USB device controller.
 *
 * @retval 0 The device is connected; the state is EARLY.
 * @retval -ENODEV @p dev is not ready.
 * @retval -ENOTSUP The controller offers high speed, detects VBUS, or expects its
 *                  address before the status stage.
 * @retval -EALREADY The library is not OFF, or the controller is initialised already.
 * @retval -errno Another error of the controller; the controller is left uninitialised.
 */
int pnp_usb_early_connect(const struct device *dev);

/**
 * @brief Disable and shut down the controller before the device stack starts.
 *
 * For a device that must stay off the bus, and for any path that gives up
 * before the stack starts. Disables and shuts down the controller and forgets
 * the request it keeps. The device leaves the bus only where the controller's
 * driver drops its pull-up when it disables the controller.
 *
 * A request that the controller took just before the call can be cached
 * again afterwards, as without this library. A later pnp_usb_early_connect()
 * discards it once the controller's thread has passed it on. A stack started
 * without a new connect receives it as its first request instead, which is
 * harmless when the device has left the bus: the host sees a new connection,
 * so it resets the bus and sends a new SETUP before it collects any answer.
 * The SETUP cancels the answer to the old request, and the reset returns the
 * stack to its default state, also after an old Set Address.
 *
 * @param dev The USB device controller given to pnp_usb_early_connect().
 *
 * @retval 0 The controller is disabled and shut down; the state is OFF.
 * @retval -EALREADY The state is OFF.
 * @retval -EINVAL @p dev is not the controller that the library holds.
 * @retval -EBUSY The state is CLAIMED: usbd_shutdown() comes first.
 * @retval -errno The controller reported an error while it was disabled or shut down;
 *                the state is OFF all the same.
 */
int pnp_usb_early_disconnect(const struct device *dev);

/**
 * @brief Read what the library has seen and what it holds.
 *
 * Reads the kept request under the controller's lock.
 *
 * @param status Filled in by the call.
 */
void pnp_usb_early_status(struct pnp_usb_early_status *status);

/**
 * @brief Read the count of the host's requests for the configuration descriptor.
 *
 * The count grows by one for every SETUP packet that a controller's driver
 * reports and that is a standard GET_DESCRIPTOR request to the device for a
 * configuration descriptor: bmRequestType 0x80, bRequest 0x06 and 0x02 in the
 * high byte of wValue. The descriptor index, wIndex and wLength do not
 * matter, and neither does the answer: a request counts when it arrives.
 * Nothing else counts, neither a request for another descriptor nor Set
 * Configuration or Get Configuration.
 *
 * The count takes the requests of every controller, in every state of the
 * library, also without an early connect. A request that the controller keeps
 * counts once, when it arrives, and not again when the stack answers it. The
 * count is 0 at boot, and nothing resets it: not a bus reset, a disconnect, a
 * new connect or a new start of the device stack. It wraps around at 2^32.
 *
 * The count is atomic: a thread may read it at any time, also while a
 * controller reports a request.
 *
 * @return The number of such requests since boot, modulo 2^32.
 */
uint32_t pnp_usb_early_request_count(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_USB_EARLY_H_ */
