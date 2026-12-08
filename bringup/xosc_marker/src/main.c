/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Marks the moment the firmware enables the crystal oscillator: a pin rises in
 * the statement before the enable, so that an oscilloscope on that pin and on
 * the crystal shows the time the oscillator takes to start.
 */

/* Every register access below is specific to this SoC series. */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "this image drives the crystal oscillator of the RP2350 and builds only for it"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/app_version.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* pico-sdk includes */
#include <hardware/gpio.h>
#include <hardware/regs/xosc.h>
#include <hardware/resets.h>
#include <hardware/structs/sio.h>
#include <hardware/structs/xosc.h>

#define USER_NODE DT_PATH(zephyr_user)
#define XOSC_NODE DT_NODELABEL(xosc)

#if !DT_NODE_HAS_PROP(USER_NODE, marker_pin)
#error "the board overlay must set marker-pin in /zephyr,user"
#endif

/* A plain pin number: the marker is set up before any GPIO device is ready. */
#define MARKER_PIN DT_PROP(USER_NODE, marker_pin)

BUILD_ASSERT(MARKER_PIN < DT_PROP(DT_NODELABEL(gpio0), ngpios),
	     "marker-pin is not a pin of the GPIO bank");

/*
 * Range and start-up delay are those of the HAL's xosc_init(): the 1 to 15 MHz
 * range, and a delay in units of 256 crystal periods, computed the same way
 * with the multiplier of the board's xosc node.
 */
#define CRYSTAL_HZ DT_PROP(XOSC_NODE, clock_frequency)
#define CRYSTAL_STARTUP_DELAY                                                                      \
	((((CRYSTAL_HZ / 1000U) + 128U) / 256U) * DT_PROP(XOSC_NODE, startup_delay_multiplier))

BUILD_ASSERT((CRYSTAL_HZ >= 1000000) && (CRYSTAL_HZ <= 15000000),
	     "the crystal is outside the 1 to 15 MHz range that is written");
BUILD_ASSERT(CRYSTAL_STARTUP_DELAY < BIT(13), "startup-delay-multiplier is too large");

/* The clock driver's xosc_init() writes the delay again, from the HAL's own crystal frequency. */
BUILD_ASSERT(CRYSTAL_HZ == XOSC_HZ, "the xosc node's frequency differs from the HAL's XOSC_HZ");

/* pwm-led1 is the green half of a two-colour LED; a board with one LED has only pwm-led0. */
#if DT_HAS_ALIAS(pwm_led1)
#define LED_NODE DT_ALIAS(pwm_led1)
#elif DT_HAS_ALIAS(pwm_led0)
#define LED_NODE DT_ALIAS(pwm_led0)
#else
#error "the board needs the alias pwm-led1 or pwm-led0"
#endif

#if !DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(LED_NODE))
#error "the PWM controller of the LED is disabled: the board overlay must enable it"
#endif

/* APP_BUILD_VERSION is a bare token: the line prints it as text. */
#define BUILD_TEXT STRINGIFY(APP_BUILD_VERSION)

/* Slow, a second on and a second off: it only says that the image runs. */
#define BLINK_HALF_PERIOD_MS 1000

/* Set by the init function, printed by main(). */
static bool enabled_at_entry;

/*
 * Runs where a normal start enables the oscillator: after the board's own
 * start-up code and just before the clock driver, while the chip still runs
 * from its ring oscillator. It runs from RAM, instructions and constants
 * alike, so that no read from flash falls between the edge and the enable.
 */
static __ramfunc int xosc_marker_start(void)
{
	unreset_block_wait(RESETS_RESET_IO_BANK0_BITS | RESETS_RESET_PADS_BANK0_BITS);

	/* On this chip gpio_init() also lifts the pad isolation that a reset sets. */
	gpio_init(MARKER_PIN);
	gpio_set_dir(MARKER_PIN, GPIO_OUT);
	gpio_put(MARKER_PIN, false);

	/*
	 * Never disable a running oscillator: the chip may be running from it.
	 * This start then measures nothing, and main() says so.
	 */
	enabled_at_entry = (xosc_hw->status & XOSC_STATUS_ENABLED_BITS) != 0U;
	if (enabled_at_entry) {
		return 0;
	}

	xosc_hw->ctrl = XOSC_CTRL_FREQ_RANGE_VALUE_1_15MHZ;
	xosc_hw->startup = CRYSTAL_STARTUP_DELAY;

	/*
	 * The rising edge marks the enable: the pin goes first, in the statement
	 * just before the enable, which is set as the HAL's xosc_init() sets it.
	 * Both are register writes in place: no call leaves RAM between them,
	 * whatever the compiler inlines. No wait for the stable flag; the clock
	 * driver waits for it later.
	 */
	sio_hw->gpio_set = BIT(MARKER_PIN);
	hw_set_bits(&xosc_hw->ctrl, XOSC_CTRL_ENABLE_VALUE_ENABLE << XOSC_CTRL_ENABLE_LSB);

	return 0;
}

/* The clock driver is a device of the same level: priority 0 comes before it. */
BUILD_ASSERT(CONFIG_CLOCK_CONTROL_INIT_PRIORITY > 0, "the marker must run before the clock driver");

SYS_INIT(xosc_marker_start, PRE_KERNEL_1, 0);

int main(void)
{
	static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(LED_NODE);
	const uint32_t ctrl = xosc_hw->ctrl;
	const uint32_t status = xosc_hw->status;
	const uint32_t startup = xosc_hw->startup;
	int ret;

	/*
	 * The leading newline ends whatever the marker's edges left on a console
	 * that shares the marker's pad.
	 */
	printk("\nxosc_marker: build=%s enabled_at_entry=%d ctrl=0x%08x status=0x%08x "
	       "startup=0x%08x\n",
	       BUILD_TEXT, enabled_at_entry ? 1 : 0, ctrl, status, startup);

	if (!pwm_is_ready_dt(&led)) {
		printk("xosc_marker: led_error=%d\n", -ENODEV);
		return 0;
	}

	while (true) {
		ret = pwm_set_pulse_dt(&led, led.period);
		if (ret == 0) {
			k_msleep(BLINK_HALF_PERIOD_MS);
			ret = pwm_set_pulse_dt(&led, 0U);
		}

		if (ret != 0) {
			printk("xosc_marker: led_error=%d\n", ret);
			break;
		}

		k_msleep(BLINK_HALF_PERIOD_MS);
	}

	return 0;
}
