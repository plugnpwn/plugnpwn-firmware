/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The USB host of the test: it drives Zephyr's virtual host controller through
 * the controller interface, one transfer at a time, from the test's thread.
 * The virtual bus loses its packets to a transfer that no device answers, so
 * the host never has a transfer queued while the device leaves the bus or
 * while the host resets it. Where the flow takes the device off the bus, the
 * test wraps usbd_disable() and pnp_usb_early_disconnect() at link time: the
 * wraps stop the host, take its transfer back, wait for it and only then call
 * the real function. The host starts again when the device connects again.
 * The test also wraps pnp_usb_keyboard_send(), to record when the flow submits
 * each report and to refuse a submit with an error, and
 * pnp_usb_device_set_listener(), to withhold a message of the device stack
 * from the flow and to hand the flow one that the stack does not send here.
 */

#ifndef TEST_APP_START_HOST_H_
#define TEST_APP_START_HOST_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbd_msg.h>

/* The address that the host gives the device. */
#define HOST_ADDRESS 4U

/* A report that the host received, with the uptime at which it came. */
struct host_report {
	int64_t ms;
	uint8_t data[8];
};

/* What the wraps saw of the flow's disconnects. */
struct host_disconnects {
	/* usbd_disable() calls. */
	uint32_t disables;
	/* pnp_usb_early_disconnect() calls. */
	uint32_t early;
	/* Uptime at the latest call, when the wrap was entered. */
	int64_t called_ms;
	/* Uptime of the latest real call, once the host had stopped. */
	int64_t real_ms;
	/* A transfer that a wrap took back did not come back. */
	bool stuck;
};

/* Enables the host controller. Once, before the flow starts. */
void host_init(void);

/* Waits for the device to connect, and lets the host send again. */
int host_wait_connect(k_timeout_t timeout);

/* Waits for the device to leave the bus. */
int host_wait_removed(k_timeout_t timeout);

/* The uptimes of the latest connect and of the latest removal of the device. */
int64_t host_connect_ms(void);
int64_t host_removed_ms(void);

/*
 * After the early connect: resets the bus, gives the device its address and
 * sends a request for the device descriptor, which the device keeps.
 */
void host_keep_request(void);

/* Waits for the kept request: 0 with the descriptor, or the transfer's error. */
int host_kept_result(struct usb_device_descriptor *desc, k_timeout_t timeout);

/* Takes the host's transfer back and waits for it; the host may send again. */
void host_take_back(void);

/* Resets the bus, with nothing queued: the device returns to address 0. */
void host_reset(void);

/* With nothing queued: resets the bus, reads the descriptor, sets the address. */
void host_enumerate(struct usb_device_descriptor *desc);

/*
 * With nothing queued: suspends the bus, and waits for the device to see it.
 * A suspended bus has no frames, and a transfer that the host takes back
 * comes back only at a frame.
 */
void host_suspend(void);

/* Resumes the bus, and waits for the device to see it. */
void host_resume(void);

/* Waits for a connect of the device stack, then enumerates the device. */
void host_attach(struct usb_device_descriptor *desc);

/* Checks the three strings of the device against their ASCII text. */
void host_check_strings(const struct usb_device_descriptor *desc, const char *manufacturer,
			const char *product, const char *serial);

/* Reads the configuration and sets it: the keyboard joins it. */
void host_configure(void);

/* The uptime at which the keyboard joined the first configuration that the host set, or -1. */
int64_t host_first_join_ms(void);

/*
 * The interfaces of the configuration that host_configure() read: copies up to
 * @p max of their classes, and returns their number.
 */
size_t host_interface_classes(uint8_t *classes, size_t max);

/* Sends the keyboard the host's lock LEDs with SET_REPORT on the control endpoint. */
void host_set_leds(uint8_t leds);

/* Sends the keyboard the host's lock LEDs as an output report on its interrupt OUT endpoint. */
void host_send_leds(uint8_t leds);

/*
 * The uptime at which the flow submitted its first report, of those that the
 * keyboard accepted, at or after @p from_ms; -1 when it submitted none.
 */
int64_t host_first_submit_ms(int64_t from_ms);

/* The flow's submits that the keyboard accepted so far. */
size_t host_submit_count(void);

/*
 * The flow's next @p count submits, counted from this call, return the
 * errors of @p errs in turn instead of reaching the keyboard; a 0 lets that
 * submit through.
 */
void host_refuse_submits(const int *errs, size_t count);

/* The next message of @p type that the device stack sends does not reach the flow. */
void host_withhold_message(enum usbd_msg_type type);

/* The messages withheld from the flow so far. */
uint32_t host_withheld(void);

/*
 * Hands the flow's listener an error of the controller, which no case of the
 * suite causes on the virtual controller, and returns once the listener has
 * run.
 */
void host_udc_error(void);

/* Forgets the reports received so far. */
void host_clear_reports(void);

/*
 * Polls the keyboard's endpoint until @p count reports in all have come since
 * host_clear_reports(), until @p until_ms, or until a wrap stops the host.
 *
 * @retval 0 The reports have come.
 * @retval -ETIMEDOUT @p until_ms passed.
 * @retval -ECANCELED The device is leaving the bus.
 */
int host_poll(size_t count, int64_t until_ms);

/* The reports received since host_clear_reports(); returns their number. */
size_t host_reports(const struct host_report **reports);

/* What the wraps have seen. */
void host_disconnects(struct host_disconnects *out);

/* The test's own removal of the keyboard, once the payload has ended. */
void host_down(void);

/* After a case: takes everything back and the device off the bus, without asserting. */
void host_cleanup(void);

#endif /* TEST_APP_START_HOST_H_ */
