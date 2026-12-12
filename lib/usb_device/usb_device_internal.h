/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What the device library offers the libraries of its functions, and not the
 * application.
 */

#ifndef PLUGNPWN_LIB_USB_DEVICE_INTERNAL_H_
#define PLUGNPWN_LIB_USB_DEVICE_INTERNAL_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Whether the caller may present or remove a set: it is neither an interrupt
 * nor the system work queue. A function's library refuses such a caller
 * before anything else, as the device library does.
 */
bool pnp_usb_device_caller_is_allowed(void);

/*
 * Makes the keyboard function available: its HID device is registered, so a
 * set with the keyboard may be presented. Called by pnp_usb_keyboard_init(),
 * after pnp_usb_device_init(). Returns 0, or -EPERM when pnp_usb_device_init()
 * has not completed: a call of it failed, and a later one answers -EALREADY.
 */
int pnp_usb_device_keyboard_available(void);

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_LIB_USB_DEVICE_INTERNAL_H_ */
