/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The sample of the BOOTSEL button on the RP2350. With the pad's output disabled, the line is
 * high through the pad's pull-up while the button is released, and low while it is pressed. The
 * core fetches code through the same chip select, so the sample runs from RAM with interrupts
 * locked, calls nothing, and touches only the IO, timer and SIO registers, which are out of reset
 * once the clock driver has started.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/devicetree.h>
#include <zephyr/irq.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <hardware/regs/addressmap.h>
#include <hardware/regs/io_qspi.h>
#include <hardware/regs/pads_qspi.h>
#include <hardware/regs/sio.h>
#include <hardware/regs/timer.h>

#include "input_rpi_pico_bootsel.h"

/* Code on another core could fetch from flash while a sample holds the chip select */
BUILD_ASSERT(!IS_ENABLED(CONFIG_SMP), "The BOOTSEL button cannot be sampled with SMP");

/* irq_lock() leaves zero-latency interrupts enabled, and their handlers run from flash */
BUILD_ASSERT(!IS_ENABLED(CONFIG_ZERO_LATENCY_IRQS),
	     "The BOOTSEL button cannot be sampled with zero-latency interrupts");

/* Instrumentation adds calls into flash wherever the sample's inline helpers expand */
BUILD_ASSERT(!IS_ENABLED(CONFIG_INSTRUMENTATION),
	     "The BOOTSEL button cannot be sampled with instrumentation");

/*
 * TIMERAWL counts microseconds only once the clock driver has taken TIMER0 out of reset and
 * started its tick generator. The option that skips this exists only with the clock driver, so
 * the driver itself is asserted as well.
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_CLOCK_CONTROL_RPI_PICO) &&
		     !IS_ENABLED(CONFIG_RPI_PICO_SKIP_CLOCK_INIT),
	     "The BOOTSEL button needs the clock driver to take TIMER0 out of reset and start its "
	     "ticks");

/*
 * The guard and the settle wait read TIMER0 in microseconds. The clock driver gives each tick
 * generator, which counts cycles of the reference clock, the crystal's frequency in whole
 * megahertz as the cycles of a tick, so a tick lasts a microsecond only while the reference
 * clock runs from the crystal, undivided, and the crystal runs at a whole number of megahertz.
 */
#define CLK_REF_NODE DT_NODELABEL(clk_ref)
#define XOSC_NODE    DT_NODELABEL(xosc)
#define CLK_REF_IS_XOSC                                                                            \
	(DT_SAME_NODE(DT_CLOCKS_CTLR_BY_IDX(CLK_REF_NODE, 0), XOSC_NODE) &&                        \
	 (DT_PROP(CLK_REF_NODE, clock_frequency) == DT_PROP(XOSC_NODE, clock_frequency)))

BUILD_ASSERT(CLK_REF_IS_XOSC && ((DT_PROP(XOSC_NODE, clock_frequency) % 1000000U) == 0U),
	     "The BOOTSEL button needs the reference clock to run from the crystal, undivided, at "
	     "a whole number of megahertz");

/* There is one chip-select pad: a second node would sample the same button and report it twice */
BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(raspberrypi_pico_bootsel) == 1,
	     "The BOOTSEL button takes one enabled node only");

#define SS_STATUS (IO_QSPI_BASE + IO_QSPI_GPIO_QSPI_SS_STATUS_OFFSET)
#define SS_CTRL   (IO_QSPI_BASE + IO_QSPI_GPIO_QSPI_SS_CTRL_OFFSET)
#define SS_PAD    (PADS_QSPI_BASE + PADS_QSPI_GPIO_QSPI_SS_OFFSET)
#define HI_IN     (SIO_BASE + SIO_GPIO_HI_IN_OFFSET)
#define TIMERAWL  (TIMER0_BASE + TIMER_TIMERAWL_OFFSET)

#define SS_CTRL_OE_DISABLE                                                                         \
	(IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_VALUE_DISABLE << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB)

#define SS_PAD_MASK                                                                                \
	(PADS_QSPI_GPIO_QSPI_SS_ISO_BITS | PADS_QSPI_GPIO_QSPI_SS_IE_BITS |                        \
	 PADS_QSPI_GPIO_QSPI_SS_PUE_BITS | PADS_QSPI_GPIO_QSPI_SS_PDE_BITS)
#define SS_PAD_BUTTON (PADS_QSPI_GPIO_QSPI_SS_IE_BITS | PADS_QSPI_GPIO_QSPI_SS_PUE_BITS)

/*
 * Waits, in microseconds of TIMERAWL. The guard wants the chip select idle on every read while
 * the timer advances by 2, more than 1 us, and gives up once it has advanced by more than 10.
 * The memory interface keeps the chip select active through its cooldown and drives it high when
 * idle, so the guard before the release, not the settle wait, covers the cooldown and the rise of
 * a released line through the pull-up: such a line is high already. The settle wait lasts until
 * the timer has advanced by more than 8 and covers the fall of a pressed line.
 */
