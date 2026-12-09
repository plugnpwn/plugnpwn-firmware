/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The linker sends the calls of udc_init(), udc_enable() and udc_shutdown()
 * made in other object files to the __wrap_ functions below; the functions of
 * the controller layer stay reachable as __real_udc_init(), __real_udc_enable()
 * and __real_udc_shutdown(). Calls for any controller but the one given to
 * pnp_usb_early_connect(), and every call in OFF, go to the controller layer.
 *
 * The state changes only under the controller's lock; the event handler
 * changes nothing but counters, with atomic operations.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_early.h>

BUILD_ASSERT(SIZEOF_FIELD(struct pnp_usb_early_status, kept_setup) ==
		     SIZEOF_FIELD(struct udc_data, setup),
	     "the kept request does not fit the status");

/* The functions of the controller layer, under the names that the linker gives them. */
int __real_udc_init(const struct device *dev, udc_event_cb_t event_cb, const void *const event_ctx);
int __real_udc_enable(const struct device *dev);
int __real_udc_shutdown(const struct device *dev);

/* What the linker calls instead of them. */
int __wrap_udc_init(const struct device *dev, udc_event_cb_t event_cb, const void *const event_ctx);
int __wrap_udc_enable(const struct device *dev);
int __wrap_udc_shutdown(const struct device *dev);

/* --wrap matches names only: a changed signature in the controller layer must fail the build. */
BUILD_ASSERT(SAME_TYPE(udc_init, __wrap_udc_init) && SAME_TYPE(udc_init, __real_udc_init) &&
		     SAME_TYPE(udc_enable, __wrap_udc_enable) &&
		     SAME_TYPE(udc_enable, __real_udc_enable) &&
		     SAME_TYPE(udc_shutdown, __wrap_udc_shutdown) &&
		     SAME_TYPE(udc_shutdown, __real_udc_shutdown),
	     "the wraps no longer match the controller layer");

struct usb_early {
	/* The controller of the latest early connect; NULL before the first one. */
	const struct device *dev;
	enum pnp_usb_early_state state;
	/* What the stack's udc_init() gave in EARLY, for the hand-over. */
	udc_event_cb_t stack_cb;
	const void *stack_ctx;
	/* The counters of struct pnp_usb_early_status. */
	atomic_t resets;
	atomic_t suspends;
	atomic_t resumes;
	atomic_t vbus_events;
	atomic_t errors;
	atomic_t sofs;
	atomic_t foreign_transfers;
	atomic_t first_reset_ms;
	atomic_t last_reset_ms;
	atomic_t kept_inits;
	atomic_t handovers;
	atomic_t passed_inits;
	atomic_t passed_enables;
	atomic_t passed_shutdowns;
};

static struct usb_early early;

static void early_lock(const struct device *dev)
{
	const struct udc_api *api = dev->api;

	api->lock(dev);
}

static void early_unlock(const struct device *dev)
{
	const struct udc_api *api = dev->api;

	api->unlock(dev);
}

static void early_count_reset(void)
{
	/* At least 1, so that 0 means that no reset has come. */
	uint32_t now = k_uptime_get_32();

	if (now == 0U) {
		now = 1U;
	}

	(void)atomic_inc(&early.resets);
	(void)atomic_cas(&early.first_reset_ms, 0, (atomic_val_t)now);
	(void)atomic_set(&early.last_reset_ms, (atomic_val_t)now);
}

/*
 * A finished transfer while the library receives the controller's events.
 * The library queues no buffer, so this one is not its own: count it and
 * free it. Called in thread context.
 */
static void early_transfer(const struct device *dev, struct net_buf *const buf)
{
	(void)atomic_inc(&early.foreign_transfers);

	if (udc_ep_buf_free(dev, buf) != 0) {
		(void)atomic_inc(&early.errors);
	}
}

/*
 * The controller's events in EARLY and CLAIMED. Bus events may come in an
 * interrupt, so they only touch atomic counters and the uptime. A transfer
 * comes in thread context, where freeing its buffer may take the controller's
 * lock, which is recursive. Nothing is logged. A non-zero return would come
 * back as an error event, so the handler always returns 0.
 */
static int early_event(const struct device *dev, const struct udc_event *const event)
{
	switch (event->type) {
	case UDC_EVT_RESET:
		early_count_reset();
		break;
	case UDC_EVT_SUSPEND:
		(void)atomic_inc(&early.suspends);
		break;
	case UDC_EVT_RESUME:
		(void)atomic_inc(&early.resumes);
		break;
	case UDC_EVT_VBUS_READY:
	case UDC_EVT_VBUS_REMOVED:
		(void)atomic_inc(&early.vbus_events);
		break;
	case UDC_EVT_SOF:
		(void)atomic_inc(&early.sofs);
		break;
	case UDC_EVT_EP_REQUEST:
		early_transfer(dev, event->buf);
		break;
	case UDC_EVT_ERROR:
		(void)atomic_inc(&early.errors);
		break;
	default:
		/* No other event exists. */
		break;
	}

	return 0;
}

