/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The pads and the PLLs as the chip holds them. What is judged comes from
 * devicetree: the pads and their expected values from /zephyr,user of the
 * image's board overlay, the dividers from the PLLs' own nodes. The pin
 * controller's node has no address, so the pads are read at the HAL's base.
 */

/* The image reads registers of the RP2350 through its HAL. */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "the card test builds for RP2350 boards only"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/rpi_pico_rp2350_clock.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* pico-sdk includes */
#include <hardware/structs/pads_bank0.h>
#include <hardware/structs/pll.h>

#include "regs.h"

#define USER_NODE DT_PATH(zephyr_user)

#if !DT_NODE_HAS_PROP(USER_NODE, checked_pads) ||                                                  \
	!DT_NODE_HAS_PROP(USER_NODE, expected_drive_strength) ||                                   \
	!DT_NODE_HAS_PROP(USER_NODE, expected_slew_rate) ||                                        \
	!DT_NODE_HAS_PROP(USER_NODE, pull_up_pads) || !DT_NODE_HAS_PROP(USER_NODE, no_pull_pads)
#error "the board overlay must set the pads to check and their expected values in /zephyr,user"
#endif

/* Plain pad numbers, which the HAL does not check: each must be a pad of the GPIO bank. */
#define PAD_COUNT                            DT_PROP(DT_NODELABEL(gpio0), ngpios)
#define PAD_IN_BANK(pad)                     ((pad) < PAD_COUNT)
#define PAD_ELEM_IN_BANK(node_id, prop, idx) PAD_IN_BANK(DT_PROP_BY_IDX(node_id, prop, idx))
#define PAD_ELEM_BIT(node_id, prop, idx)     BIT64(DT_PROP_BY_IDX(node_id, prop, idx))

/*
 * Each list of pads becomes a mask. /zephyr,user reads a single cell as a
 * number, not as an array of one.
 */
#if DT_PROP_HAS_IDX(USER_NODE, checked_pads, 0)
#define CHECKED_IN_BANK DT_FOREACH_PROP_ELEM_SEP(USER_NODE, checked_pads, PAD_ELEM_IN_BANK, (&&))
#define CHECKED_PADS    (DT_FOREACH_PROP_ELEM_SEP(USER_NODE, checked_pads, PAD_ELEM_BIT, (|)))
#else
#define CHECKED_IN_BANK PAD_IN_BANK(DT_PROP(USER_NODE, checked_pads))
#define CHECKED_PADS    BIT64(DT_PROP(USER_NODE, checked_pads))
#endif

#if DT_PROP_HAS_IDX(USER_NODE, pull_up_pads, 0)
#define PULL_UP_IN_BANK DT_FOREACH_PROP_ELEM_SEP(USER_NODE, pull_up_pads, PAD_ELEM_IN_BANK, (&&))
#define PULL_UP_PADS    (DT_FOREACH_PROP_ELEM_SEP(USER_NODE, pull_up_pads, PAD_ELEM_BIT, (|)))
#else
#define PULL_UP_IN_BANK PAD_IN_BANK(DT_PROP(USER_NODE, pull_up_pads))
#define PULL_UP_PADS    BIT64(DT_PROP(USER_NODE, pull_up_pads))
#endif

#if DT_PROP_HAS_IDX(USER_NODE, no_pull_pads, 0)
#define NO_PULL_IN_BANK DT_FOREACH_PROP_ELEM_SEP(USER_NODE, no_pull_pads, PAD_ELEM_IN_BANK, (&&))
#define NO_PULL_PADS    (DT_FOREACH_PROP_ELEM_SEP(USER_NODE, no_pull_pads, PAD_ELEM_BIT, (|)))
#else
#define NO_PULL_IN_BANK PAD_IN_BANK(DT_PROP(USER_NODE, no_pull_pads))
#define NO_PULL_PADS    BIT64(DT_PROP(USER_NODE, no_pull_pads))
#endif

BUILD_ASSERT(CHECKED_IN_BANK, "checked-pads names a pad outside the GPIO bank");
BUILD_ASSERT(PULL_UP_IN_BANK, "pull-up-pads names a pad outside the GPIO bank");
BUILD_ASSERT(NO_PULL_IN_BANK, "no-pull-pads names a pad outside the GPIO bank");

