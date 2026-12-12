/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's stand-in for the library's SoC step, the capture of the reset records. It records
 * what reached it.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#include <plugnpwn/supervisor.h>

#include "fakes.h"
#include "supervisor_arch.h"

struct fake_capture fake_capture;

#if defined(CONFIG_TEST_SUPERVISOR_CAPTURE)
/* A watchdog timeout after the firmware ran: a power-on bit beside REASON does not count. */
const struct pnp_start_records fake_records = {
	.chip_reset = PNP_START_CHIP_RESET_POR,
	.watchdog_reason = 1U,
	.boot_type = 0,
	.scratch0 = 0U,
	.scratch1 = PNP_START_RAN_MARKER,
};

int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	fake_capture.calls++;
	fake_capture.pre_kernel = k_is_pre_kernel();
	*records = fake_records;

	return 0;
}
#endif