/*
 * Gives the controller to the stack: from here on every event goes to the
 * handler and context that the stack passed to udc_init(). Called under the
 * controller's lock; nothing here blocks.
 */
static void early_handover(const struct device *dev)
{
	struct udc_data *data = dev->data;
	unsigned int key;

	/* An event from an interrupt sees both writes or neither. */
	key = irq_lock();
	data->event_ctx = early.stack_ctx;
	data->event_cb = early.stack_cb;
	irq_unlock(key);

	early.stack_cb = NULL;
	early.stack_ctx = NULL;
	(void)atomic_inc(&early.handovers);
	early.state = PNP_USB_EARLY_STATE_OFF;
}

/*
 * Takes the device off the bus and forgets the kept request. Called under the
 * controller's lock, in EARLY. Returns the first error; the state becomes OFF
 * in every case, because the controller layer marks the controller disabled
 * and shut down even when its driver fails.
 */
static int early_release(const struct device *dev)
{
	struct udc_data *data = dev->data;
	int ret;
	int err;

	ret = udc_disable(dev);

	err = __real_udc_shutdown(dev);
	if (ret == 0) {
		ret = err;
	}

	/* Frees what is queued on the control endpoints, now that the controller is shut down. */
	err = udc_purge_queues(dev);
	if (ret == 0) {
		ret = err;
	}

	/*
	 * Nothing else clears the cache. A request kept from this connection
	 * would reach a session of the stack that starts without a new connect as
	 * soon as it queues its SETUP buffer. A SETUP that the driver's thread
	 * passes on after this point is cached again; a later connect discards it
	 * once the driver's thread has passed it on.
	 */
	data->setup_pending = false;
	data->setup_valid = false;

	early.state = PNP_USB_EARLY_STATE_OFF;

	return ret;
}

static int pass_init(const struct device *dev, udc_event_cb_t event_cb, const void *const event_ctx)
{
	(void)atomic_inc(&early.passed_inits);

	return __real_udc_init(dev, event_cb, event_ctx);
}

static int pass_enable(const struct device *dev)
{
	(void)atomic_inc(&early.passed_enables);

	return __real_udc_enable(dev);
}

static int pass_shutdown(const struct device *dev)
{
	(void)atomic_inc(&early.passed_shutdowns);

	return __real_udc_shutdown(dev);
}

int __wrap_udc_init(const struct device *dev, udc_event_cb_t event_cb, const void *const event_ctx)
{
	int ret;

	if (dev != early.dev) {
		return pass_init(dev, event_cb, event_ctx);
	}

	early_lock(dev);

	if (early.state == PNP_USB_EARLY_STATE_OFF) {
		ret = pass_init(dev, event_cb, event_ctx);
	} else if ((event_cb == NULL) || (event_ctx == NULL)) {
		/* The real function checks the arguments first. */
		ret = -EINVAL;
	} else if (early.state == PNP_USB_EARLY_STATE_CLAIMED) {
		/* What the real function answers for an initialised controller. */
		ret = -EALREADY;
	} else {
		/* The stack initialises the context; the controller stays with the library. */
		early.stack_cb = event_cb;
		early.stack_ctx = event_ctx;
		early.state = PNP_USB_EARLY_STATE_CLAIMED;
		(void)atomic_inc(&early.kept_inits);
		ret = 0;
	}

	early_unlock(dev);

	return ret;
}

int __wrap_udc_enable(const struct device *dev)
{
	int ret;

	if (dev != early.dev) {
		return pass_enable(dev);
	}

	early_lock(dev);

	if (early.state == PNP_USB_EARLY_STATE_CLAIMED) {
		/*
		 * usbd_enable() queues its SETUP buffer next, and the controller
		 * layer completes it with the kept request.
		 */
		early_handover(dev);
		ret = 0;
	} else {
		/* EARLY: the real function returns -EALREADY. OFF: it enables the controller. */
		ret = pass_enable(dev);
	}

	early_unlock(dev);

	return ret;
}