/* The line prints every pad that is judged. */
BUILD_ASSERT(((PULL_UP_PADS | NO_PULL_PADS) & ~CHECKED_PADS) == 0U,
	     "pull-up-pads and no-pull-pads must name pads of checked-pads");
BUILD_ASSERT((PULL_UP_PADS & NO_PULL_PADS) == 0U,
	     "a pad cannot be in both pull-up-pads and no-pull-pads");

/* The values of pin control's drive-strength and slew-rate. */
#define EXPECTED_DRIVE_MA DT_PROP(USER_NODE, expected_drive_strength)
#define EXPECTED_SLEW     DT_PROP(USER_NODE, expected_slew_rate)

BUILD_ASSERT((EXPECTED_DRIVE_MA == 2) || (EXPECTED_DRIVE_MA == 4) || (EXPECTED_DRIVE_MA == 8) ||
		     (EXPECTED_DRIVE_MA == 12),
	     "expected-drive-strength must be 2, 4, 8 or 12 (mA)");
BUILD_ASSERT((EXPECTED_SLEW == 0) || (EXPECTED_SLEW == 1), "expected-slew-rate must be 0 or 1");

/* The crystal's frequency as devicetree gives it, not the HAL's own constant. */
#define CRYSTAL_HZ DT_PROP(DT_NODELABEL(xosc), clock_frequency)

/* The four dividers of a PLL, in the order of the line. */
enum pll_div {
	DIV_REF,
	DIV_FB,
	DIV_POST1,
	DIV_POST2,
	DIV_COUNT,
};

/* The dividers that the clock driver sets from a PLL's devicetree node. */
#define PLL_DIVIDERS(node_id)                                                                      \
	{                                                                                          \
		[DIV_REF] = DT_PROP(node_id, clock_div),                                           \
		[DIV_FB] = DT_PROP(node_id, fb_div),                                               \
		[DIV_POST1] = DT_PROP(node_id, post_div1),                                         \
		[DIV_POST2] = DT_PROP(node_id, post_div2),                                         \
	}

static const char *const div_names[DIV_COUNT] = {
	[DIV_REF] = "refdiv",
	[DIV_FB] = "fbdiv",
	[DIV_POST1] = "postdiv1",
	[DIV_POST2] = "postdiv2",
};

static const char *pass_text(bool pass)
{
	return pass ? "pass" : "fail";
}

/* Judges one pad's register; every pad's register has the fields of GPIO0's. */
static bool pad_passes(uint32_t pad, uint32_t reg)
{
	/* The drive field's values in mA; the field has two bits, so each value has an entry. */
	static const uint8_t drive_ma[] = {
		[PADS_BANK0_GPIO0_DRIVE_VALUE_2MA] = 2U,
		[PADS_BANK0_GPIO0_DRIVE_VALUE_4MA] = 4U,
		[PADS_BANK0_GPIO0_DRIVE_VALUE_8MA] = 8U,
		[PADS_BANK0_GPIO0_DRIVE_VALUE_12MA] = 12U,
	};
	uint32_t drive =
		drive_ma[(reg & PADS_BANK0_GPIO0_DRIVE_BITS) >> PADS_BANK0_GPIO0_DRIVE_LSB];
	uint32_t slew = ((reg & PADS_BANK0_GPIO0_SLEWFAST_BITS) != 0U) ? 1U : 0U;
	bool pull_up = (reg & PADS_BANK0_GPIO0_PUE_BITS) != 0U;
	bool pull_down = (reg & PADS_BANK0_GPIO0_PDE_BITS) != 0U;
	bool pass = (drive == EXPECTED_DRIVE_MA) && (slew == EXPECTED_SLEW);

	if (((PULL_UP_PADS & BIT64(pad)) != 0U) && (!pull_up || pull_down)) {
		pass = false;
	}

	if (((NO_PULL_PADS & BIT64(pad)) != 0U) && (pull_up || pull_down)) {
		pass = false;
	}

	return pass;
}

