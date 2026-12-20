/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The suspend probe. While the bus is suspended it puts the SoC into one of
 * three low-power states, or runs a plain wait and then the three in turn, and
 * brings the SoC back when the bus or a timer ends a state, so that the current
 * of each state can be read on the bench. It changes the clocks with the HAL's
 * functions and restores them with the clock control driver's own function:
 * Zephyr's power management offers this SoC no state between a wait for an
 * interrupt and one that resets the USB controller. Where the HAL has a
 * sequence of its own for entering the dormant state, the probe follows it, so
 * that the bench measures that state and not a variant of it.
 *
 * main() calls probe_start() once, and probe_run() at each suspend and after
 * every other event that leaves the bus suspended, an error of the stack for
 * one: the bus is still suspended, so the SoC goes back into the state. Both
 * run in main()'s thread. The USB stack's message callback calls probe_wake()
 * for every message, and the hold's alarm callback gives the same semaphore
 * from the timer's interrupt routine: either ends the wait of a state. The
 * semaphore is reset before every state, and after the wait the event queue
 * alone says whether the bus or the alarm ended the state.
 *
 * Interrupts are locked while the clocks move, so that no interrupt routine
 * runs between two steps of a switch, when a clock that it needs may be stopped
 * or at another rate. In dormant they stay locked from the first step to the
 * last: the USB controller's interrupt routine runs only after its clocks are
 * back. Nothing is printed between the enter line of a state and the end of
 * its restore, because the UART's rate follows the system clock.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control/clock_control_rpi_pico.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <cmsis_core.h>

/* pico-sdk includes */
#include <hardware/address_mapped.h>
#include <hardware/clocks.h>
#include <hardware/pll.h>
#include <hardware/resets.h>
#include <hardware/structs/io_qspi.h>
#include <hardware/structs/rosc.h>
#include <hardware/xosc.h>

#include "probe.h"

/* The hold option exists only with the steps: a single state has no hold. */
#define HOLD_MS                                                                                    \
	COND_CODE_1(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_STEPS,                                       \
		    (CONFIG_BRINGUP_USB_DEVICE_SUSPEND_HOLD_MS), (0))

/* The timer channel of the hold's alarm. */
#define ALARM_CHANNEL 0U

/*
 * When printk() returns, at most the UART's transmit FIFO, 32 characters, and
 * the character in the shifter are unsent: under 3 ms at 115200 baud.
 */
#define UART_DRAIN_US 5000U

BUILD_ASSERT(DT_PROP(DT_CHOSEN(zephyr_console), current_speed) >= 115200,
	     "UART_DRAIN_US drains the console at 115200 baud or more");

/* In every state but idle clk_sys runs from clk_ref, undivided. */
#define CLK_REF_HZ DT_PROP(DT_NODELABEL(clk_ref), clock_frequency)

/* The bits of clk_check: one for each condition of the start-up check that fails. */
#define CHECK_CLK_REF  BIT(0)
#define CHECK_CLK_SYS  BIT(1)
#define CHECK_CLK_PERI BIT(2)
#define CHECK_CLK_USB  BIT(3)
#define CHECK_CLK_ADC  BIT(4)
#define CHECK_ROSC     BIT(5)

enum probe_state {
	PROBE_IDLE,
	PROBE_XOSC,
	PROBE_GATED,
	PROBE_DORMANT,
};

/* What ended a state. */
enum probe_wake {
	WAKE_ALARM,
	WAKE_BUS,
	WAKE_LINES,
};

static const char *const state_names[] = {
	[PROBE_IDLE] = "idle",
	[PROBE_XOSC] = "xosc",
	[PROBE_GATED] = "gated",
	[PROBE_DORMANT] = "dormant",
};

static const char *const wake_names[] = {
	[WAKE_ALARM] = "alarm",
	[WAKE_BUS] = "bus",
	[WAKE_LINES] = "lines",
};

/* The states of the steps, in their order. */
static const enum probe_state steps[] = {PROBE_IDLE, PROBE_XOSC, PROBE_GATED, PROBE_DORMANT};

/* The state of a single value. */
static const enum probe_state single =
	IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_XOSC)
		? PROBE_XOSC
		: (IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_GATED) ? PROBE_GATED
								       : PROBE_DORMANT);

/* What the leave line of a state prints. */
struct leave_rec {
	enum probe_wake wake;
	uint32_t t_entered;
	uint32_t t_wake;
	uint32_t t_restored;
	uint32_t dp_status;
	uint32_t dm_status;
	int ret;
};

/* Given for every message of the USB stack and by the hold's alarm. */
static K_SEM_DEFINE(wake_sem, 0, 1);

/* The SoC's first timer: nothing else in the image uses it. */
static const struct device *const counter_dev = DEVICE_DT_GET(DT_NODELABEL(timer0));

