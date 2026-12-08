/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Two signs of every start of the chip: a pulse on the marker pins before any
 * driver runs, and one line with the reset flags and the power manager's
 * registers. A start that ends before the line leaves the UART still shows as
 * a pulse.
 */

/* The image reads and writes registers of the RP2350 through its HAL. */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "the boot marker builds for RP2350 boards only"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/app_version.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/dt-bindings/clock/rpi_pico_rp2350_clock.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

/* pico-sdk includes */
#include <hardware/gpio.h>
#include <hardware/resets.h>
#include <hardware/structs/powman.h>

#include <plugnpwn/core_supply.h>

#define USER_NODE DT_PATH(zephyr_user)

#if !DT_NODE_HAS_PROP(USER_NODE, early_marker_pins)
#error "the board overlay must set early-marker-pins in /zephyr,user"
#endif

/* The green half of the two-colour LED, or the one LED of another board. */
#if DT_HAS_ALIAS(pwm_led1)
#define LED_NODE DT_ALIAS(pwm_led1)
#elif DT_HAS_ALIAS(pwm_led0)
#define LED_NODE DT_ALIAS(pwm_led0)
#else
#error "the board needs the alias pwm-led1 or pwm-led0"
#endif

#if !DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(LED_NODE))
#error "the PWM block of the LED is disabled: enable it in the board overlay"
#endif

/* APP_BUILD_VERSION is a bare token: the line prints it as text. */
#define BUILD_TEXT STRINGIFY(APP_BUILD_VERSION)

#define FIRST_LIGHT_MS  100
#define BLINK_MS        20
#define ALIVE_PERIOD_MS 1000

/* Every name of reset_causes joined by "+", and one hex value, fit. */
#define CAUSE_TEXT_SIZE 160

/* Plain pin numbers, which the HAL does not check: each must be a pin of the GPIO bank. */
#define PIN_IN_BANK(pin)                       ((pin) < DT_PROP(DT_NODELABEL(gpio0), ngpios))
#define MARKER_PIN_IN_BANK(node_id, prop, idx) PIN_IN_BANK(DT_PROP_BY_IDX(node_id, prop, idx))

#if DT_PROP_HAS_IDX(USER_NODE, early_marker_pins, 0)
#define MARKER_PINS_IN_BANK                                                                        \
	DT_FOREACH_PROP_ELEM_SEP(USER_NODE, early_marker_pins, MARKER_PIN_IN_BANK, (&&))

BUILD_ASSERT(MARKER_PINS_IN_BANK, "an early-marker-pins entry is not a pin of the GPIO bank");

static const uint8_t early_marker_pins[] = DT_PROP(USER_NODE, early_marker_pins);
#else
/* /zephyr,user reads a single cell as a number, not as an array of one. */
BUILD_ASSERT(PIN_IN_BANK(DT_PROP(USER_NODE, early_marker_pins)),
	     "early-marker-pins is not a pin of the GPIO bank");

static const uint8_t early_marker_pins[] = {DT_PROP(USER_NODE, early_marker_pins)};
#endif

static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(LED_NODE);
static bool led_usable;

/*
 * Runs before the clock driver, with the chip still on its ring oscillator.
 * Only the rising edge marks the start: a little later the clock driver's
 * init resets the I/O blocks, and each pin falls there or stays high until
 * its owner configures it.
 */
static int early_marker(void)
{
	/* The I/O bank and its pads can still be held in reset. */
	unreset_block_wait(RESETS_RESET_IO_BANK0_BITS | RESETS_RESET_PADS_BANK0_BITS);

	ARRAY_FOR_EACH(early_marker_pins, i) {
		/* Also removes the pad isolation that a reset sets. */
		gpio_init(early_marker_pins[i]);
		/* The level before the output enable: the pin goes straight to high. */
		gpio_put(early_marker_pins[i], true);
		gpio_set_dir(early_marker_pins[i], GPIO_OUT);
	}

	return 0;
}

SYS_INIT(early_marker, EARLY, 0);

