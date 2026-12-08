/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/platform/hooks.h>

/* pico-sdk includes */
#include <hardware/address_mapped.h>
#include <hardware/platform_defs.h>
#include <hardware/regs/powman.h>
#include <hardware/structs/powman.h>

#include <plugnpwn/core_supply.h>

/*
 * Polls of the regulator's update flag before the wait gives up: far more than
 * an update needs. The kernel is not running yet, so the wait cannot sleep.
 */
#define CORE_SUPPLY_UPDATE_POLLS 100000U

static int core_supply_status;

int plugnpwn_core_supply_status(void)
{
	return core_supply_status;
}

static int core_supply_wait_update(void)
{
	int ret = -ETIMEDOUT;

	for (uint32_t i = 0U; i < CORE_SUPPLY_UPDATE_POLLS; i++) {
		if ((powman_hw->vreg & POWMAN_VREG_UPDATE_IN_PROGRESS_BITS) == 0U) {
			ret = 0;
			break;
		}
	}

	return ret;
}

void board_early_init_hook(void)
{
	/*
	 * The core supply comes from a regulator on the board, so the on-chip
	 * regulator stays in high impedance. This runs at every start, watchdog
	 * restarts included; setting bits that are already set is harmless.
	 * Each write carries the power manager's password and goes through the
	 * set alias, which leaves the other fields of the register as they are.
	 * Only a reset of the power manager locks the regulator's controls
	 * again. A watchdog restart, as Zephyr's watchdog driver sets it up,
	 * does not reset the power manager.
	 */
	hw_set_bits(&powman_hw->vreg_ctrl, POWMAN_PASSWORD_BITS | POWMAN_VREG_CTRL_UNLOCK_BITS);

	/* The high-impedance bit is written whatever the outcome of the wait. */
	core_supply_status = core_supply_wait_update();

	hw_set_bits(&powman_hw->vreg, POWMAN_PASSWORD_BITS | POWMAN_VREG_HIZ_BITS);
}
