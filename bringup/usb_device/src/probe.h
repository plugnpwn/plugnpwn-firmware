/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The suspend probe of the USB device image.
 *
 * While the bus is suspended the probe puts the SoC into a low-power state, or
 * into several in turn, and brings it back when the bus or a timer ends the
 * state. It prints one line before and one after each state.
 */

#ifndef PLUGNPWN_BRINGUP_USB_DEVICE_PROBE_H_
#define PLUGNPWN_BRINGUP_USB_DEVICE_PROBE_H_

#include <zephyr/kernel.h>

/**
 * @brief Check the clocks, start the timer and print the probe's start line.
 *
 * Without a passed check and a started timer the probe enters no state. Call
 * once, from the thread that calls probe_run().
 */
void probe_start(void);

/**
 * @brief Wake a state that the bus ends.
 *
 * Call after every message of the USB stack, also after one that did not fit in
 * the queue. Never waits.
 */
void probe_wake(void);

/**
 * @brief Run the probe's states while the bus is suspended.
 *
 * Enters nothing when a message waits in the queue, when the start-up check or
 * the timer failed, or after a failed restore of the clocks. Returns when the
 * bus has ended a state or the last state is over.
 *
 * @param events The image's event queue: a message in it means that the bus has
 *               moved on.
 */
void probe_run(struct k_msgq *events);

#endif /* PLUGNPWN_BRINGUP_USB_DEVICE_PROBE_H_ */
