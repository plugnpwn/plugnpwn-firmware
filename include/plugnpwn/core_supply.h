/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PLUGNPWN_CORE_SUPPLY_H_
#define PLUGNPWN_CORE_SUPPLY_H_

#include <errno.h>

/**
 * @brief Report how the board's core-supply sequence ended at start.
 *
 * The core of the PlugnPwn board is supplied by a regulator on the board. At
 * every start, before any device is initialised, the board code puts the
 * chip's own regulator in high impedance. It first waits, for a bounded time,
 * for an update of that regulator to end, and goes on whatever the outcome.
 *
 * Every other board gets an inline function that returns -ENOTSUP, so code
 * built for several boards needs no conditional compilation.
 *
 * @retval 0 The wait ended because the update was over.
 * @retval -ETIMEDOUT The wait ended at its bound.
 * @retval -ENOTSUP The board has no such sequence.
 */
#if defined(CONFIG_BOARD_PLUGNPWN) || defined(__DOXYGEN__)
int plugnpwn_core_supply_status(void);
#else
static inline int plugnpwn_core_supply_status(void)
{
	return -ENOTSUP;
}
#endif

#endif /* PLUGNPWN_CORE_SUPPLY_H_ */