bool regs_pads(const char *at)
{
	uint32_t pads[PAD_COUNT] = {0};
	bool pass = true;

	/* One reading of each pad: the verdict judges the values that the line prints. */
	for (uint32_t pad = 0U; pad < PAD_COUNT; pad++) {
		if ((CHECKED_PADS & BIT64(pad)) == 0U) {
			continue;
		}

		pads[pad] = pads_bank0_hw->io[pad];
		if (!pad_passes(pad, pads[pad])) {
			pass = false;
		}
	}

	printk("sd_card: step=pads at=%s", at);

	for (uint32_t pad = 0U; pad < PAD_COUNT; pad++) {
		if ((CHECKED_PADS & BIT64(pad)) != 0U) {
			printk(" gpio%u=0x%08x", pad, pads[pad]);
		}
	}

	printk(" pads=%s\n", pass_text(pass));

	return pass;
}

/* Prints one PLL's part of the clocks line and returns whether that PLL passes. */
static bool pll_print(const char *name, const pll_hw_t *pll, const uint32_t want[DIV_COUNT])
{
	uint32_t cs = pll->cs;
	uint32_t prim = pll->prim;
	uint32_t have[DIV_COUNT];
	bool locked = (cs & PLL_CS_LOCK_BITS) != 0U;
	bool same = true;
	uint64_t vco_hz = 0U;
	uint64_t out_hz = 0U;

	have[DIV_REF] = (cs & PLL_CS_REFDIV_BITS) >> PLL_CS_REFDIV_LSB;
	have[DIV_FB] = (pll->fbdiv_int & PLL_FBDIV_INT_BITS) >> PLL_FBDIV_INT_LSB;
	have[DIV_POST1] = (prim & PLL_PRIM_POSTDIV1_BITS) >> PLL_PRIM_POSTDIV1_LSB;
	have[DIV_POST2] = (prim & PLL_PRIM_POSTDIV2_BITS) >> PLL_PRIM_POSTDIV2_LSB;

	/* A divider of 0 is no setting of the clock driver: its frequencies then read 0. */
	if (have[DIV_REF] != 0U) {
		vco_hz = ((uint64_t)CRYSTAL_HZ * have[DIV_FB]) / have[DIV_REF];
	}

	if ((have[DIV_POST1] != 0U) && (have[DIV_POST2] != 0U)) {
		out_hz = vco_hz / ((uint64_t)have[DIV_POST1] * have[DIV_POST2]);
	}

	ARRAY_FOR_EACH(have, i) {
		printk(" %s_%s=%u", name, div_names[i], have[i]);
	}

	printk(" %s_lock=%d %s_vco_hz=%llu %s_out_hz=%llu %s_differs=", name, locked ? 1 : 0, name,
	       vco_hz, name, out_hz, name);

	ARRAY_FOR_EACH(have, i) {
		if (have[i] != want[i]) {
			printk("%s%s", same ? "" : "+", div_names[i]);
			same = false;
		}
	}

	if (same) {
		printk("none");
	}

	return same && locked;
}

static const char *clk_sys_text(char *buf, size_t size)
{
	const struct device *const clocks = DEVICE_DT_GET(DT_NODELABEL(clocks));
	uint32_t rate;
	int ret;

	if (!device_is_ready(clocks)) {
		return "n/a";
	}

	ret = clock_control_get_rate(clocks, (clock_control_subsys_t)RPI_PICO_CLKID_CLK_SYS, &rate);
	if (ret < 0) {
		return "n/a";
	}

	/* The buffer holds any 32-bit value. */
	(void)snprintk(buf, size, "%u", rate);

	return buf;
}

bool regs_clocks(void)
{
	static const uint32_t sys_want[DIV_COUNT] = PLL_DIVIDERS(DT_NODELABEL(pll_sys));
	static const uint32_t usb_want[DIV_COUNT] = PLL_DIVIDERS(DT_NODELABEL(pll_usb));
	char clk_sys_buf[sizeof("4294967295")];
	bool sys_pass;
	bool usb_pass;

	printk("sd_card: step=clocks xosc_hz=%u", (uint32_t)CRYSTAL_HZ);
	sys_pass = pll_print("sys", pll_sys_hw, sys_want);
	usb_pass = pll_print("usb", pll_usb_hw, usb_want);

	/* The driver computes this rate from the same registers: a check of the arithmetic. */
	printk(" clk_sys_hz=%s clocks=%s\n", clk_sys_text(clk_sys_buf, sizeof(clk_sys_buf)),
	       pass_text(sys_pass && usb_pass));

	return sys_pass && usb_pass;
}
