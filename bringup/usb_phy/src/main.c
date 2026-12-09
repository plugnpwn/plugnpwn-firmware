/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Drives the USB data lines from the transceiver's direct-control registers,
 * with the USB controller disabled behind them, so that a line holds a known
 * level for as long as an instrument needs. A key on the console changes the
 * mode.
 */

/* Every register access below is specific to this SoC series. */
#if !defined(CONFIG_SOC_SERIES_RP2350)
#error "this image drives the USB transceiver of the RP2350 and builds only for it"
#endif

/* The image owns the USB block: no controller driver may claim it as well. */
#if defined(CONFIG_UDC_RPI_PICO) || defined(CONFIG_USB_DC_RPI_PICO)
#error "this image drives the USB transceiver itself: build it without a USB controller driver"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/app_version.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

/* pico-sdk includes */
#include <hardware/regs/addressmap.h>
#include <hardware/regs/usb.h>
#include <hardware/structs/usb.h>

#define USB_NODE     DT_NODELABEL(usbd)
#define CONSOLE_NODE DT_CHOSEN(zephyr_console)

#if !DT_NODE_HAS_PROP(USB_NODE, resets)
#error "the usbd node must name the reset line of the USB controller"
#endif

/* The reset line comes from the node and the registers from the HAL: one block for both. */
BUILD_ASSERT(DT_REG_ADDR(USB_NODE) == USBCTRL_REGS_BASE,
	     "the usbd node is not the block that the HAL's usb_hw addresses");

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

#define HALF_PERIOD K_USEC(CONFIG_BRINGUP_USB_PHY_HALF_PERIOD_US)

/* How long the main loop waits before it looks at the console again. */
#define KEY_POLL_MS 10

/*
 * The controls that follow the direct-control register: every field of the
 * transmitter, the receiver's power-down and the enables of the four
 * resistors. The receiver's own override fields stay with the controller.
 */
#define PHY_OVERRIDE                                                                               \
	(USB_USBPHY_DIRECT_OVERRIDE_TX_DIFFMODE_OVERRIDE_EN_BITS |                                 \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_FSSLEW_OVERRIDE_EN_BITS |                                   \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_PD_OVERRIDE_EN_BITS |                                       \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_DP_OVERRIDE_EN_BITS |                                       \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_DM_OVERRIDE_EN_BITS |                                       \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_DP_OE_OVERRIDE_EN_BITS |                                    \
	 USB_USBPHY_DIRECT_OVERRIDE_TX_DM_OE_OVERRIDE_EN_BITS |                                    \
	 USB_USBPHY_DIRECT_OVERRIDE_RX_PD_OVERRIDE_EN_BITS |                                       \
	 USB_USBPHY_DIRECT_OVERRIDE_DP_PULLUP_EN_OVERRIDE_EN_BITS |                                \
	 USB_USBPHY_DIRECT_OVERRIDE_DM_PULLUP_OVERRIDE_EN_BITS |                                   \
	 USB_USBPHY_DIRECT_OVERRIDE_DP_PULLDN_EN_OVERRIDE_EN_BITS |                                \
	 USB_USBPHY_DIRECT_OVERRIDE_DM_PULLDN_EN_OVERRIDE_EN_BITS)

/*
 * In every mode the transmitter and the receiver are powered (their
 * power-down fields are 0), the edges have the full-speed slew rate, and
 * every pull-up and pull-down is off (their enables are 0).
 */
#define PHY_BASE USB_USBPHY_DIRECT_TX_FSSLEW_BITS

/* The output enables of both lines. */
#define PHY_OE (USB_USBPHY_DIRECT_TX_DP_OE_BITS | USB_USBPHY_DIRECT_TX_DM_OE_BITS)

/* No output enabled: neither line is driven. */
#define PHY_RELEASE PHY_BASE

