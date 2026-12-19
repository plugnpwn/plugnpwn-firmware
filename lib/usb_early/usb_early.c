/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The linker sends the calls of udc_init(), udc_enable(), udc_shutdown(),
 * udc_setup_received() and usbd_enable() made in other object files to the
 * __wrap_ functions below; the original functions stay reachable as
 * __real_udc_init() and so on. Calls for any controller but the one given to
 * pnp_usb_early_connect(), and every call in OFF, go to the controller layer;
 * the wrap of usbd_enable() always calls the stack's function.
 *
 * The state changes only under the controller's lock. The event handler
 * changes counters and the early address with atomic operations, and in
 * thread context it completes the library's own Set Address. The wrap of
 * udc_setup_received() first counts the host's requests for the configuration
 * descriptor, for every controller and in every state, with an atomic
 * operation.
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
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd.h>

#include <plugnpwn/usb_early.h>

/* The drivers' own header of the controller layer: it declares udc_setup_received(). */
#include <udc_common.h>

BUILD_ASSERT(SIZEOF_FIELD(struct pnp_usb_early_status, kept_setup) ==
		     SIZEOF_FIELD(struct udc_data, setup),
	     "the kept request does not fit the status");

BUILD_ASSERT(sizeof(struct usb_setup_packet) == SIZEOF_FIELD(struct udc_data, setup),
	     "the kept request is not a SETUP packet");

/* The highest address that Set Address can give. */
#define EARLY_ADDRESS_MAX 127U

/* How long the hand-over waits for a status stage of the library that is still queued. */
#define EARLY_STATUS_WAIT K_MSEC(50)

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

/* The function through which the drivers pass every SETUP. */
void __real_udc_setup_received(const struct device *dev, const void *const setup);
void __wrap_udc_setup_received(const struct device *dev, const void *const setup);

BUILD_ASSERT(SAME_TYPE(udc_setup_received, __wrap_udc_setup_received) &&
		     SAME_TYPE(udc_setup_received, __real_udc_setup_received),
	     "the wrap no longer matches the controller layer");

int __real_usbd_enable(struct usbd_context *uds_ctx);
int __wrap_usbd_enable(struct usbd_context *uds_ctx);

BUILD_ASSERT(SAME_TYPE(usbd_enable, __wrap_usbd_enable) &&
		     SAME_TYPE(usbd_enable, __real_usbd_enable),
	     "the wrap no longer matches the device stack");

/* Given by the handler when the library's status stage comes back; the hand-over waits on it. */
static K_SEM_DEFINE(early_status_done, 0, 1);

