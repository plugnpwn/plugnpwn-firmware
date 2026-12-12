/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/* Prints the cause of the start and the reset records. */

#include <zephyr/sys/printk.h>

#include <plugnpwn/supervisor.h>

int main(void)
{
	const struct pnp_start_records *records = pnp_supervisor_start_records();
	enum pnp_start_cause cause = pnp_supervisor_start_cause();

	printk("supervisor: cause %d\n", (int)cause);
	if (records != NULL) {
		printk("supervisor: CHIP_RESET 0x%08x REASON 0x%08x boot type %d SCRATCH0 0x%08x "
		       "SCRATCH1 0x%08x\n",
		       records->chip_reset, records->watchdog_reason, records->boot_type,
		       records->scratch0, records->scratch1);
	}

	return 0;
}