/* Differential mode drives the pair from one data bit: D+ follows it, D- its inverse. */
#define PHY_J                                                                                      \
	(PHY_BASE | USB_USBPHY_DIRECT_TX_DIFFMODE_BITS | USB_USBPHY_DIRECT_TX_DP_BITS |            \
	 USB_USBPHY_DIRECT_TX_DP_OE_BITS)
#define PHY_K (PHY_BASE | USB_USBPHY_DIRECT_TX_DIFFMODE_BITS | USB_USBPHY_DIRECT_TX_DP_OE_BITS)

/* Single-ended mode gives each line its own data bit and enable: both data bits are 0. */
#define PHY_SE0 (PHY_BASE | PHY_OE)

enum phy_mode {
	MODE_RELEASE,
	MODE_J,
	MODE_K,
	MODE_SE0,
	MODE_ALTERNATE,
};

struct mode_info {
	/* The console key that selects the mode. */
	unsigned char key;
	/* The mode's name on the console. */
	const char *name;
	/* What the mode writes to the direct-control register, outputs included. */
	uint32_t direct;
};

static const struct mode_info modes[] = {
	[MODE_RELEASE] = {.key = 'z', .name = "release", .direct = PHY_RELEASE},
	[MODE_J] = {.key = 'j', .name = "j", .direct = PHY_J},
	[MODE_K] = {.key = 'k', .name = "k", .direct = PHY_K},
	[MODE_SE0] = {.key = '0', .name = "se0", .direct = PHY_SE0},
	/* Starts at j; the timer then switches between j and k. */
	[MODE_ALTERNATE] = {.key = 'a', .name = "alternate", .direct = PHY_J},
};

#if defined(CONFIG_BRINGUP_USB_PHY_START_MODE_J)
#define START_MODE MODE_J
#elif defined(CONFIG_BRINGUP_USB_PHY_START_MODE_K)
#define START_MODE MODE_K
#elif defined(CONFIG_BRINGUP_USB_PHY_START_MODE_SE0)
#define START_MODE MODE_SE0
#elif defined(CONFIG_BRINGUP_USB_PHY_START_MODE_ALTERNATE)
#define START_MODE MODE_ALTERNATE
#else
#define START_MODE MODE_RELEASE
#endif

static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(LED_NODE);

/*
 * Runs in the system clock's interrupt, once per half period. While the
 * alternating mode runs it is the only writer of the register: the main loop
 * stops the timer before it writes. That needs a single CPU, on which no
 * handler can still be running once k_timer_stop() has returned.
 */
static void alternate_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	/* j and k differ only in the data bit: one write turns the pair over. */
	if ((usb_hw->phy_direct & USB_USBPHY_DIRECT_TX_DP_BITS) != 0U) {
		usb_hw->phy_direct = PHY_K;
	} else {
		usb_hw->phy_direct = PHY_J;
	}
}

static K_TIMER_DEFINE(alternate_timer, alternate_expiry, NULL);

BUILD_ASSERT(CONFIG_MP_MAX_NUM_CPUS == 1,
	     "the timer handler and the main loop share phy_direct without a lock");

/*
 * Takes the controller out of reset and hands the transceiver to the
 * direct-control registers. The controller's enable bit is never set and none
 * of its interrupts is enabled: it stays disabled.
 */
static int phy_init(void)
{
	static const struct reset_dt_spec usb_reset = RESET_DT_SPEC_GET(USB_NODE);
	int ret;

	if (!device_is_ready(usb_reset.dev)) {
		return -ENODEV;
	}

	/* Whatever ran before, every register of the block starts from its reset value. */
	ret = reset_line_toggle_dt(&usb_reset);
	if (ret < 0) {
		return ret;
	}

	/* The on-chip transceiver is connected as Zephyr's controller driver connects it. */
	usb_hw->muxing = USB_USB_MUXING_TO_PHY_BITS | USB_USB_MUXING_SOFTCON_BITS;

	/* The values first, then the override bits that hand the controls to them. */
	usb_hw->phy_direct = PHY_RELEASE;
	usb_hw->phy_direct_override = PHY_OVERRIDE;

	/*
	 * A reset isolates the transceiver, and the isolation comes off once the
	 * block is set up: the transceiver leaves it with both lines released.
	 */
	hw_clear_bits(&usb_hw->main_ctrl, USB_MAIN_CTRL_PHY_ISO_BITS);

	return 0;
}