#define GUARD_IDLE_US  2U
#define GUARD_LIMIT_US 10U
#define SETTLE_US      8U

/*
 * Iteration counts that alone last each wait at the core's clock, one cycle or more per pass, for
 * when the timer does not count: a counter on it was stopped, or a debugger holds a core halted.
 * The guard's idle period then ends after GUARD_IDLE_READS idle reads in a row, at least 2 us, so
 * that the button is still read, and the caps bound the guard and the settle wait. A paused timer
 * makes a sample longer, never shorter.
 */
#define CLK_SYS_MHZ      (DT_PROP(DT_NODELABEL(clk_sys), clock_frequency) / 1000000U)
#define GUARD_IDLE_READS (2U * CLK_SYS_MHZ)
#define GUARD_CAP        (11U * CLK_SYS_MHZ)
#define SETTLE_CAP       (9U * CLK_SYS_MHZ)

__ramfunc __no_instrumentation__ FUNC_NO_STACK_PROTECTOR int rpi_pico_bootsel_sample(void)
{
	unsigned int key;
	uint32_t start;
	uint32_t idle_start;
	uint32_t now;
	uint32_t ctrl;
	uint32_t in;
	uint32_t n;
	uint32_t idle_reads = 0U;
	bool idle = false;
	bool waited = false;
	int sample = 0;

	key = irq_lock();

	/*
	 * A flash access issued just before the call may still hold the chip select, and between
	 * two accesses that are not chained it is released only briefly: take the pad once it has
	 * stayed idle, and leave it alone when it does not.
	 */
	start = sys_read32(TIMERAWL);
	idle_start = start;
	for (n = 0U; n < GUARD_CAP; n++) {
		bool busy =
			(sys_read32(SS_STATUS) & IO_QSPI_GPIO_QSPI_SS_STATUS_OUTTOPAD_BITS) == 0U;

		now = sys_read32(TIMERAWL);
		/* The bound comes first: a read past it does not count, even an idle one */
		if ((now - start) > GUARD_LIMIT_US) {
			break;
		}

		if (busy) {
			/* The chip select is in use: the idle time and the count start again */
			idle_start = now;
			idle_reads = 0U;
			waited = true;
		} else {
			idle_reads++;
		}

		/* The count of idle reads ends the period when the timer does not move */
		if (((now - idle_start) >= GUARD_IDLE_US) || (idle_reads >= GUARD_IDLE_READS)) {
			idle = true;
			break;
		}
	}

	if (!idle) {
		irq_unlock(key);
		return -EBUSY;
	}

	ctrl = sys_read32(SS_CTRL);
	sys_write32((ctrl & ~IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS) | SS_CTRL_OE_DISABLE, SS_CTRL);
	barrier_dsync_fence_full();

	/* Above SETTLE_US means more than SETTLE_US, whatever the phase of the first read */
	start = sys_read32(TIMERAWL);
	for (n = 0U; n < SETTLE_CAP; n++) {
		if ((sys_read32(TIMERAWL) - start) > SETTLE_US) {
			break;
		}
	}

	/* The SIO input follows the pad whichever function drives it */
	in = sys_read32(HI_IN) & SIO_GPIO_HI_IN_QSPI_CSN_BITS;

	/* Hand the pad back; the read makes sure the write is done before flash is used again */
	sys_write32(ctrl, SS_CTRL);
	(void)sys_read32(SS_CTRL);
	barrier_dsync_fence_full();

	irq_unlock(key);

	if (in != 0U) {
		sample |= RPI_PICO_BOOTSEL_SAMPLE_HIGH;
	}

	if (waited) {
		sample |= RPI_PICO_BOOTSEL_SAMPLE_WAITED;
	}

	return sample;
}

int rpi_pico_bootsel_pad_check(void)
{
	uint32_t pad = sys_read32(SS_PAD);

	if ((pad & SS_PAD_MASK) != SS_PAD_BUTTON) {
		return -EIO;
	}

	/*
	 * With the button held, the pad drives the chip select high against the button's series
	 * resistor: 1 kilohm on the Raspberry Pi Pico 2, about 3.3 mA at 3.3 V. The pad's high
	 * level is specified only at the drive current selected, so the lowest drive strength,
	 * 2 mA, is refused.
	 */
	if (FIELD_GET(PADS_QSPI_GPIO_QSPI_SS_DRIVE_BITS, pad) ==
	    PADS_QSPI_GPIO_QSPI_SS_DRIVE_VALUE_2MA) {
		return -EIO;
	}

	return 0;
}
