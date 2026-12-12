/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The RP2350's reset records and restart. The power manager keeps a record of the last chip
 * reset, which a reset of the core alone leaves as it was; the watchdog's REASON register says
 * whether the watchdog reset the chip; the boot ROM reports the type of the last boot. The
 * watchdog's SCRATCH registers keep their values across every reset but power-on, brown-out,
 * the RUN pin and a debugger's reset. The boot ROM uses SCRATCH4 to SCRATCH7 and the watchdog's
 * driver clears them, so the library's markers live in SCRATCH0 and SCRATCH1.
 *
 * Zephyr's own reboot resets the core only: the peripherals keep running and the power manager
 * records nothing. The restart therefore resets the whole chip through the boot ROM.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* The HAL's headers need its base header first. */
#include <pico.h>

#include <boot/bootrom_constants.h>
#include <boot/picoboot_constants.h>
#include <hardware/regs/powman.h>
#include <hardware/structs/powman.h>
#include <hardware/structs/watchdog.h>
#include <pico/bootrom.h>

#include <plugnpwn/supervisor.h>

#include "supervisor_arch.h"

LOG_MODULE_DECLARE(pnp_supervisor, CONFIG_PNP_SUPERVISOR_LOG_LEVEL);

/* A fatal error would end in Zephyr's reboot, which resets the core alone. */
BUILD_ASSERT(!IS_ENABLED(CONFIG_RESET_ON_FATAL_ERROR),
	     "CONFIG_RESET_ON_FATAL_ERROR resets the RP2350's core alone: leave it off");

/* The table reads the records with the library's own constants. */
BUILD_ASSERT(PNP_START_CHIP_RESET_POR == POWMAN_CHIP_RESET_HAD_POR_BITS);
BUILD_ASSERT(PNP_START_CHIP_RESET_BOR == POWMAN_CHIP_RESET_HAD_BOR_BITS);
BUILD_ASSERT(PNP_START_CHIP_RESET_RUN_LOW == POWMAN_CHIP_RESET_HAD_RUN_LOW_BITS);
BUILD_ASSERT(PNP_START_CHIP_RESET_DP_RESET_REQ == POWMAN_CHIP_RESET_HAD_DP_RESET_REQ_BITS);
BUILD_ASSERT(PNP_START_CHIP_RESET_RESCUE == POWMAN_CHIP_RESET_HAD_RESCUE_BITS);
BUILD_ASSERT(PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ ==
	     POWMAN_CHIP_RESET_HAD_HZD_SYS_RESET_REQ_BITS);
BUILD_ASSERT(PNP_START_BOOT_TYPE_FLASH_UPDATE == BOOT_TYPE_FLASH_UPDATE);

int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	records->chip_reset = powman_hw->chip_reset;
	records->watchdog_reason = watchdog_hw->reason;
	records->boot_type = rom_get_last_boot_type();
	records->scratch0 = watchdog_hw->scratch[0];
	records->scratch1 = watchdog_hw->scratch[1];

	/* The restart marker counts for one start; the run marker stays until a hard reset. */
	watchdog_hw->scratch[0] = 0U;
	watchdog_hw->scratch[1] = PNP_START_RAN_MARKER;

	return 0;
}

int pnp_supervisor_arch_reboot(void)
{
	unsigned int key;
	int ret;

	/*
	 * The boot ROM resets the chip through the watchdog 1 ms after the call, and a feed in that
	 * time would load the watchdog's own timeout again: nothing may run until the reset.
	 */
	key = irq_lock();
	watchdog_hw->scratch[0] = PNP_START_RESTART_MARKER;
	ret = rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 1U,
			 0U, 0U);
	watchdog_hw->scratch[0] = 0U;
	irq_unlock(key);

	/* The ROM's error codes overlap the errno values that the caller tells apart. */
	LOG_ERR("Boot ROM reboot failed: %d", ret);

	return -EIO;
}
