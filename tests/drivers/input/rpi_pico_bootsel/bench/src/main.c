/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Bench for the BOOTSEL button driver on a board. While the driver polls the button, one thread
 * reads a constant table in flash, larger than the flash cache, and checks its CRC after each
 * pass, so that the cache keeps refilling from flash; a second thread takes a sample itself
 * every millisecond, times it with the core's cycle counter, and counts how the sample went and
 * the level it read. A flash fetch that a sample disturbed shows as a CRC failure, or stops the
 * run. The chip-select pad's control register is printed at the start, each event of the button
 * with its uptime, the counts once a second with the shortest and the longest sample of that
 * second, and the verdict at the end of the run, with the stack that each of the two threads
 * left unused.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <cmsis_core.h>
#include <hardware/regs/addressmap.h>
#include <hardware/regs/pads_qspi.h>

#include "input_rpi_pico_bootsel.h"

#define BUTTON_NODE DT_NODELABEL(bootsel_button)

#define DURATION_SEC ((uint32_t)CONFIG_TEST_RPI_PICO_BOOTSEL_BENCH_DURATION_SEC)

/*
 * The sampler preempts the rest of the bench, so that it keeps its period while main prints;
 * the input thread runs next, at the priority that prj.conf sets. The reader takes the core
 * whenever nothing else runs.
 */
#define SAMPLER_PRIORITY K_PRIO_PREEMPT(1)
#define MAIN_PRIORITY    K_PRIO_PREEMPT(2)
#define READER_PRIORITY  K_LOWEST_APPLICATION_THREAD_PRIO

BUILD_ASSERT(CONFIG_INPUT_THREAD_PRIORITY > MAIN_PRIORITY,
	     "the input thread must run below main and the sampler");
BUILD_ASSERT(CONFIG_INPUT_THREAD_PRIORITY < READER_PRIORITY,
	     "the input thread must run above the reader");

/*
 * The reader's and the sampler's stacks. 1024 bytes until the first run on a board: its verdict
 * line gives the stack that each thread left unused, and the size follows from those figures.
 */
#define STACK_SIZE 1024

/* How long a thread has to stop at the end of the run */
#define STOP_TIMEOUT K_SECONDS(1)

/* A word of the table: distinct at each index, with every bit changing along the table */
#define TABLE_WORD(i, block) ((((block) * 1024U) + (i)) * 0x9E3779B1U)
#define TABLE_BLOCK(block)   LISTIFY(1024, TABLE_WORD, (,), block)

/* 64 KiB of constants, which stay in flash */
static const uint32_t table[] = {
	TABLE_BLOCK(0),  TABLE_BLOCK(1),  TABLE_BLOCK(2),  TABLE_BLOCK(3),
	TABLE_BLOCK(4),  TABLE_BLOCK(5),  TABLE_BLOCK(6),  TABLE_BLOCK(7),
	TABLE_BLOCK(8),  TABLE_BLOCK(9),  TABLE_BLOCK(10), TABLE_BLOCK(11),
	TABLE_BLOCK(12), TABLE_BLOCK(13), TABLE_BLOCK(14), TABLE_BLOCK(15),
};

/* With the table several times larger than the flash cache, every pass refills the cache */
BUILD_ASSERT(sizeof(table) >= (4U * (XIP_SRAM_END - XIP_SRAM_BASE)),
	     "the table must be at least four times the flash cache");

/* The pad's control register, which the driver checks at init */
#define SS_PAD (PADS_QSPI_BASE + PADS_QSPI_GPIO_QSPI_SS_OFFSET)

struct counts {
	uint32_t events;
	uint32_t crc_ok;
	uint32_t crc_bad;
	/* Samples whose guard found the chip select idle at once, or after a wait */
	uint32_t at_once;
	uint32_t waited;
	/* Samples skipped because the chip select stayed busy */
	uint32_t busy;
	/* Samples taken that read the line high, the button released, or low, the button pressed */
	uint32_t high;
	uint32_t low;
	/* The shortest and longest call of the sample in core cycles, skipped samples included */
	uint32_t cycles_min;
	uint32_t cycles_max;
};

static atomic_t events;
static atomic_t crc_ok;
static atomic_t crc_bad;
static atomic_t at_once;
static atomic_t waited;
static atomic_t busy;
static atomic_t high;
static atomic_t low;
static atomic_t done;

/* The shortest and the longest call since main last took them: UINT32_MAX and 0 before a call */
static struct k_spinlock cycles_lock;
static uint32_t cycles_min = UINT32_MAX;
static uint32_t cycles_max;

