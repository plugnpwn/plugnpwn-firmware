/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test as the USB host, on Zephyr's virtual controller pair. It drives the
 * virtual host controller through the controller interface and has one
 * transfer queued at a time, which it waits for. The virtual bus has few
 * packets, and a transfer that gets no reply uses them up, so no transfer of
 * the host is queued when the device leaves the bus or when the host resets
 * the bus. The functions that run transfers assert their steps, and so belong
 * in a case.
 */

#ifndef TEST_LIB_DRIVE_USB_HOST_H_
#define TEST_LIB_DRIVE_USB_HOST_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/usb/usb_ch9.h>

#include "bot.h"

/*
 * The host's longest bulk transfer, a multiple of the bulk packet size. Its
 * buffers come from a heap of CONFIG_UHC_BUF_POOL_SIZE bytes that keeps its
 * own records in those bytes, so the host moves at most half of the pool at a
 * time.
 */
#define HOST_XFER_MAX 512U

/* The bulk pipes of the host, for the Bulk-Only Transport of bot.c. */
extern const struct bot_pipes host_pipes;

/* Initialises and enables the host controller, which drops the connects before. */
int host_init(void);

/* Forgets the connects and the removals that the host saw so far. */
void host_events_reset(void);

/* Waits for the device to leave the bus: 0, or -EAGAIN when @p timeout passes. */
int host_wait_removed(k_timeout_t timeout);

/*
 * Once the device has connected: resets the bus, reads the device descriptor
 * into @p desc, addresses the device, reads the configuration for its
 * endpoints and selects configuration 1.
 */
void host_enumerate(struct usb_device_descriptor *desc);

/* The transfers of the host that the device answered with a stall, since the start. */
uint32_t host_stalls(void);

/* A transfer of the host is queued. */
bool host_busy(void);

/*
 * Takes back a transfer that a failed case left queued, frees it, and forgets
 * the device's address. It asserts nothing, so that the after hook can call it.
 */
void host_recover(void);

#endif /* TEST_LIB_DRIVE_USB_HOST_H_ */
