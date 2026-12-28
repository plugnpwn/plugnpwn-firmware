/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The suite's counting GPIO controller: one line whose raw level the cases set. It counts the
 * reads and configurations that reach it and fails the read that a case chooses.
 */

#ifndef COUNTING_GPIO_H_
#define COUNTING_GPIO_H_

#include <stdint.h>

#include <zephyr/drivers/gpio.h>

/* Sets the line's raw level, 0 or 1, for the reads that follow */
void counting_gpio_set_raw(int level);

/* The reads of the controller since the start */
uint32_t counting_gpio_reads(void);

/* The configurations of the line since the start, and the flags of the last one */
uint32_t counting_gpio_configures(void);
gpio_flags_t counting_gpio_flags(void);

/*
 * The nth read from now, counted from 1, returns error instead of a level; with nth 0 no read
 * fails.
 */
void counting_gpio_fail_read(uint32_t nth, int error);

#endif /* COUNTING_GPIO_H_ */