/* The table's CRC at the start of the run */
static uint32_t crc_start;

/* One line at a time on the console, from main and from the input thread */
static K_MUTEX_DEFINE(print_lock);

static K_THREAD_STACK_DEFINE(reader_stack, STACK_SIZE);
static K_THREAD_STACK_DEFINE(sampler_stack, STACK_SIZE);
static struct k_thread reader_thread;
static struct k_thread sampler_thread;

static void on_button(struct input_event *evt, void *user_data)
{
	uint32_t now = k_uptime_get_32();

	ARG_UNUSED(user_data);

	(void)atomic_inc(&events);

	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("bench: event at %u ms: type %u code %u value %d (%s)\n", now, evt->type, evt->code,
	       evt->value, (evt->value != 0) ? "pressed" : "released");
	(void)k_mutex_unlock(&print_lock);
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(BUTTON_NODE), on_button, NULL);

static void reader(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (atomic_get(&done) == 0) {
		if (crc32_ieee((const uint8_t *)table, sizeof(table)) == crc_start) {
			(void)atomic_inc(&crc_ok);
		} else {
			(void)atomic_inc(&crc_bad);
		}
	}
}

/*
 * Start the core's cycle counter, which counts on while TIMER0 is paused and does not depend on
 * the system timer. Returns false if the core has none.
 */
static bool cycle_counter_start(void)
{
	DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0U;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

	return (DWT->CTRL & DWT_CTRL_NOCYCCNT_Msk) == 0U;
}

static void cycles_add(uint32_t cycles)
{
	k_spinlock_key_t key = k_spin_lock(&cycles_lock);

	cycles_min = MIN(cycles_min, cycles);
	cycles_max = MAX(cycles_max, cycles);
	k_spin_unlock(&cycles_lock, key);
}

static void sampler(void *p1, void *p2, void *p3)
{
	struct k_timer period;
	unsigned int key;
	uint32_t begin;
	uint32_t cycles;
	int sample;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_timer_init(&period, NULL, NULL);
	k_timer_start(&period, K_MSEC(1), K_MSEC(1));

	while (atomic_get(&done) == 0) {
		(void)k_timer_status_sync(&period);

		/* Locked, so that a handler that the sample held off runs after the count */
		key = irq_lock();
		begin = DWT->CYCCNT;
		sample = rpi_pico_bootsel_sample();
		cycles = DWT->CYCCNT - begin;
		irq_unlock(key);

		cycles_add(cycles);

		/* The window's only error is -EBUSY */
		if (sample < 0) {
			(void)atomic_inc(&busy);
			continue;
		}

		if ((sample & RPI_PICO_BOOTSEL_SAMPLE_WAITED) != 0) {
			(void)atomic_inc(&waited);
		} else {
			(void)atomic_inc(&at_once);
		}

		if ((sample & RPI_PICO_BOOTSEL_SAMPLE_HIGH) != 0) {
			(void)atomic_inc(&high);
		} else {
			(void)atomic_inc(&low);
		}
	}

	k_timer_stop(&period);
}

/* The counts since the start, and the shortest and longest call since the last time */
static void counts_get(struct counts *c)
{
	k_spinlock_key_t key;

	c->events = (uint32_t)atomic_get(&events);
	c->crc_ok = (uint32_t)atomic_get(&crc_ok);
	c->crc_bad = (uint32_t)atomic_get(&crc_bad);
	c->at_once = (uint32_t)atomic_get(&at_once);
	c->waited = (uint32_t)atomic_get(&waited);
	c->busy = (uint32_t)atomic_get(&busy);
	c->high = (uint32_t)atomic_get(&high);
	c->low = (uint32_t)atomic_get(&low);

	key = k_spin_lock(&cycles_lock);
	c->cycles_min = cycles_min;
	c->cycles_max = cycles_max;
	cycles_min = UINT32_MAX;
	cycles_max = 0U;
	k_spin_unlock(&cycles_lock, key);
}

static void counts_print(const char *head, uint32_t seconds, const struct counts *c,
			 const char *tail)
{
	/* Without a call, the shortest is printed as 0, like the longest */
	uint32_t shortest = (c->cycles_min <= c->cycles_max) ? c->cycles_min : 0U;

	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("bench: %s%u s: events %u, crc ok %u bad %u, "
	       "samples at once %u waited %u busy %u, high %u low %u, cycles min %u max %u%s\n",
	       head, seconds, c->events, c->crc_ok, c->crc_bad, c->at_once, c->waited, c->busy,
	       c->high, c->low, shortest, c->cycles_max, tail);
	(void)k_mutex_unlock(&print_lock);
}

