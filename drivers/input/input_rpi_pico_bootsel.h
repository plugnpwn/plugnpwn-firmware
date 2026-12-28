/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The parts of the BOOTSEL button driver that touch the SoC's registers. The button pulls the
 * flash chip-select pad to ground through a resistor, and while the memory interface drives the
 * pad, the pad's input shows the interface, not the button. A sample therefore takes the pad from
 * the memory interface for a few microseconds, running from RAM with interrupts locked.
 */

#ifndef ZEPHYR_DRIVERS_INPUT_INPUT_RPI_PICO_BOOTSEL_H_
#define ZEPHYR_DRIVERS_INPUT_INPUT_RPI_PICO_BOOTSEL_H_

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Bit of a sample that holds the line's level: set while the button is released. */
#define RPI_PICO_BOOTSEL_SAMPLE_HIGH BIT(0)

/** Bit of a sample that is set when the sample first waited for a flash access to end. */
#define RPI_PICO_BOOTSEL_SAMPLE_WAITED BIT(1)

/**
 * @brief Sample the button's line once.
 *
 * Runs from RAM with interrupts locked, and takes the chip-select pad only once the memory
 * interface has left it idle for a while. Declared with __ramfunc so that callers in flash reach
 * it with a long call.
 *
 * Besides the driver's poll, the supervisor library's port for the RP2350 calls it, before the
 * library's restart and in its handler of fatal errors. The library calls it only once this
 * driver's device is ready, and always with interrupts locked.
 *
 * @return The sample, RPI_PICO_BOOTSEL_SAMPLE_HIGH and RPI_PICO_BOOTSEL_SAMPLE_WAITED.
 * @retval -EBUSY The memory interface kept the chip select busy, and nothing was sampled.
 */
__ramfunc int rpi_pico_bootsel_sample(void);

/**
 * @brief Check that the chip-select pad is set up as the button needs.
 *
 * The released button reads high through the pad's own pull-up.
 *
 * @retval 0 Input enabled, pull-up on, pull-down off, isolation off, drive stronger than 2 mA.
 * @retval -EIO The pad is set up otherwise.
 */
int rpi_pico_bootsel_pad_check(void);

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_DRIVERS_INPUT_INPUT_RPI_PICO_BOOTSEL_H_ */
