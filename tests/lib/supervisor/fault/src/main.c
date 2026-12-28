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
 *
 * With the test's button and watchdog, which an overlay gives, the test's sample step plays a
 * script of levels of the line and counts its calls, its delay counts the time asked for, and its
 * step that takes the device off the bus notes whether a sample or a restart step came before it.
 * A line of counts follows the halt's line: the samples, the feeds and the time waited from the
 * handler's first step on, since the watchdog's feeder may have fed before the fault. In the loop
 * guard, which never reaches the halt, the sample step prints the counts a fixed number of calls
 * after its script has run out, which also shows that the loop went on.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* The kernel's private headers declare the halt that the test replaces. */
#include <kernel_internal.h>

#include <plugnpwn/supervisor.h>

#include "devices.h"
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

#if DT_HAS_CHOSEN(plugnpwn_button)

/* The release run at the default settle time: a sample every 5 ms across 50 ms, and one more. */
BUILD_ASSERT(CONFIG_PNP_SUPERVISOR_SETTLE_MS == 50, "The scripts expect a settle time of 50 ms");
#define RUN 11

/*
 * The samples that could not be taken, with no pressed sample between them, after which the
 * handler restarts, whether they come in a row or not.
 */
#define ROW 20

/* The released calls after the script; the sample step prints the counts at the next call. */
#define TAIL 4

/* One part of a script: a level of the line, given this many times in a row. */
struct part {
	int level;
	uint32_t count;
};

/* A release run short by one sample, then one sample that could not be taken. */
#define ALTERNATE(i, _) {0, RUN - 1}, {-EBUSY, 1}

static const struct part script[] = {
#if defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_RELEASED)
	{0, RUN},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_PRESSED)
	{1, 3},
	{0, RUN},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_RUN_PRESSED)
	{0, RUN - 1},
	{1, 1},
	{0, RUN},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_RUN_UNREADABLE)
	{0, RUN - 1},
	{-EBUSY, 1},
	{0, RUN},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_ROW_PRESSED)
	{-EBUSY, ROW - 1},
	{1, 1},
	{-EBUSY, ROW - 1},
	{0, RUN},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_ROW)
	{-EBUSY, ROW},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_ROW_RELEASED)
	{-EBUSY, ROW - 1},
	{0, 1},
	{-EBUSY, 1},
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_ALTERNATING)
	LISTIFY(ROW, ALTERNATE, (,)),
#elif defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_MIXED)
	{1, 2},
	{0, 3},
	{-EBUSY, 2},
	{1, 1},
#else
	/* No level. */
	{0, 0},
#endif
};

/*
 * Counted from the handler's first step on: the bus step, which comes first, takes the count of
 * feeds then.
 */
static uint32_t samples;
static uint32_t feeds_before;
static uint32_t waited_us;

/* The calls of the step that takes the device off the bus, and whether one came late. */
static uint32_t bus_leaves;
static bool bus_late;

static void print_counts(const char *where)
{
	printk("counts %s: samples %u, feeds %u, waited %u us, restart steps %u, bus steps %u, "
	       "bus first %s\n",
	       where, samples, fake_wdt.feeds - feeds_before, waited_us, restart_steps, bus_leaves,
	       ((bus_leaves > 0U) && !bus_late) ? "yes" : "no");
}

/* The level at call @p n, counted from 0, and whether the calls have run past the script. */
static int script_level(uint32_t n, bool *ended)
{
	uint32_t first = 0U;

	ARRAY_FOR_EACH_PTR(script, part) {
		if ((part->count != 0U) && (n < (first + part->count))) {
			*ended = false;
			return part->level;
		}
		first += part->count;
	}

	*ended = (n >= (first + TAIL));

	return 0;
}

int pnp_supervisor_arch_button_sample(void)
{
	bool ended;
	int level = script_level(samples, &ended);

	samples++;

	/* udf is an Arm instruction: the option exists only on Cortex-M. */
#if defined(CONFIG_TEST_SUPERVISOR_FAULT_SCRIPT_SECOND_ENTRY)
	/* An undefined instruction raises a processor fault inside the handler. */
	if (samples == 1U) {
		__asm__ volatile("udf #0");
	}
#endif

	if (ended) {
		/* The handler went on sampling past the script: the loop guard's halt. */
		print_counts("in the loop");

		(void)irq_lock();
		for (;;) {
		}
	}

	return level;
}

void pnp_supervisor_arch_delay(uint32_t us)
{
	waited_us += us;
}

void pnp_supervisor_arch_bus_leave(void)
{
	bus_leaves++;
	bus_late = bus_late || (samples > 0U) || (restart_steps > 0U);
	if (bus_leaves == 1U) {
		feeds_before = fake_wdt.feeds;
	}
}

#endif /* DT_HAS_CHOSEN(plugnpwn_button) */

FUNC_NORETURN void arch_system_halt(unsigned int reason)
{
	printk("halt: reason %u, restart steps %u\n", reason, restart_steps);
	/* print_counts() exists only with a chosen button. */
#if DT_HAS_CHOSEN(plugnpwn_button)
	print_counts("at the halt");
#endif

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