static const struct device *const clocks_dev = DEVICE_DT_GET(DT_NODELABEL(clocks));

/* The clocks that run while the processor sleeps in gated. */
static clock_dest_bitset_t sleep_keep;

/* The hold in ticks of the timer; 0 without a hold. */
static uint32_t hold_ticks;

/* The start-up check passed, the timer runs, and no restore has failed since. */
static bool ready;

/*
 * The timer, in microseconds: the driver counts at 1 MHz. Differences of two
 * readings are taken modulo 2^32.
 */
static uint32_t now_us(void)
{
	uint32_t ticks;

	/* The driver's read cannot fail; 0 would mark a reading that it refused. */
	if (counter_get_value(counter_dev, &ticks) != 0) {
		ticks = 0U;
	}

	return ticks;
}

/* In the timer's interrupt routine: the hold is over. */
static void alarm_cb(const struct device *dev, uint8_t chan_id, uint32_t ticks, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);
	ARG_UNUSED(ticks);
	ARG_UNUSED(user_data);

	k_sem_give(&wake_sem);
}

/*
 * Sets the hold's alarm, relative to now. Returns false when it cannot be set:
 * the bus then ends the state, as it ends a single state.
 */
static bool alarm_start(void)
{
	const struct counter_alarm_cfg cfg = {
		.callback = alarm_cb,
		.ticks = hold_ticks,
		.user_data = NULL,
		.flags = 0U,
	};

	if (hold_ticks > counter_get_top_value(counter_dev)) {
		return false;
	}

	return counter_set_channel_alarm(counter_dev, ALARM_CHANNEL, &cfg) == 0;
}

/*
 * The registers say what runs. Every state moves or keeps the five clocks
 * checked here, and the restore moves clk_ref to the ring oscillator's
 * phase-shifted output and waits for it, so that output must run.
 */
static uint32_t clk_check_read(void)
{
	const uint32_t ref = clocks_hw->clk[clk_ref].ctrl;
	const uint32_t sys = clocks_hw->clk[clk_sys].ctrl;
	const uint32_t peri = clocks_hw->clk[clk_peri].ctrl;
	const uint32_t usb = clocks_hw->clk[clk_usb].ctrl;
	const uint32_t adc = clocks_hw->clk[clk_adc].ctrl;
	uint32_t check = 0U;

	if (FIELD_GET(CLOCKS_CLK_REF_CTRL_SRC_BITS, ref) !=
	    CLOCKS_CLK_REF_CTRL_SRC_VALUE_XOSC_CLKSRC) {
		check |= CHECK_CLK_REF;
	}

	if ((FIELD_GET(CLOCKS_CLK_SYS_CTRL_SRC_BITS, sys) !=
	     CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLKSRC_CLK_SYS_AUX) ||
	    (FIELD_GET(CLOCKS_CLK_SYS_CTRL_AUXSRC_BITS, sys) !=
	     CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS)) {
		check |= CHECK_CLK_SYS;
	}

	if (FIELD_GET(CLOCKS_CLK_PERI_CTRL_AUXSRC_BITS, peri) !=
	    CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS) {
		check |= CHECK_CLK_PERI;
	}

	if (FIELD_GET(CLOCKS_CLK_USB_CTRL_AUXSRC_BITS, usb) !=
	    CLOCKS_CLK_USB_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB) {
		check |= CHECK_CLK_USB;
	}

	if (FIELD_GET(CLOCKS_CLK_ADC_CTRL_AUXSRC_BITS, adc) !=
	    CLOCKS_CLK_ADC_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB) {
		check |= CHECK_CLK_ADC;
	}

	if (((rosc_hw->status & ROSC_STATUS_STABLE_BITS) == 0U) ||
	    ((rosc_hw->phase & ROSC_PHASE_ENABLE_BITS) == 0U)) {
		check |= CHECK_ROSC;
	}

	return check;
}

/* Moves clk_sys, and clk_peri with it, to the crystal through clk_ref. */
static void sys_to_xosc(void)
{
	/*
	 * Stopped whatever feeds them: the system PLL is never powered down under
	 * a clock that it feeds.
	 */
	clock_stop(clk_gpout0);
	clock_stop(clk_gpout1);
	clock_stop(clk_gpout2);
	clock_stop(clk_gpout3);
	clock_stop(clk_hstx);

	/*
	 * The function writes the auxiliary mux first, while the auxiliary path
	 * still clocks the system, so the auxiliary source is handed in as it is
	 * selected. It fails only for a rate above the source's, and the two are
	 * equal.
	 */
	(void)clock_configure(clk_sys, CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLK_REF,
			      CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS, CLK_REF_HZ,
			      CLK_REF_HZ);
}

