/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The cause of the latest start, a hardware watchdog and a restart.
 *
 * The library reads the chip's reset records once at start-up, before any
 * driver can touch them, and maps them to the cause of the start with one
 * ordered table. It arms the hardware watchdog of the @c watchdog0 alias and
 * feeds it from a cooperative thread of its own, so the watchdog does not
 * depend on the progress of the application's work. Its restart resets the
 * system through the boot ROM once the button that the devicetree chooses as
 * @c plugnpwn,button has stayed released for a settle time and, where the
 * SoC's port samples the button's line, the line reads released right before
 * the reset: a reset with that button down would start the USB boot loader.
 * A reset by the watchdog after a hang cannot wait for the button.
 *
 * With CONFIG_PNP_SUPERVISOR_FAULT_RESTART the library also handles the
 * kernel's fatal errors. Its handler takes the device off the USB bus at
 * once: a host keeps the keys of a keyboard's last report down for as long
 * as the device stays on the bus. It then samples the button's line itself,
 * with interrupts locked, and restarts the system in the same way, with a
 * marker of its own, once the line has read released across the settle
 * time, so that the next start reads as @ref PNP_START_CAUSE_FAULT. It
 * feeds the watchdog once as its wait starts and then at every sample that
 * reads pressed. It restarts at once without a chosen button, after a fault
 * that came before the library's start-up, with a button that failed to
 * start and where the port gives no direct sample, and without a release
 * run after 20 samples that could not be taken with no pressed sample
 * between them. In a start whose cause is already
 * @ref PNP_START_CAUSE_FAULT the handler halts instead, and only the
 * watchdog, when armed, restarts the chip; where the handler samples the
 * line, a button that reads pressed in that halt holds the reset back until
 * a whole timeout after the last pressed sample.
 *
 * The restart resets every stage of the power-on state machine but the
 * processors' cold domain, and no more: the power manager, its record of the
 * last chip reset and the debug port keep their state, and the library's
 * markers survive for that reason.
 *
 * The records exist on the RP2350 only. On another SoC they are unavailable,
 * the cause is @ref PNP_START_CAUSE_OTHER and the restart is not supported.
 */