struct usb_early {
	/* The controller of the latest early connect; NULL before the first one. */
	const struct device *dev;
	enum pnp_usb_early_state state;
	/* What the stack's udc_init() gave in EARLY, for the hand-over. */
	udc_event_cb_t stack_cb;
	const void *stack_ctx;
	/*
	 * The library's Set Address, written under the controller's lock. The
	 * handler knows the two buffers by these pointers: the SETUP buffer
	 * until the controller layer returns it, which happens at once, and the
	 * status buffer while it is queued, that is while a Set Address is in
	 * progress.
	 */
	struct net_buf *setup_buf;
	struct net_buf *status_buf;
	uint8_t address;
	/* The reset generation when the Set Address was taken. */
	atomic_val_t address_gen;
	/* The hand-over's note for the wrap of usbd_enable(). */
	const void *handed_ctx;
	uint8_t handed_address;
	/* Grows with every reset: a Set Address that a reset overtakes sets no address. */
	atomic_t reset_gen;
	/* Fields of struct pnp_usb_early_status, written by the handler or the SETUP wrap. */
	atomic_t early_address;
	atomic_t kept_ms;
	atomic_t early_set_addresses;
	atomic_t buffers_in_use;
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
	/* The count of pnp_usb_early_request_count(). */
	atomic_t config_requests;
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
 * After a reset the host addresses the device at 0. The new generation keeps
 * a Set Address in progress from setting its address. Its status stage stays
 * queued: the host's next SETUP returns it, and freeing it here would free it
 * twice.
 */
static void early_reset_address(const struct device *dev)
{
	int ret;

	(void)atomic_inc(&early.reset_gen);
	(void)atomic_clear(&early.early_address);

	/*
	 * The RP2350's controller driver reports the reset from its interrupt
	 * handler, after it has written address 0 itself. Zephyr's virtual
	 * controller driver reports it from its thread and leaves the address to
	 * the upper layer, so the library writes it, as the stack's reset handler
	 * does.
	 */
	if (k_is_in_isr()) {
		return;
	}

	/*
	 * -EPERM: the controller is disabled, and a connect writes address 0
	 * after its enable.
	 */
	ret = udc_set_address(dev, 0U);
	if ((ret != 0) && (ret != -EPERM)) {
		(void)atomic_inc(&early.errors);
	}
}

/*
 * A finished transfer of a buffer that the library did not queue: count it
 * and free it. Called in thread context.
 */
static void early_transfer(const struct device *dev, struct net_buf *const buf)
{
	(void)atomic_inc(&early.foreign_transfers);

	if (udc_ep_buf_free(dev, buf) != 0) {
		(void)atomic_inc(&early.errors);
	}
}

/* Frees a buffer of the library's own. Called in thread context. */
static void early_free_own(const struct device *dev, struct net_buf *const buf)
{
	if (udc_ep_buf_free(dev, buf) != 0) {
		(void)atomic_inc(&early.errors);
		return;
	}

	(void)atomic_dec(&early.buffers_in_use);
}

/*
 * Sets the address once the host has collected the status stage, and returns
 * whether the library applied it. A reset that comes in between undoes it: an
 * interrupt handler that reports a reset can preempt this thread, so the
 * generation is read again afterwards.
 */
static bool early_apply_address(const struct device *dev)
{
	const uint8_t address = early.address;

	if (atomic_get(&early.reset_gen) != early.address_gen) {
		/* A reset came after the SETUP: the device stays at address 0. */
		return false;
	}

	if (udc_set_address(dev, address) != 0) {
		(void)atomic_inc(&early.errors);
		return false;
	}

	(void)atomic_set(&early.early_address, (atomic_val_t)address);

	if (atomic_get(&early.reset_gen) != early.address_gen) {
		(void)atomic_clear(&early.early_address);

		if (udc_set_address(dev, 0U) != 0) {
			(void)atomic_inc(&early.errors);
		}

		return false;
	}

	return true;
}

/*
 * The library's own buffers come back in thread context: in the driver's
 * thread, or nested under the controller's lock in udc_ep_enqueue(),
 * udc_ep_dequeue() or udc_setup_received(). A driver's thread may return one
 * without the lock, so the function takes it: the library's state changes
 * only under it. Each pointer is cleared before its buffer goes back to the
 * pool, so that a buffer allocated again later is never taken for the
 * library's.
 */
static void early_own_transfer(const struct device *dev, struct net_buf *const buf)
{
	const int err = udc_get_buf_info(buf)->err;

	early_lock(dev);

	if (buf == early.setup_buf) {
		/* It carries the kept request, which is the library's now. */
		early.setup_buf = NULL;
		early_free_own(dev, buf);
	} else {
		/*
		 * The status stage. -ECONNRESET means that a newer SETUP returned
		 * it, -ECONNABORTED a dequeue: the host never collected it. After a
		 * disconnect the controller is shut down: it takes no address.
		 */
		if ((err == 0) && (early.state != PNP_USB_EARLY_STATE_OFF)) {
			/* Only an address that the library applied counts. */
			if (early_apply_address(dev)) {
				(void)atomic_inc(&early.early_set_addresses);
			}
		}

		early.status_buf = NULL;
		early_free_own(dev, buf);
		k_sem_give(&early_status_done);
	}

	early_unlock(dev);
}

/*
 * The controller's events in EARLY and CLAIMED. Bus events may come in an
 * interrupt, so there they only touch atomic variables and the uptime; in
 * thread context a reset also sets address 0. A transfer comes in thread
 * context, where freeing its buffer and setting the address take the
 * controller's lock, which is recursive. Nothing is logged. A non-zero return
 * would come back as an error event, so the handler always returns 0.
 */
static int early_event(const struct device *dev, const struct udc_event *const event)
{
	switch (event->type) {
	case UDC_EVT_RESET:
		early_count_reset();
		early_reset_address(dev);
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
		if ((event->buf == early.setup_buf) || (event->buf == early.status_buf)) {
			early_own_transfer(dev, event->buf);
		} else {
			early_transfer(dev, event->buf);
		}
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
 * Whether the kept request is one that the library completes itself: Set
 * Address in its standard form. Any other form stays kept for the stack. The
 * stack refuses most of them, but with no data stage it ignores the direction
 * bit, so it also completes a Set Address with that bit set, after the
 * hand-over. Called under the controller's lock.
 */
static bool early_kept_set_address(const struct udc_data *const data, uint8_t *const address)
{
	struct usb_setup_packet setup;

	if (!data->setup_pending || !data->setup_valid) {
		return false;
	}

	memcpy(&setup, data->setup, sizeof(setup));

	if ((setup.RequestType.direction != USB_REQTYPE_DIR_TO_DEVICE) ||
	    (setup.RequestType.type != USB_REQTYPE_TYPE_STANDARD) ||
	    (setup.RequestType.recipient != USB_REQTYPE_RECIPIENT_DEVICE) ||
	    (setup.bRequest != USB_SREQ_SET_ADDRESS) ||
	    (sys_le16_to_cpu(setup.wValue) > EARLY_ADDRESS_MAX) || (setup.wIndex != 0U) ||
	    (setup.wLength != 0U)) {
		return false;
	}

	*address = (uint8_t)sys_le16_to_cpu(setup.wValue);

	return true;
}

/*
 * Whether a SETUP packet is one that the count takes: a standard
 * GET_DESCRIPTOR request to the device for a configuration descriptor. The
 * three fields of bmRequestType cover its eight bits, so it is 0x80. The
 * descriptor index, wIndex and wLength do not matter. A driver passes NULL
 * for a SETUP that was not valid.
 */
static bool early_config_request(const void *const packet)
{
	struct usb_setup_packet setup;

	if (packet == NULL) {
		return false;
	}

	memcpy(&setup, packet, sizeof(setup));

	return (setup.RequestType.direction == USB_REQTYPE_DIR_TO_HOST) &&
	       (setup.RequestType.type == USB_REQTYPE_TYPE_STANDARD) &&
	       (setup.RequestType.recipient == USB_REQTYPE_RECIPIENT_DEVICE) &&
	       (setup.bRequest == USB_SREQ_GET_DESCRIPTOR) &&
	       (USB_GET_DESCRIPTOR_TYPE(sys_le16_to_cpu(setup.wValue)) == USB_DESC_CONFIGURATION);
}

/*
 * A queue failed: frees the buffers that the controller layer has not taken
 * and forgets the address. Called under the controller's lock.
 */
static void early_cancel_set_address(const struct device *dev)
{
	struct net_buf *const setup_buf = early.setup_buf;
	struct net_buf *const status_buf = early.status_buf;

	early.setup_buf = NULL;
	early.status_buf = NULL;

	if (setup_buf != NULL) {
		early_free_own(dev, setup_buf);
	}

	if (status_buf != NULL) {
		early_free_own(dev, status_buf);
	}

	(void)atomic_inc(&early.errors);
	k_sem_give(&early_status_done);
}

/*
 * Completes the kept Set Address up to its status stage. Called in the
 * driver's thread, under the controller's lock, in EARLY.
 */
static void early_set_address(const struct device *dev, const uint8_t address)
{
	struct net_buf *setup_buf;
	struct net_buf *status_buf = NULL;
	int ret;

	/* Both buffers first: when one is missing, the request stays kept for the stack. */
	setup_buf = udc_ctrl_setup_alloc(dev);
	if (setup_buf != NULL) {
		status_buf = udc_ctrl_status_alloc(dev, USB_CONTROL_EP_IN);
		if (status_buf == NULL) {
			/* Not counted in buffers_in_use yet; the failure is counted below. */
			(void)udc_ep_buf_free(dev, setup_buf);
		}
	}

	if (status_buf == NULL) {
		(void)atomic_inc(&early.errors);
		return;
	}

	(void)atomic_add(&early.buffers_in_use, 2);

	early.address = address;
	early.address_gen = atomic_get(&early.reset_gen);
	k_sem_reset(&early_status_done);
	early.setup_buf = setup_buf;
	early.status_buf = status_buf;

	/*
	 * A SETUP is kept, so the controller layer completes the SETUP buffer at
	 * once with it and empties the cache; the handler frees the buffer.
	 */
	ret = udc_ep_enqueue(dev, setup_buf);
	if (ret == 0) {
		/* The status stage waits for the host. */
		ret = udc_ep_enqueue(dev, status_buf);
	}

	if (ret != 0) {
		/* Once the cache is empty the request is lost; the host will ask again. */
		early_cancel_set_address(dev);
	}
}

/*
 * A status stage of the library that is still queued has been abandoned by
 * the host. The dequeue returns it to the handler, which frees it. Called
 * under the controller's lock.
 */
static void early_dequeue_status(const struct device *dev)
{
	if (early.status_buf != NULL) {
		if (udc_ep_dequeue(dev, USB_CONTROL_EP_IN) != 0) {
			(void)atomic_inc(&early.errors);
		}
	}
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

	/*
	 * An event from an interrupt sees both writes or neither. The early
	 * address is read with them: a reset that comes before has taken it
	 * away, and one that comes after reaches the stack.
	 */
	key = irq_lock();
	early.handed_address = (uint8_t)atomic_get(&early.early_address);
	data->event_ctx = early.stack_ctx;
	data->event_cb = early.stack_cb;
	irq_unlock(key);

	early.stack_cb = NULL;
	early.stack_ctx = NULL;
	(void)atomic_inc(&early.handovers);
	early.state = PNP_USB_EARLY_STATE_OFF;
}

/*
 * Disables and shuts down the controller and forgets the kept request. The
 * device leaves the bus only where the driver drops its pull-up when it
 * disables the controller. Called under the controller's lock, in EARLY.
 * Returns the first error; the state becomes OFF in every case, because the
 * controller layer marks the controller disabled and shut down even when its
 * driver fails.
 */
static int early_release(const struct device *dev)
{
	struct udc_data *data = dev->data;
	int ret;
	int err;

	/* The purge below would free a queued status stage of the library behind its back. */
	early_dequeue_status(dev);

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
	 * once the driver's thread has passed it on. A stack that starts without
	 * a new connect answers it instead, which is harmless when the device has
	 * left the bus: the host resets the new connection and sends a SETUP
	 * before it collects any answer. The SETUP cancels the old answer, and the
	 * reset returns the stack to its default state, also after an old Set
	 * Address.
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

	/*
	 * A status stage of the library that is still queued gets time to come
	 * back before the hand-over. It comes back in the driver's thread, which
	 * may need the controller's lock: the wait is outside it.
	 */
	if ((early.state == PNP_USB_EARLY_STATE_CLAIMED) && (early.status_buf != NULL)) {
		/* After a time-out the dequeue below returns the buffer. */
		(void)k_sem_take(&early_status_done, EARLY_STATUS_WAIT);
	}

	early_lock(dev);

	if (early.state == PNP_USB_EARLY_STATE_CLAIMED) {
		early_dequeue_status(dev);

		/* The wrap of usbd_enable() sets the state that the handed address needs. */
		early.handed_ctx = early.stack_ctx;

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

void __wrap_udc_setup_received(const struct device *dev, const void *const setup)
{
	struct udc_data *const data = dev->data;
	uint32_t now;
	uint8_t address;

	/*
	 * Counted as it arrives, from the bytes that the real function takes
	 * next. The stack gets a kept request from the cache, not through this
	 * function, so the request counts once. The drivers call this function in
	 * their threads; an atomic increment is safe there and in any context.
	 */
	if (early_config_request(setup)) {
		(void)atomic_inc(&early.config_requests);
	}

	/*
	 * The real function returns the control transfers still queued with
	 * -ECONNRESET, a status stage of the library included, then caches the
	 * SETUP.
	 */
	__real_udc_setup_received(dev, setup);
	now = k_uptime_get_32();

	if ((dev != early.dev) || (early.state == PNP_USB_EARLY_STATE_OFF)) {
		return;
	}

	/* Recursive: on some controllers this thread holds the lock already. */
	early_lock(dev);

	/*
	 * The decision rests on the cache, not on the driver's bytes, which the
	 * next SETUP may already have rewritten. In CLAIMED usbd_enable() comes
	 * soon, and a Set Address in progress would only delay the hand-over.
	 */
	if (early.state == PNP_USB_EARLY_STATE_EARLY) {
		if (early_kept_set_address(data, &address)) {
			early_set_address(dev, address);
		}
	}

	/* What stays in the cache waits for the stack, and its deadline runs from now. */
	if ((early.state != PNP_USB_EARLY_STATE_OFF) && data->setup_pending) {
		(void)atomic_set(&early.kept_ms, (atomic_val_t)now);
	}

	early_unlock(dev);
}

/*
 * usbd_enable() ends in the stack's default state, after the hand-over. When
 * the host gave the device its address in the early phase, the stack needs
 * the Address state, or it refuses Set Configuration. The scheduler stays
 * locked until the state is right: the stack's thread, which is cooperative,
 * handles the kept request and any later reset only afterwards. The context's
 * mutex is taken before usbd_enable() takes it again, so that writing the
 * state never waits for it: a wait would let the stack's thread run first.
 * Only if usbd_enable() blocks on the controller's lock after the hand-over
 * can the stack's thread handle a reset first. The stack is then in the
 * Address state at address 0 until the host's next Set Address, which it
 * accepts there.
 */
int __wrap_usbd_enable(struct usbd_context *const uds_ctx)
{
	atomic_val_t handovers;
	int ret;

	k_sched_lock();
	(void)k_mutex_lock(&uds_ctx->mutex, K_FOREVER);

	handovers = atomic_get(&early.handovers);
	ret = __real_usbd_enable(uds_ctx);

	if ((ret == 0) && (atomic_get(&early.handovers) != handovers) &&
	    (early.handed_ctx == uds_ctx) && (early.handed_address != 0U) &&
	    (uds_ctx->ch9_data.state == USBD_STATE_DEFAULT)) {
		uds_ctx->ch9_data.state = USBD_STATE_ADDRESS;
	}

	(void)k_mutex_unlock(&uds_ctx->mutex);
	k_sched_unlock();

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
	 * neither. The library sets the address only after the status stage, too
	 * late for a controller that expects it before.
	 */
	caps = udc_caps(dev);
	if ((caps.hs != 0U) || (caps.can_detect_vbus != 0U) || (caps.addr_before_status != 0U)) {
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

	/* The new connection starts at address 0, with no request kept. */
	(void)atomic_clear(&early.early_address);
	(void)atomic_clear(&early.kept_ms);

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
		.early_address = (uint8_t)atomic_get(&early.early_address),
		.early_set_addresses = (uint32_t)atomic_get(&early.early_set_addresses),
		.buffers_in_use = (uint32_t)atomic_get(&early.buffers_in_use),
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

	/* The library sees a request arrive only while it holds the controller. */
	if (data->setup_pending && (early.state != PNP_USB_EARLY_STATE_OFF)) {
		status->kept_ms = (uint32_t)atomic_get(&early.kept_ms);
	}

	status->handed_address = early.handed_address;

	early_unlock(held);
}

uint32_t pnp_usb_early_request_count(void)
{
	/* On a target with a wider atomic_t the cast keeps the count modulo 2^32. */
	return (uint32_t)atomic_get(&early.config_requests);
}