int __wrap_udc_shutdown(const struct device *dev)
{
	int ret;

	if (dev != early.dev) {
		return pass_shutdown(dev);
	}

	early_lock(dev);

	if (early.state == PNP_USB_EARLY_STATE_CLAIMED) {
		/* The stack gives the controller back, and it stays connected. */
		early.stack_cb = NULL;
		early.stack_ctx = NULL;
		early.state = PNP_USB_EARLY_STATE_EARLY;
		ret = 0;
	} else {
		/* EARLY: the real function returns -EBUSY. OFF: it shuts the controller down. */
		ret = pass_shutdown(dev);
	}

	early_unlock(dev);

	return ret;
}

int pnp_usb_early_connect(const struct device *dev)
{
	struct udc_data *data;
	struct udc_device_caps caps;
	int ret;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}

	data = dev->data;

	/*
	 * The stack learns the speed only from a reset, and a controller that
	 * detects VBUS makes it wait for a VBUS message: the library delivers
	 * neither.
	 */
	caps = udc_caps(dev);
	if ((caps.hs != 0U) || (caps.can_detect_vbus != 0U)) {
		return -ENOTSUP;
	}

	early_lock(dev);

	if (early.state != PNP_USB_EARLY_STATE_OFF) {
		ret = -EALREADY;
		goto out;
	}

	ret = __real_udc_init(dev, early_event, &early);
	if (ret != 0) {
		goto out;
	}

	/*
	 * The controller layer may still cache a request of an earlier session.
	 * The host asks again on this connection, after its reset, and nothing
	 * reaches the controller before the enable below.
	 */
	data->setup_pending = false;
	data->setup_valid = false;

	ret = __real_udc_enable(dev);
	if (ret != 0) {
		/* Its error is returned; the shutdown only undoes the init. */
		(void)__real_udc_shutdown(dev);
		goto out;
	}

	/*
	 * A controller may keep the address of an earlier session across
	 * shutdown and init, and the host addresses a new connection at 0.
	 */
	ret = udc_set_address(dev, 0U);
	if (ret != 0) {
		/* Its error is returned; these calls only undo the enable and the init. */
		(void)udc_disable(dev);
		(void)__real_udc_shutdown(dev);
		goto out;
	}

	early.dev = dev;
	early.state = PNP_USB_EARLY_STATE_EARLY;

out:
	early_unlock(dev);

	return ret;
}

int pnp_usb_early_disconnect(const struct device *dev)
{
	const struct device *const held = early.dev;
	int ret;

	if (held == NULL) {
		return -EALREADY;
	}

	early_lock(held);

	if (early.state == PNP_USB_EARLY_STATE_OFF) {
		ret = -EALREADY;
	} else if (dev != held) {
		ret = -EINVAL;
	} else if (early.state == PNP_USB_EARLY_STATE_CLAIMED) {
		/* The stack is initialised: usbd_shutdown() returns the library to EARLY. */
		ret = -EBUSY;
	} else {
		ret = early_release(held);
	}

	early_unlock(held);

	return ret;
}

void pnp_usb_early_status(struct pnp_usb_early_status *status)
{
	const struct device *const held = early.dev;
	const struct udc_data *data;

	*status = (struct pnp_usb_early_status){
		.state = PNP_USB_EARLY_STATE_OFF,
		.resets = (uint32_t)atomic_get(&early.resets),
		.suspends = (uint32_t)atomic_get(&early.suspends),
		.resumes = (uint32_t)atomic_get(&early.resumes),
		.vbus_events = (uint32_t)atomic_get(&early.vbus_events),
		.errors = (uint32_t)atomic_get(&early.errors),
		.sofs = (uint32_t)atomic_get(&early.sofs),
		.foreign_transfers = (uint32_t)atomic_get(&early.foreign_transfers),
		.first_reset_ms = (uint32_t)atomic_get(&early.first_reset_ms),
		.last_reset_ms = (uint32_t)atomic_get(&early.last_reset_ms),
		.kept_inits = (uint32_t)atomic_get(&early.kept_inits),
		.handovers = (uint32_t)atomic_get(&early.handovers),
		.passed_inits = (uint32_t)atomic_get(&early.passed_inits),
		.passed_enables = (uint32_t)atomic_get(&early.passed_enables),
		.passed_shutdowns = (uint32_t)atomic_get(&early.passed_shutdowns),
	};

	/* Before the first connect there is no controller to read. */
	if (held == NULL) {
		return;
	}

	data = held->data;
	early_lock(held);

	/* The controller layer's cache, whoever holds the controller now. */
	status->state = early.state;
	status->kept = data->setup_pending;
	if (data->setup_pending && data->setup_valid) {
		memcpy(status->kept_setup, data->setup, sizeof(status->kept_setup));
	}

	early_unlock(held);
}
