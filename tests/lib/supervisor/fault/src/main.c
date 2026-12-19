/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Raises a fatal error in the main thread for the library's handler, which never returns. The
 * test's restart step prints the marker that it gets and returns, as a restart that failed, so
 * that the console shows what the handler does after the step. The test's halt, which the handler
 * reaches through k_fatal_halt(), prints the reason and the number of restart steps before it, so
 * that the console also shows that the handler halted, and a step that should not have come.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/toolchain.h>

/* The kernel's private headers declare the halt that the test replaces. */
#include <kernel_internal.h>

#include <plugnpwn/supervisor.h>

#include "supervisor_arch.h"

/* Counted and read only in the handler's context, with interrupts locked. */
static uint32_t restart_steps;

#if defined(CONFIG_TEST_SUPERVISOR_FAULT_CAPTURE)
/* The records of a start that followed a restart by the handler. */
int pnp_supervisor_arch_capture(struct pnp_start_records *records)
{
	*records = (struct pnp_start_records){
		.scratch0 = PNP_START_FAULT_MARKER,
		.scratch1 = PNP_START_RAN_MARKER,
	};

	return 0;
}
#endif

int pnp_supervisor_arch_reboot(uint32_t marker)
{
	restart_steps++;
	printk("restart step: marker 0x%08x\n", marker);

	return -ECANCELED;
}

FUNC_NORETURN void arch_system_halt(unsigned int reason)
{
	printk("halt: reason %u, restart steps %u\n", reason, restart_steps);

	/* Then as the kernel's own halt: nothing runs again. */
	(void)irq_lock();
	for (;;) {
	}
}

int main(void)
{
	/* udf is an Arm instruction: the option exists only on Cortex-M. */
#if defined(CONFIG_TEST_SUPERVISOR_FAULT_CPU)
	/* An undefined instruction, as the kernel's own fatal tests raise a processor fault. */
	__asm__ volatile("udf #0");
#else
	k_panic();
#endif

	return 0;
}