/* The stack bytes that a thread never used, or the error that kept them from being counted */
static int stack_unused(const struct k_thread *thread)
{
	size_t unused;
	int ret;

	ret = k_thread_stack_space_get(thread, &unused);

	return (ret == 0) ? (int)unused : ret;
}

/* Print the failure unless the condition holds; return the number of failures, 0 or 1 */
static uint32_t expect(bool condition, const char *failure)
{
	if (condition) {
		return 0U;
	}

	(void)k_mutex_lock(&print_lock, K_FOREVER);
	printk("bench: %s\n", failure);
	(void)k_mutex_unlock(&print_lock);

	return 1U;
}

int main(void)
{
	const struct device *button = DEVICE_DT_GET(BUTTON_NODE);
	uintptr_t table_start = (uintptr_t)table;
	uintptr_t table_end = table_start + sizeof(table);
	bool ready = device_is_ready(button);
	bool counter = cycle_counter_start();
	bool sampler_stopped;
	bool reader_stopped;
	uint32_t failures = 0U;
	uint32_t run_min = UINT32_MAX;
	uint32_t run_max = 0U;
	struct counts c;
	char stacks[64];
	int64_t start;

	k_thread_priority_set(k_current_get(), MAIN_PRIORITY);

	crc_start = crc32_ieee((const uint8_t *)table, sizeof(table));

	printk("bench: %s %s, table of %u bytes at %p, crc 0x%08x, run of %u s\n", button->name,
	       ready ? "ready" : "not ready", (uint32_t)sizeof(table), (const void *)table,
	       crc_start, DURATION_SEC);
	printk("bench: chip-select pad control 0x%08x, cycle counter %s, core clock %u Hz\n",
	       sys_read32(SS_PAD), counter ? "on" : "absent", sys_clock_hw_cycles_per_sec());

	start = k_uptime_get();
	(void)k_thread_create(&reader_thread, reader_stack, K_THREAD_STACK_SIZEOF(reader_stack),
			      reader, NULL, NULL, NULL, READER_PRIORITY, 0, K_NO_WAIT);
	(void)k_thread_create(&sampler_thread, sampler_stack, K_THREAD_STACK_SIZEOF(sampler_stack),
			      sampler, NULL, NULL, NULL, SAMPLER_PRIORITY, 0, K_NO_WAIT);

	for (uint32_t s = 1U; s <= DURATION_SEC; s++) {
		(void)k_sleep(K_TIMEOUT_ABS_MS(start + ((int64_t)s * MSEC_PER_SEC)));
		counts_get(&c);
		run_min = MIN(run_min, c.cycles_min);
		run_max = MAX(run_max, c.cycles_max);
		counts_print("", s, &c, "");
	}

	atomic_set(&done, 1);
	sampler_stopped = k_thread_join(&sampler_thread, STOP_TIMEOUT) == 0;
	reader_stopped = k_thread_join(&reader_thread, STOP_TIMEOUT) == 0;
	counts_get(&c);

	/* The verdict gives the shortest and the longest call of the whole run */
	c.cycles_min = MIN(run_min, c.cycles_min);
	c.cycles_max = MAX(run_max, c.cycles_max);

	failures += expect(sampler_stopped, "the sampler did not stop");
	failures += expect(reader_stopped, "the reader did not stop");
	failures += expect(ready, "the button's device is not ready");
	failures += expect((table_start >= XIP_BASE) && (table_end <= XIP_SRAM_BASE),
			   "the table is not in flash");
	failures += expect(c.crc_bad == 0U, "the table read back wrong");
	failures += expect(c.crc_ok > 0U, "no pass over the table");
	failures += expect((c.at_once + c.waited) > 0U, "no sample taken");

	/*
	 * Over the whole run, as the stacks were filled when the threads were created. The buffer
	 * holds the longest text, so the length that snprintk() returns says nothing new.
	 */
	(void)snprintk(stacks, sizeof(stacks), ", unused stack: reader %d, sampler %d bytes",
		       stack_unused(&reader_thread), stack_unused(&sampler_thread));
	counts_print((failures == 0U) ? "PASS after " : "FAIL after ", DURATION_SEC, &c, stacks);

	return 0;
}
