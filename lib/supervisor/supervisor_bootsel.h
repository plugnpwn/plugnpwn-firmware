/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The RP2350 port's reading of a sample of the BOOTSEL button. It is a header of its own, so that
 * a test in emulation can check the mapping without the SoC.
 */

#ifndef PLUGNPWN_LIB_SUPERVISOR_BOOTSEL_H_
#define PLUGNPWN_LIB_SUPERVISOR_BOOTSEL_H_

#include <errno.h>

#include "input_rpi_pico_bootsel.h"

/**
 * @brief Map a sample of the BOOTSEL button's driver to the level of the sample step.
 *
 * The released button holds the line high through the pad's pull-up. Whether the sample first
 * waited for a flash access to end says nothing about the line.
 *
 * @param sample What rpi_pico_bootsel_sample() returned.
 *
 * @retval 1 The line reads pressed.
 * @retval 0 The line reads released.
 * @retval -EBUSY Nothing was sampled.
 */
static inline int pnp_supervisor_bootsel_level(int sample)
{
	if (sample < 0) {
		return -EBUSY;
	}

	return ((sample & RPI_PICO_BOOTSEL_SAMPLE_HIGH) != 0) ? 0 : 1;
}

#endif /* PLUGNPWN_LIB_SUPERVISOR_BOOTSEL_H_ */
