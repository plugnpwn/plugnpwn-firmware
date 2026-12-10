/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The device of the tests: a context of the device stack on the controller
 * zephyr_udc0, with the tree's loopback class as its one function.
 */

#ifndef TEST_DEVICE_H_
#define TEST_DEVICE_H_

#include <zephyr/usb/usbd.h>

/* A test pair of pid.codes, for private, in-house testing only. */
#define TEST_DEVICE_VID 0x1209U
#define TEST_DEVICE_PID 0x0001U

/* The context. Until test_device_register() its IDs are 0000:0000. */
struct usbd_context *test_device_usbd(void);

/*
 * Registers the identity, as the firmware does once it is known: the strings,
 * the full-speed configuration with the loopback function, the class codes
 * and the IDs above. Call it before usbd_init(), again after each
 * usbd_shutdown(). Returns 0, or the error of the first step that fails.
 */
int test_device_register(void);

#endif /* TEST_DEVICE_H_ */
