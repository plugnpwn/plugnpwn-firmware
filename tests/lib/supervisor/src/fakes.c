/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's stand-ins for the library's SoC steps: the capture of the reset records, the
 * restart, the sample of the button's line, the delay and the step that takes the device off the
 * bus. Each records what reached it.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/supervisor.h>

#include "fakes.h"
#include "supervisor_arch.h"

/* A line that no device of the emulated SoC's devicetree uses. */
#define FAKE_IRQ 21

struct fake_reboot fake_reboot;
struct fake_capture fake_capture;
/* No script: a SoC without a direct sample. */
struct fake_sample fake_sample = {.after = -ENOTSUP};
struct fake_port fake_port;
volatile uint32_t fake_irq_runs;

static void fake_isr(const void *arg)
{
	ARG_UNUSED(arg);

	fake_irq_runs++;
}

static int fake_irq_init(void)
{
	IRQ_CONNECT(FAKE_IRQ, 0, fake_isr, NULL, 0);
	irq_enable(FAKE_IRQ);

	return 0;
}

SYS_INIT(fake_irq_init, APPLICATION, 0);

/* Whether the caller runs with interrupts locked. */
static bool fake_irqs_locked(void)
{
	unsigned int key = irq_lock();
	bool locked = !arch_irq_unlocked(key);

	irq_unlock(key);

	return locked;
}

int pnp_supervisor_arch_reboot(uint32_t marker)
{
	fake_reboot.calls++;
	fake_reboot.at_ms = k_uptime_get();
	fake_reboot.marker = marker;
	fake_reboot.locked = fake_irqs_locked();
	fake_reboot.irq_runs = fake_irq_runs;

	return FAKE_REBOOT_RESULT;
}

void fake_sample_play(const int *script, size_t count, int after)
{
	fake_sample = (struct fake_sample){
		.script = script,
		.count = count,
		.after = after,
	};
}

int pnp_supervisor_arch_button_sample(void)
{
	int level = fake_sample.after;

	if (fake_sample.calls < fake_sample.count) {
		level = fake_sample.script[fake_sample.calls];
	}
	if (fake_sample.calls < FAKE_SAMPLE_TIMES) {
		fake_sample.at_ms[fake_sample.calls] = k_uptime_get();
	}
	fake_sample.calls++;
	fake_sample.locked = fake_irqs_locked();
	fake_sample.irq_runs = fake_irq_runs;

	/* Runs as soon as the caller unlocks interrupts. */
	k_irq_set_pending(FAKE_IRQ);

	return level;
}

void pnp_supervisor_arch_delay(uint32_t us)
{
	ARG_UNUSED(us);

	fake_port.delays++;
}

void pnp_supervisor_arch_bus_leave(void)
{
	fake_port.bus_leaves++;
}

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
	fake_capture.wdt_inits = fake_wdt.inits;
	*records = fake_records;

	return 0;
}
#endif