/*
 * Makes the next sleep of the processor a deep one, in which only the clocks
 * of sleep_keep run; interrupts are locked.
 */
static void deep_sleep_arm(void)
{
	clock_gate_sleep_en(&sleep_keep);
	SCB->SCR |= SCB_SCR_SLEEPDEEP_Msk;
}

/* Makes a sleep a plain one again, with every clock on; interrupts are locked. */
static void deep_sleep_disarm(void)
{
	const clock_dest_bitset_t all_on = clock_dest_bitset_all();

	SCB->SCR &= ~SCB_SCR_SLEEPDEEP_Msk;
	clock_gate_sleep_en(&all_on);
}

/* Enters xosc or gated; interrupts are locked. */
static void enter_xosc(enum probe_state state)
{
	sys_to_xosc();
	pll_deinit(pll_sys);

	if (state == PROBE_GATED) {
		/*
		 * The idle thread's WFI is now the gated sleep. The timer's clocks run
		 * in it as well, also without an alarm: the time stamps go on.
		 */
		deep_sleep_arm();
	}
}

/*
 * The restore, the same after every state; interrupts are locked. Returns the
 * result of the clock driver's function.
 */
static int restore(bool usb_pll_down)
{
	int ret;

	/*
	 * A PLL that was powered down is reset first: its dividers are then not
	 * the wanted ones, so pll_init() in the driver's function starts it again
	 * whatever its lock bit reads. The USB PLL runs through xosc and gated, and
	 * pll_init() leaves it alone.
	 */
	reset_unreset_block_num_wait_blocking(PLL_RESET_NUM(pll_sys));
	if (usb_pll_down) {
		reset_unreset_block_num_wait_blocking(PLL_RESET_NUM(pll_usb));
	}

	ret = clock_control_rpi_pico_reconfigure(clocks_dev);

	/* The function enables the four clock outputs; the driver's start stops them after it. */
	clock_stop(clk_gpout0);
	clock_stop(clk_gpout1);
	clock_stop(clk_gpout2);
	clock_stop(clk_gpout3);

	return ret;
}

/*
 * The dormant state, with the restore. A level on the USB lines that is not
 * the idle one starts the crystal again; nothing else ends the state.
 */
static void dormant(struct leave_rec *rec)
{
	const unsigned int key = irq_lock();

	rec->t_entered = now_us();

	sys_to_xosc();
	clock_stop(clk_usb);
	clock_stop(clk_adc);
	pll_deinit(pll_sys);
	pll_deinit(pll_usb);

	/*
	 * The enable field alone: the same register holds the frequency range
	 * that the clock driver set. The value is shifted into the field, because
	 * an invalid code leaves the oscillator running. As in the HAL's own
	 * sequence, the crystal stops only once the oscillator has stopped and its
	 * stable bit has cleared.
	 */
	hw_write_masked(&rosc_hw->ctrl, ROSC_CTRL_ENABLE_VALUE_DISABLE << ROSC_CTRL_ENABLE_LSB,
			ROSC_CTRL_ENABLE_BITS);
	while ((rosc_hw->status & ROSC_STATUS_STABLE_BITS) != 0U) {
		;
	}

	/*
	 * The idle bus holds D+ high and D- low; resume signalling and a bus
	 * reset both take D+ low. Levels, not edges: a bus that left the idle
	 * state before the crystal stopped wakes the chip at once. The bank's
	 * block for the dormant wake: the processors' own blocks raise an
	 * interrupt instead.
	 */
	io_qspi_hw->dormant_wake_irq_ctrl.inte =
		IO_QSPI_DORMANT_WAKE_INTE_USBPHY_DP_LEVEL_LOW_BITS |
		IO_QSPI_DORMANT_WAKE_INTE_USBPHY_DM_LEVEL_HIGH_BITS;

	/*
	 * The HAL's own sequence gates the clocks for a deep sleep and sets the
	 * deep-sleep bit right before the crystal stops, and so does this one,
	 * so that the bench measures the same state. Interrupts are locked and no
	 * WFI follows, so neither write is expected to change what the state does.
	 */
	deep_sleep_arm();

	xosc_dormant();

	rec->t_wake = now_us();
	rec->dp_status = io_qspi_hw->usbphy_dp_status;
	rec->dm_status = io_qspi_hw->usbphy_dm_status;

	io_qspi_hw->dormant_wake_irq_ctrl.inte = 0U;
	deep_sleep_disarm();

	/* The restore moves clk_ref to the ring oscillator and waits for it. */
	hw_write_masked(&rosc_hw->ctrl, ROSC_CTRL_ENABLE_VALUE_ENABLE << ROSC_CTRL_ENABLE_LSB,
			ROSC_CTRL_ENABLE_BITS);
	while ((rosc_hw->status & ROSC_STATUS_STABLE_BITS) == 0U) {
		;
	}

	rec->ret = restore(true);
	rec->t_restored = now_us();

	irq_unlock(key);
}