#ifndef PLUGNPWN_SUPERVISOR_H_
#define PLUGNPWN_SUPERVISOR_H_

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_supervisor Start cause, watchdog and restart
 * @{
 */

/**
 * @name Bits of the power manager's record of the last chip reset
 * @{
 */
/** Power-on. */
#define PNP_START_CHIP_RESET_POR               BIT(16)
/** Brown-out. */
#define PNP_START_CHIP_RESET_BOR               BIT(17)
/** The RUN pin. */
#define PNP_START_CHIP_RESET_RUN_LOW           BIT(18)
/** A reset request from the Arm debugger. */
#define PNP_START_CHIP_RESET_DP_RESET_REQ      BIT(19)
/** A rescue reset from the debugger. */
#define PNP_START_CHIP_RESET_RESCUE            BIT(21)
/** A system reset request from the RISC-V debugger. */
#define PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ BIT(27)
/** @} */

/** The boot ROM's type of a boot that follows a firmware update. */
#define PNP_START_BOOT_TYPE_FLASH_UPDATE 4

/** The marker in watchdog SCRATCH0 of a restart that the firmware asked for. */
#define PNP_START_RESTART_MARKER 0x504e5052U

/** The marker in watchdog SCRATCH0 of a restart that the firmware made after a fatal error. */
#define PNP_START_FAULT_MARKER 0x504e5046U

/** The marker in watchdog SCRATCH1 of a firmware that has run since the last hard reset. */
#define PNP_START_RAN_MARKER 0x504e5055U

/** The cause of the latest start. */
enum pnp_start_cause {
	/** Any other start, or a start whose records are unavailable. */
	PNP_START_CAUSE_OTHER = 0,
	/** The first boot after a firmware update. */
	PNP_START_CAUSE_UPDATE,
	/** A restart that the firmware asked for with pnp_supervisor_restart(). */
	PNP_START_CAUSE_RESTART,
	/** A reset by a debugger. */
	PNP_START_CAUSE_DEBUG,
	/** A reset by the watchdog: a timeout, or a reboot through the watchdog. */
	PNP_START_CAUSE_WATCHDOG,
	/** Power came on: power-on, brown-out or the RUN pin, with no firmware run since. */
	PNP_START_CAUSE_POWER,
	/** A restart that the firmware made after a fatal error. */
	PNP_START_CAUSE_FAULT,
};

/** The chip's reset records as the library found them at start-up. */
struct pnp_start_records {
	/** The power manager's record of the last chip reset (CHIP_RESET). */
	uint32_t chip_reset;
	/** The watchdog's REASON register: not 0 when the watchdog reset the chip. */
	uint32_t watchdog_reason;
	/** The boot ROM's type of the last boot, or a negative value when it gave none. */
	int32_t boot_type;
	/**
	 * Watchdog SCRATCH0: @ref PNP_START_RESTART_MARKER after a restart that the firmware asked
	 * for, @ref PNP_START_FAULT_MARKER after one that it made after a fatal error.
	 */
	uint32_t scratch0;
	/** Watchdog SCRATCH1: @ref PNP_START_RAN_MARKER unless a hard reset cleared it. */
	uint32_t scratch1;
};

/**
 * @brief Map reset records to the cause of a start.
 *
 * A pure function over one ordered table: the first row that matches gives
 * the cause. Only @ref PNP_START_CAUSE_POWER needs the run marker to be
 * absent, so the power-on record that the power manager keeps across a soft
 * reset never reads as a new power-on.
 *
 * A NULL @p records breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns
 * @ref PNP_START_CAUSE_OTHER.
 *
 * @param records The records to map.
 *
 * @retval PNP_START_CAUSE_UPDATE The boot type is a boot after a firmware update.
 * @retval PNP_START_CAUSE_FAULT Otherwise, SCRATCH0 holds the fault marker.
 * @retval PNP_START_CAUSE_RESTART Otherwise, SCRATCH0 holds the restart marker.
 * @retval PNP_START_CAUSE_WATCHDOG Otherwise, the watchdog's REASON is not 0.
 * @retval PNP_START_CAUSE_DEBUG Otherwise, the chip reset record holds a debugger's reset: a
 *         reset request from the Arm debugger, a rescue reset or a system reset request from the
 *         RISC-V debugger.
 * @retval PNP_START_CAUSE_POWER Otherwise, the chip reset record holds a power-on, a brown-out
 *         or the RUN pin, and SCRATCH1 lacks the run marker.
 * @retval PNP_START_CAUSE_OTHER No row matches.
 */
enum pnp_start_cause pnp_supervisor_classify(const struct pnp_start_records *records);

/**
 * @brief The cause of the latest start.
 *
 * The library maps the records once at start-up, before any driver starts.
 *
 * @return The cause that pnp_supervisor_classify() gives for the records, or
 *         @ref PNP_START_CAUSE_OTHER when they are unavailable.
 */
enum pnp_start_cause pnp_supervisor_start_cause(void);

/**
 * @brief The reset records that the library found at start-up.
 *
 * The records stay as they were found: the markers that the library writes
 * after reading them are not in them.
 *
 * @return The records, which do not change while the firmware runs, or NULL
 *         when the SoC has none.
 */
const struct pnp_start_records *pnp_supervisor_start_records(void);

/**
 * @brief Restart the chip once the button is released.
 *
 * With a button chosen as @c plugnpwn,button, the call waits until the
 * button is released and has stayed released for
 * CONFIG_PNP_SUPERVISOR_SETTLE_MS, counted from the call at the earliest, so
 * that a press still in its debounce has been reported. Any event of the
 * button starts that time again. The time also counts only while the call
 * wakes on time: it waits in steps of at most 5 ms, and a step that ends
 * more than 5 ms late means that a thread or an interrupt held the
 * processor, so the button's driver may not have polled; the time then
 * starts again from that wake. When the time has ended, the call locks
 * interrupts and, where the SoC's port samples the button's line, reads the
 * line once more, raw, and the reset follows inside that lock: a press that
 * began shortly before is still in its debounce, and no event tells of it
 * yet. A pressed sample, or one that could not be taken, starts the time
 * again; where the port gives no direct sample the events alone decide. The
 * call restarts the chip only when the button is released, the time ended
 * on time and no later than @p release, and, where the port samples the
 * line, the line read released. Without a chosen button it does not wait.
 * The call then marks the restart, so that the next start reads as
 * @ref PNP_START_CAUSE_RESTART, and resets the system through the boot ROM.
 *
 * The call leaves the USB bus to the device stack: a caller that restarts
 * on purpose takes the device off the bus through the stack first, or lets
 * the reset end the connection.
 *
 * One call waits at a time; a second one waits for the first, within its own
 * @p release.
 *
 * @param release How long the button may take, from the call. With a chosen
 *        button, a time at least a millisecond shorter than
 *        CONFIG_PNP_SUPERVISOR_SETTLE_MS always ends in -EAGAIN, which
 *        K_NO_WAIT gives at once; K_FOREVER waits until the button has
 *        settled, however long that takes.
 *
 * @retval -EPERM Called from an interrupt, or from the system work queue,
 *         which delivers the button's events.
 * @retval -ENODEV The chosen button is not ready, or it could not be resumed
 *         at start-up.
 * @retval -EAGAIN The button was not seen released and settled within
 *         @p release, with its line read released at the end where the port
 *         samples it; a time in which the processor was held does not count.
 * @retval -ENOTSUP The SoC has no restart.
 * @retval -EIO The boot ROM did not reset the chip.
 *
 * The call does not return when the restart succeeds.
 */
int pnp_supervisor_restart(k_timeout_t release);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_SUPERVISOR_H_ */