static const char *cause_text(char *buf, size_t size)
{
	/* The reset cause flags of the hwinfo API, with the names the line prints. */
	static const struct {
		uint32_t flag;
		const char *name;
	} reset_causes[] = {
		{RESET_PIN, "pin"},
		{RESET_SOFTWARE, "software"},
		{RESET_BROWNOUT, "brownout"},
		{RESET_POR, "por"},
		{RESET_WATCHDOG, "watchdog"},
		{RESET_DEBUG, "debug"},
		{RESET_SECURITY, "security"},
		{RESET_LOW_POWER_WAKE, "low_power_wake"},
		{RESET_CPU_LOCKUP, "cpu_lockup"},
		{RESET_PARITY, "parity"},
		{RESET_PLL, "pll"},
		{RESET_CLOCK, "clock"},
		{RESET_HARDWARE, "hardware"},
		{RESET_USER, "user"},
		{RESET_TEMPERATURE, "temperature"},
		{RESET_BOOTLOADER, "bootloader"},
		{RESET_FLASH, "flash"},
	};
	uint32_t cause;
	size_t len = 0;
	int ret;

	ret = hwinfo_get_reset_cause(&cause);
	if (ret < 0) {
		return "n/a";
	}

	if (cause == 0U) {
		return "none";
	}

	buf[0] = '\0';

	ARRAY_FOR_EACH(reset_causes, i) {
		if ((cause & reset_causes[i].flag) == 0U) {
			continue;
		}

		cause &= ~reset_causes[i].flag;
		ret = snprintk(&buf[len], size - len, "%s%s", (len > 0U) ? "+" : "",
			       reset_causes[i].name);
		if ((ret < 0) || ((size_t)ret >= (size - len))) {
			return buf;
		}

		len += (size_t)ret;
	}

	/* A flag that the table does not name yet is not lost. */
	if (cause != 0U) {
		(void)snprintk(&buf[len], size - len, "%s0x%08x", (len > 0U) ? "+" : "", cause);
	}

	return buf;
}

static const char *core_supply_text(int status)
{
	const char *text;

	switch (status) {
	case 0:
		text = "ok";
		break;
	case -ETIMEDOUT:
		text = "timeout";
		break;
	default:
		/* -ENOTSUP: the board has no core-supply sequence. */
		text = "n/a";
		break;
	}

	return text;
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

static void led_set(bool on)
{
	int ret;

	if (!led_usable) {
		return;
	}

	ret = pwm_set_pulse_dt(&led, on ? led.period : 0U);
	if (ret < 0) {
		/* Reported once; the count goes on without the LED. */
		printk("boot_marker: led_error=%d\n", ret);
		led_usable = false;
	}
}

int main(void)
{
	char cause_buf[CAUSE_TEXT_SIZE];
	char clk_sys_buf[sizeof("4294967295")];
	uint32_t chip_reset;
	uint32_t bod;
	uint32_t vreg_ctrl;
	uint32_t vreg;
	uint32_t vreg_sts;
	const char *cause;
	const char *clk_sys;
	int64_t start;

	/* Read once and printed raw: the image does not interpret them. */
	chip_reset = powman_hw->chip_reset;
	bod = powman_hw->bod;
	vreg_ctrl = powman_hw->vreg_ctrl;
	vreg = powman_hw->vreg;
	vreg_sts = powman_hw->vreg_sts;

	cause = cause_text(cause_buf, sizeof(cause_buf));
	clk_sys = clk_sys_text(clk_sys_buf, sizeof(clk_sys_buf));

	/*
	 * The pulse on the transmit pad reaches the serial adapter as noise: the
	 * leading newline keeps the line apart from it.
	 */
	printk("\nboot_marker: build=%s chip_reset=0x%08x cause=%s bod=0x%08x"
	       " vreg_ctrl=0x%08x vreg=0x%08x vreg_sts=0x%08x core_supply=%s clk_sys=%s"
	       " uptime_us=%llu\n",
	       BUILD_TEXT, chip_reset, cause, bod, vreg_ctrl, vreg, vreg_sts,
	       core_supply_text(plugnpwn_core_supply_status()), clk_sys,
	       k_ticks_to_us_floor64(k_uptime_ticks()));

	led_usable = pwm_is_ready_dt(&led);
	if (!led_usable) {
		printk("boot_marker: led_error=%d\n", -ENODEV);
	}

	start = k_uptime_get();
	led_set(true);
	k_msleep(FIRST_LIGHT_MS);
	led_set(false);

	for (uint32_t n = 1U; true; n++) {
		/* An absolute deadline keeps the period whatever printing takes. */
		k_sleep(K_TIMEOUT_ABS_MS(start + (int64_t)n * ALIVE_PERIOD_MS));
		printk("boot_marker: alive=%u\n", n);
		led_set(true);
		k_msleep(BLINK_MS);
		led_set(false);
	}

	return 0;
}