/*
 * Runs one state, in the order that every state follows, and prints its two
 * lines. Returns true when the next step may follow: the hold's alarm ended
 * the state and the clocks are back.
 */
static bool run_state(enum probe_state state, struct k_msgq *events)
{
	struct leave_rec rec = {.wake = WAKE_LINES};
	bool alarm_set = false;
	unsigned int key;

	/* A message that comes after the reset leaves the semaphore given. */
	k_sem_reset(&wake_sem);
	if (k_msgq_num_used_get(events) != 0U) {
		/* The bus has moved on: no state, and no line. */
		return false;
	}

	printk("usb_device: probe=%s enter t_us=%u dp_status=0x%08x dm_status=0x%08x\n",
	       state_names[state], now_us(), io_qspi_hw->usbphy_dp_status,
	       io_qspi_hw->usbphy_dm_status);
	k_busy_wait(UART_DRAIN_US);

	if (state == PROBE_DORMANT) {
		dormant(&rec);
	} else {
		if (state != PROBE_IDLE) {
			key = irq_lock();
			enter_xosc(state);
			irq_unlock(key);
		}

		/* The hold counts from here, after the wait for the UART and the entry. */
		rec.t_entered = now_us();
		if (hold_ticks != 0U) {
			alarm_set = alarm_start();
		}

		/* Only a reset ends the take with an error, and only this thread resets. */
		while (k_sem_take(&wake_sem, K_FOREVER) != 0) {
			;
		}

		rec.t_wake = now_us();
		/* An alarm that fired after a message does not count as the state's end. */
		rec.wake = (k_msgq_num_used_get(events) != 0U) ? WAKE_BUS : WAKE_ALARM;
		if (alarm_set) {
			/* A cancel that finds no alarm is no error; this driver reports none. */
			(void)counter_cancel_channel_alarm(counter_dev, ALARM_CHANNEL);
		}

		rec.t_restored = rec.t_wake;
		if (state != PROBE_IDLE) {
			key = irq_lock();
			if (state == PROBE_GATED) {
				deep_sleep_disarm();
			}
			rec.ret = restore(false);
			rec.t_restored = now_us();
			irq_unlock(key);
		}

		rec.dp_status = io_qspi_hw->usbphy_dp_status;
		rec.dm_status = io_qspi_hw->usbphy_dm_status;
	}

	printk("usb_device: probe=%s leave wake=%s held_us=%u restore_us=%u ret=%d"
	       " dp_status=0x%08x dm_status=0x%08x\n",
	       state_names[state], wake_names[rec.wake], rec.t_wake - rec.t_entered,
	       rec.t_restored - rec.t_wake, rec.ret, rec.dp_status, rec.dm_status);

	if (rec.ret != 0) {
		/* No further state until the next start. */
		ready = false;
	}

	return (rec.ret == 0) && (rec.wake == WAKE_ALARM);
}

void probe_start(void)
{
	const uint32_t clk_check = clk_check_read();
	const bool counter_ok = device_is_ready(counter_dev) && (counter_start(counter_dev) == 0);

	/*
	 * The set starts empty and initialised: an add reads the set's size from
	 * it. The USB controller's clocks keep the bus; the timer's clocks keep
	 * the time stamps and the hold.
	 */
	sleep_keep = clock_dest_bitset_none();
	clock_dest_bitset_add(&sleep_keep, CLK_DEST_SYS_USBCTRL);
	clock_dest_bitset_add(&sleep_keep, CLK_DEST_USB);
	clock_dest_bitset_add(&sleep_keep, CLK_DEST_SYS_TIMER0);
	clock_dest_bitset_add(&sleep_keep, CLK_DEST_REF_TICKS);

	if (counter_ok) {
		hold_ticks = counter_us_to_ticks(counter_dev, (uint64_t)HOLD_MS * USEC_PER_MSEC);
	}

	ready = (clk_check == 0U) && counter_ok;

	printk("usb_device: probe=%s hold_ms=%d clk_check=0x%x counter=%d ready=%d\n",
	       IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_STEPS) ? "steps" : state_names[single],
	       HOLD_MS, clk_check, counter_ok, ready);
}

void probe_wake(void)
{
	k_sem_give(&wake_sem);
}

void probe_run(struct k_msgq *events)
{
	const bool all = IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_STEPS);
	const enum probe_state *const states = all ? steps : &single;
	const size_t count = all ? ARRAY_SIZE(steps) : 1U;

	if (!ready) {
		return;
	}

	for (size_t i = 0U; i < count; i++) {
		if (!run_state(states[i], events)) {
			break;
		}
	}
}
