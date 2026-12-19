/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The two steps of the supervisor that depend on the SoC. The library holds defaults for a SoC
 * without a port, which has no records and no restart; a port, or a test, defines them again.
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

#endif /* PLUGNPWN_LIB_SUPERVISOR_ARCH_H_ */
