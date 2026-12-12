/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The step of the supervisor that depends on the SoC. The library holds a default for a SoC
 * without a port, which has no records; a port, or a test, defines it again.
 */

#ifndef PLUGNPWN_LIB_SUPERVISOR_ARCH_H_
#define PLUGNPWN_LIB_SUPERVISOR_ARCH_H_

#include <plugnpwn/supervisor.h>

/**
 * @brief Read the reset records, then mark that the firmware ran.
 *
 * Called once at start-up, at the first level of initialisation: before any
 * driver starts, and before the kernel can serve a call. After the read,
 * SCRATCH0 no longer holds the restart marker and SCRATCH1 holds the run
 * marker.
 *
 * @param[out] records The records as found.
 *
 * @retval 0 @p records holds the records.
 * @retval -ENOTSUP The SoC has no records.
 */
int pnp_supervisor_arch_capture(struct pnp_start_records *records);

#endif /* PLUGNPWN_LIB_SUPERVISOR_ARCH_H_ */
