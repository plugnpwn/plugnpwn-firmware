/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The RP2350's reset records and restart. The power manager keeps a record of the last chip
 * reset, which a reset of the core alone leaves as it was; the watchdog's REASON register says
 * whether the watchdog reset the chip; the boot ROM reports the type of the last boot. The
 * watchdog's SCRATCH registers lose their values at every chip-level reset, of the kinds that the
 * power manager records: power-on, brown-out, the RUN pin, a reset request from the Arm debugger,
 * a rescue reset, a system reset from the RISC-V debugger, a power-down of the switched core, a
 * supply glitch, and a watchdog timeout configured in the power manager to reset it, the switched
 * core or the power-on state machine. Whether a debugger's warm reset of a core clears them is not
 * documented. The boot ROM uses SCRATCH2 to SCRATCH7 for a reboot and the watchdog's driver
 * clears SCRATCH4 to SCRATCH7, so the library's markers live in SCRATCH0 and SCRATCH1.
 *
 * Zephyr's own reboot resets the core only: the peripherals keep running and the power manager
 * records nothing. The restart therefore resets the system through the boot ROM: every stage of
 * the power-on state machine but the processors' cold domain, and no more. The power manager,
 * its reset record and the debug port keep their state, and the marker of the restart, after a
 * request or after a fatal error, survives for that reason.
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

	/* A restart's marker counts for one start; the run marker stays until a hard reset. */
	watchdog_hw->scratch[0] = 0U;
	watchdog_hw->scratch[1] = PNP_START_RAN_MARKER;

	return 0;
}

int pnp_supervisor_arch_reboot(uint32_t marker)
{
	unsigned int key;
	int ret;

	/*
	 * The boot ROM resets the chip through the watchdog 1 ms after the call, and a feed in that
	 * time would load the watchdog's own timeout again: nothing may run until the reset.
	 */
	key = irq_lock();
	watchdog_hw->scratch[0] = marker;
	ret = rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_NORMAL | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 1U,
			 0U, 0U);
	/*
	 * Not reached with these constant arguments. Were it reached, the boot ROM would already
	 * have disabled the watchdog and rewritten its stage selection, while the watchdog's driver
	 * would still report every feed as successful.
	 */
	watchdog_hw->scratch[0] = 0U;
	irq_unlock(key);

	/* The ROM's error codes overlap the errno values that the caller tells apart. */
	LOG_ERR("Boot ROM reboot failed: %d", ret);

	return -EIO;
}
