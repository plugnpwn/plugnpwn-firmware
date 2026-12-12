/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The SoC's port reads the reset records once, before any driver starts, and one ordered table
 * maps them to the cause of the start.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <plugnpwn/supervisor.h>

#include "supervisor_arch.h"

LOG_MODULE_REGISTER(pnp_supervisor, CONFIG_PNP_SUPERVISOR_LOG_LEVEL);

/* A debugger's resets: a reset request from the Arm debugger, a rescue reset, the RISC-V one. */
#define CHIP_RESET_DEBUG                                                                           \
	(PNP_START_CHIP_RESET_DP_RESET_REQ | PNP_START_CHIP_RESET_RESCUE |                         \
	 PNP_START_CHIP_RESET_HZD_SYS_RESET_REQ)

/* The resets that come with power: power-on, brown-out and the RUN pin. */
#define CHIP_RESET_POWER                                                                           \
	(PNP_START_CHIP_RESET_POR | PNP_START_CHIP_RESET_BOR | PNP_START_CHIP_RESET_RUN_LOW)

/* One row of the table: a test of the records and the cause that it gives. */
struct start_row {
	bool (*matches)(const struct pnp_start_records *records);
	enum pnp_start_cause cause;
};

static bool after_update(const struct pnp_start_records *records)
{
	return records->boot_type == PNP_START_BOOT_TYPE_FLASH_UPDATE;
}

static bool after_restart(const struct pnp_start_records *records)
{
	return records->scratch0 == PNP_START_RESTART_MARKER;
}

static bool after_debug_reset(const struct pnp_start_records *records)
{
	return (records->chip_reset & CHIP_RESET_DEBUG) != 0U;
}

static bool after_watchdog_reset(const struct pnp_start_records *records)
{
	return records->watchdog_reason != 0U;
}

static bool after_power_on(const struct pnp_start_records *records)
{
	/*
	 * The power manager keeps its last record across a soft reset; only a hard reset also
	 * clears the run marker.
	 */
	return ((records->chip_reset & CHIP_RESET_POWER) != 0U) &&
	       (records->scratch1 != PNP_START_RAN_MARKER);
}

/*
 * The first row that matches gives the cause. A restart or an update resets the chip through
 * the watchdog, so their rows come before the watchdog's.
 */
static const struct start_row start_table[] = {
	{after_update, PNP_START_CAUSE_UPDATE},
	{after_restart, PNP_START_CAUSE_RESTART},
	{after_debug_reset, PNP_START_CAUSE_DEBUG},
	{after_watchdog_reset, PNP_START_CAUSE_WATCHDOG},
	{after_power_on, PNP_START_CAUSE_POWER},
};

static const char *const cause_names[] = {
	[PNP_START_CAUSE_OTHER] = "other",       [PNP_START_CAUSE_UPDATE] = "update",
	[PNP_START_CAUSE_RESTART] = "restart",   [PNP_START_CAUSE_DEBUG] = "debug",
	[PNP_START_CAUSE_WATCHDOG] = "watchdog", [PNP_START_CAUSE_POWER] = "power",
};

static struct pnp_start_records start_records;
static bool start_records_found;
static enum pnp_start_cause start_cause = PNP_START_CAUSE_OTHER;

enum pnp_start_cause pnp_supervisor_classify(const struct pnp_start_records *records)
{
	CHECKIF(records == NULL) {
		return PNP_START_CAUSE_OTHER;
	}

	ARRAY_FOR_EACH_PTR(start_table, row) {
		if (row->matches(records)) {
			return row->cause;
		}
	}

	return PNP_START_CAUSE_OTHER;
}

enum pnp_start_cause pnp_supervisor_start_cause(void)
{
	return start_cause;
}

const struct pnp_start_records *pnp_supervisor_start_records(void)
{
	return start_records_found ? &start_records : NULL;
}

/* A SoC without a port has no records. */
__weak int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	ARG_UNUSED(records);

	return -ENOTSUP;
}

static int supervisor_capture(void)
{
	if (pnp_supervisor_arch_capture(&start_records) == 0) {
		start_records_found = true;
		start_cause = pnp_supervisor_classify(&start_records);
	}

	return 0;
}

/* Before every device: no device may use the first level of initialisation. */
SYS_INIT(supervisor_capture, EARLY, 0);

static int supervisor_start(void)
{
	LOG_INF("Start cause: %s", cause_names[start_cause]);
	if (start_records_found) {
		LOG_DBG("CHIP_RESET 0x%08x REASON 0x%08x boot type %d SCRATCH 0x%08x 0x%08x",
			start_records.chip_reset, start_records.watchdog_reason,
			start_records.boot_type, start_records.scratch0, start_records.scratch1);
	}

	return 0;
}

/* After every device, and before the static threads start. */
SYS_INIT(supervisor_start, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
