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
 *
 * After a fatal error the library's handler reads the BOOTSEL button's line itself, through the
 * routine of the button's driver, which runs from RAM with interrupts locked and needs no kernel
 * object. Between two samples it waits on TIMER0's raw counter, which that routine reads too,
 * with a bound of loop passes for a counter that does not move, so that the wait does not rest on
 * the kernel's system timer. Before it waits, the handler takes the device off the USB bus with
 * the store with which the controller's driver switches the pull-up off. These three steps build
 * for the board but have not run on it.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* The HAL's headers need its base header first. */
#include <pico.h>

#include <boot/bootrom_constants.h>
#include <boot/picoboot_constants.h>
#include <hardware/regs/addressmap.h>
#include <hardware/regs/clocks.h>
#include <hardware/regs/powman.h>
#include <hardware/regs/usb.h>
#include <hardware/structs/clocks.h>
#include <hardware/structs/powman.h>
#include <hardware/structs/resets.h>
#include <hardware/structs/timer.h>
#include <hardware/structs/usb.h>
#include <hardware/structs/watchdog.h>
#include <pico/bootrom.h>

#include <plugnpwn/supervisor.h>

#include "supervisor_arch.h"
#include "supervisor_bootsel.h"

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

/*
 * The direct sample exists for the BOOTSEL button only, through its driver's routine; any other
 * button keeps the library's default. The delay shares the condition, because the routine's file
 * holds the build checks that make TIMER0's raw counter count microseconds.
 */
#if DT_NODE_HAS_COMPAT(DT_CHOSEN(plugnpwn_button), raspberrypi_pico_bootsel) &&                    \
	defined(CONFIG_INPUT_RPI_PICO_BOOTSEL)

/*
 * The delay's bound, in loop passes per microsecond: a pass reads the timer and takes one cycle
 * of the core's clock or more, so the bound cannot end the wait early, and it ends the wait when
 * the timer does not count. Rounded up, so that a clock of a fraction of a megahertz does not
 * shorten it.
 */
#define DELAY_PASSES_PER_US DIV_ROUND_UP(DT_PROP(DT_NODELABEL(clk_sys), clock_frequency), 1000000U)

int pnp_supervisor_arch_button_sample(void)
{
	return pnp_supervisor_bootsel_level(rpi_pico_bootsel_sample());
}

void pnp_supervisor_arch_delay(uint32_t us)
{
	const uint64_t passes = (uint64_t)us * DELAY_PASSES_PER_US;
	const uint32_t start = timer0_hw->timerawl;

	/* Above us means more than us, whatever the phase of the first read. */
	for (uint64_t n = 0U; n < passes; n++) {
		if ((timer0_hw->timerawl - start) > us) {
			break;
		}
	}
}

#endif /* BOOTSEL button with its driver */

#if DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usbd))

#define USB_NODE DT_NODELABEL(usbd)

/* The node's clock is the one whose enable bit the step reads by its name in the HAL. */
BUILD_ASSERT(DT_CLOCKS_CELL(USB_NODE, clk_id) == clk_usb,
	     "The USB device controller's clock must be CLK_USB");

void pnp_supervisor_arch_bus_leave(void)
{
	const resets_hw_t *const resets = (const resets_hw_t *)DT_REG_ADDR(DT_RESET_CTLR(USB_NODE));
	const clocks_hw_t *const clocks =
		(const clocks_hw_t *)DT_REG_ADDR_BY_NAME(DT_CLOCKS_CTLR(USB_NODE), clocks);
	usb_hw_t *const usb = (usb_hw_t *)DT_REG_ADDR(USB_NODE);

	/*
	 * In reset the pull-up is off, at its reset value, and the device stack gates the clock
	 * only after its disable has switched the pull-up off: a controller in either state is off
	 * the bus already, and its registers are left alone. The reset is never touched: it would
	 * isolate the transceiver again, and the step does not depend on what an isolated
	 * transceiver holds on the bus lines.
	 */
	if (((resets->reset_done & BIT(DT_RESET_ID(USB_NODE))) == 0U) ||
	    ((clocks->clk[DT_CLOCKS_CELL(USB_NODE, clk_id)].ctrl &
	      CLOCKS_CLK_USB_CTRL_ENABLE_BITS) == 0U)) {
		return;
	}

	/* The driver's own store: the pull-up's bit to the register's atomic clear alias. */
	sys_write32(USB_SIE_CTRL_PULLUP_EN_BITS, REG_ALIAS_CLR_BITS | (mem_addr_t)&usb->sie_ctrl);
}

#endif /* DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(usbd)) */
