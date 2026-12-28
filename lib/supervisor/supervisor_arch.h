/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The five steps of the supervisor that depend on the SoC: the capture of the reset records, the
 * restart, a sample of the button's line, a delay, and the step that takes the device off the USB
 * bus. The library holds defaults for a SoC without a port, which has no records, no restart and
 * no sample, and leaves the bus to its device stack; a port, or a test, defines them again.
 */

#ifndef PLUGNPWN_LIB_SUPERVISOR_ARCH_H_
#define PLUGNPWN_LIB_SUPERVISOR_ARCH_H_

#include <plugnpwn/supervisor.h>

/**
 * @brief Read the reset records, then mark that the firmware ran.
 *
 * Called once at start-up, at the first level of initialisation: before any
 * driver starts, and before the kernel can serve a call. After the read,
 * SCRATCH0 holds neither the restart marker nor the fault marker, and
 * SCRATCH1 holds the run marker.
 *
 * @param[out] records The records as found.
 *
 * @retval 0 @p records holds the records.
 * @retval -ENOTSUP The SoC has no records.
 */
int pnp_supervisor_arch_capture(struct pnp_start_records *records);

/**
 * @brief Mark the restart and reset the system.
 *
 * Leaves @p marker where the capture of the next start reads it, then resets
 * the system. Does not return when the reset succeeds. When it returns, the
 * marker has been cleared again.
 *
 * @param marker The marker of the restart, which the next start reads.
 *
 * @retval -ENOTSUP The SoC has no restart.
 * @retval -EIO The reset failed.
 */
int pnp_supervisor_arch_reboot(uint32_t marker);

/**
 * @brief Read the line of the button chosen as @c plugnpwn,button once.
 *
 * Reads the line itself, without the kernel and without the button's
 * events, so that it can be called with interrupts locked, also in the
 * handler of a fatal error. The library calls it only once the button's
 * device is ready.
 *
 * @retval 1 The line reads pressed.
 * @retval 0 The line reads released.
 * @retval -EBUSY The line could not be read this time.
 * @retval -ENOTSUP This SoC or this button gives no direct sample.
 */
int pnp_supervisor_arch_button_sample(void);

/**
 * @brief Wait at least @p us microseconds.
 *
 * Callable with interrupts locked. A port's delay uses no interrupt and no
 * kernel service. The library's default calls k_busy_wait(), which needs the
 * kernel's system timer: it is there for a port that samples the line but
 * has no delay of its own, and the library calls no delay where the sample
 * answers -ENOTSUP.
 *
 * @param us The time to wait, in microseconds.
 */
void pnp_supervisor_arch_delay(uint32_t us);

/**
 * @brief Take the device off the USB bus at once.
 *
 * Without the kernel, so that the handler of a fatal error can call it with
 * interrupts locked, in any state of the USB controller, and more than once.
 * The library's default does nothing.
 */
void pnp_supervisor_arch_bus_leave(void);

#endif /* PLUGNPWN_LIB_SUPERVISOR_ARCH_H_ */