/* The state line: both registers as read, and the receiver's view of each pin. */
static void print_state(enum phy_mode mode)
{
	/* One read, so that the fields agree with each other while the timer runs. */
	const uint32_t direct = usb_hw->phy_direct;
	const uint32_t override = usb_hw->phy_direct_override;

	printk("usb_phy: mode=%s direct=0x%08x override=0x%08x rx_dp=%u rx_dm=%u\n",
	       modes[mode].name, direct, override,
	       (direct & USB_USBPHY_DIRECT_RX_DP_BITS) >> USB_USBPHY_DIRECT_RX_DP_LSB,
	       (direct & USB_USBPHY_DIRECT_RX_DM_BITS) >> USB_USBPHY_DIRECT_RX_DM_LSB);
}

static void set_mode(enum phy_mode mode)
{
	const uint32_t direct = modes[mode].direct;
	int ret;

	/* The timer writes the same register: it stops before anything changes. */
	k_timer_stop(&alternate_timer);

	/* Both lines released first, then data and mode, then the outputs. */
	usb_hw->phy_direct = PHY_RELEASE;
	usb_hw->phy_direct = direct & ~PHY_OE;
	usb_hw->phy_direct = direct;

	if (mode == MODE_ALTERNATE) {
		k_timer_start(&alternate_timer, HALF_PERIOD, HALF_PERIOD);
	}

	/* The LED is on while a line is driven. A failed write does not stop the test. */
	ret = pwm_set_pulse_dt(&led, (mode != MODE_RELEASE) ? led.period : 0U);
	if (ret < 0) {
		printk("usb_phy: led_error=%d\n", ret);
	}

	/* The lines settle before the receiver's view is read. */
	k_msleep(1);
	print_state(mode);
}

/* The mode that a key selects, or -ENOENT for any other key. */
static int mode_of_key(unsigned char key)
{
	for (size_t i = 0U; i < ARRAY_SIZE(modes); i++) {
		if (modes[i].key == key) {
			return (int)i;
		}
	}

	return -ENOENT;
}

int main(void)
{
	const struct device *const console = DEVICE_DT_GET(CONSOLE_NODE);
	enum phy_mode mode = START_MODE;
	int ret;

	printk("usb_phy: build=%s start_mode=%s half_period_us=%d\n", BUILD_TEXT, modes[mode].name,
	       CONFIG_BRINGUP_USB_PHY_HALF_PERIOD_US);

	/* Without the LED nothing would show a driven line: the image drives none. */
	if (!pwm_is_ready_dt(&led)) {
		printk("usb_phy: led_error=%d\n", -ENODEV);
		return 0;
	}

	ret = phy_init();
	if (ret < 0) {
		printk("usb_phy: reset_error=%d\n", ret);
		return 0;
	}

	set_mode(mode);

	/* The start mode stays; without the console no key can change it. */
	if (!device_is_ready(console)) {
		printk("usb_phy: console_error=%d\n", -ENODEV);
		return 0;
	}

	while (true) {
		unsigned char key;

		if (uart_poll_in(console, &key) != 0) {
			k_msleep(KEY_POLL_MS);
			continue;
		}

		if (key == '?') {
			print_state(mode);
			continue;
		}

		ret = mode_of_key(key);
		/* The key of the running mode changes nothing: a held line stays driven. */
		if ((ret >= 0) && ((enum phy_mode)ret != mode)) {
			mode = (enum phy_mode)ret;
			set_mode(mode);
		}
	}

	return 0;
}
