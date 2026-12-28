/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The chip's registers that the card test reads back.
 *
 * The pads of /zephyr,user's checked-pads and the two PLLs, read through the
 * HAL's structures and never written. Each function prints one line of the
 * pass and returns its verdict.
 */

#ifndef PLUGNPWN_BRINGUP_SD_CARD_REGS_H_
#define PLUGNPWN_BRINGUP_SD_CARD_REGS_H_

#include <stdbool.h>

/**
 * @brief Read the checked pads back and print them as one line.
 *
 * Reads each pad's register once, prints it raw and then the verdict: every
 * pad at the expected drive strength and slew rate, each pad of pull-up-pads
 * pulled up and not down, each pad of no-pull-pads pulled neither way.
 *
 * @param at The point of the pass, printed as the line's "at" field.
 *
 * @retval true Every pad passed.
 * @retval false A pad failed.
 */
bool regs_pads(const char *at);

/**
 * @brief Read the two PLLs back and print them, with the clock driver's rate, as one line.
 *
 * Reads the system PLL and the USB PLL: their four dividers, their lock bits,
 * and the VCO and output frequencies that follow from the dividers and the
 * crystal. The system clock's rate that the clock driver reports is printed
 * as a cross-check and is not judged.
 *
 * @retval true Both PLLs are locked and hold the dividers of their devicetree
 *         nodes.
 * @retval false A PLL is not locked or holds another divider.
 */
bool regs_clocks(void);

#endif /* PLUGNPWN_BRINGUP_SD_CARD_REGS_H_ */
