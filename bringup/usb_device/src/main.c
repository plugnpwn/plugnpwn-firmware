/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A full-speed USB device with fixed descriptors and the tree's loopback
 * function. The endpoints of that function belong to an alternate setting that
 * a host without a driver for it never selects, so a configured device leaves
 * only the host's start-of-frame packets on the bus. One line reports every bus
 * event, and the LED shows the state, or on a two-colour LED an error once one
 * has occurred.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>

#if defined(CONFIG_SOC_SERIES_RP2350)
/* pico-sdk includes */
#include <hardware/structs/usb.h>
#endif

#include <plugnpwn/build_text.h>

#include "probe.h"

BUILD_ASSERT((CONFIG_BRINGUP_USB_MAX_POWER_MA % 2) == 0,
	     "CONFIG_BRINGUP_USB_MAX_POWER_MA must be even: bMaxPower counts units of 2 mA");

/* Device release 1.00, in binary-coded decimal. */
#define DEVICE_RELEASE_BCD 0x0100U

/* The one instance of the loopback class, by the name the class gives it. */
#define LOOPBACK_INSTANCE "loopback_0"

/* The value of the only configuration: the stack numbers them from 1 as they are added. */
#define FS_CONFIG_VALUE 1U

/* Room for the events of an enumeration while a line is printed. */
#define EVENT_QUEUE_LEN 16

/* The red half of the two-colour LED; on a board with one LED, that LED. */
#define RED_NODE   DT_ALIAS(pwm_led0)
/* The green half of the LED. */
#define GREEN_NODE DT_ALIAS(pwm_led1)

/*
 * Without pwm-led0 the image drives no LED. A board with one LED has no
 * pwm-led1: its LED then shows the state and no error.
 */
#define HAS_LED   DT_HAS_ALIAS(pwm_led0)
#define HAS_GREEN (HAS_LED && DT_HAS_ALIAS(pwm_led1))

/* An LED can be driven when its node has "pwms" and its PWM controller is enabled. */
#define PWM_LED_USABLE(node_id)                                                                    \
	UTIL_AND(DT_NODE_HAS_PROP(node_id, pwms), DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(node_id)))

#if HAS_LED && !PWM_LED_USABLE(RED_NODE)
#error "pwm-led0 must name a PWM LED whose controller is enabled"
#endif

#if HAS_GREEN && !PWM_LED_USABLE(GREEN_NODE)
#error "pwm-led1 must name a PWM LED whose controller is enabled"
#endif

/* The device state that the event lines and the LED show. */
enum dev_state {
	DEV_STATE_UNCONFIGURED,
	DEV_STATE_CONFIGURED,
	DEV_STATE_SUSPENDED,
};

/* What the message callback keeps of one message. */
struct usb_event {
	int64_t t_ms;
	int status;
	enum usbd_msg_type type;
};

/* The controller's registers after the enable, on the SoC series that has them. */
struct ctrl_regs {
	uint32_t sie_ctrl;
	uint32_t usb_pwr;
	uint32_t usb_muxing;
	uint32_t main_ctrl;
};

USBD_DEVICE_DEFINE(bringup_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), CONFIG_BRINGUP_USB_VID,
		   CONFIG_BRINGUP_USB_PID);

/* No serial-number string: every board answers with the same bytes. */
USBD_DESC_LANG_DEFINE(bringup_lang);
USBD_DESC_MANUFACTURER_DEFINE(bringup_mfr, "PlugnPwn");
USBD_DESC_PRODUCT_DEFINE(bringup_product, "PlugnPwn bring-up");

/* Bus powered and without remote wake-up: no attribute bit, and no configuration string. */
USBD_CONFIGURATION_DEFINE(bringup_fs_config, 0, CONFIG_BRINGUP_USB_MAX_POWER_MA / 2, NULL);

K_MSGQ_DEFINE_STATIC_TYPE(usb_events, struct usb_event, EVENT_QUEUE_LEN);

/* Messages that did not fit in the queue. */
static atomic_t dropped = ATOMIC_INIT(0);

/* All zero where the alias is missing: HAS_LED and HAS_GREEN keep every use away from it. */
static const struct pwm_dt_spec red = PWM_DT_SPEC_GET_OR(RED_NODE, {0});
static const struct pwm_dt_spec green = PWM_DT_SPEC_GET_OR(GREEN_NODE, {0});
static bool led_usable;

/*
 * Runs in the stack's message context, not in the thread that prints: it
 * stores the message, wakes the suspend probe where the build has it, and
 * never waits.
 */
static void msg_cb(struct usbd_context *const ctx, const struct usbd_msg *const msg)
{
	/* Only CDC ACM messages carry a device, not a status; this image has no CDC ACM. */
	const struct usb_event event = {
		.t_ms = k_uptime_get(),
		.status = msg->status,
		.type = msg->type,
	};

	ARG_UNUSED(ctx);

	if (k_msgq_put(&usb_events, &event, K_NO_WAIT) != 0) {
		(void)atomic_inc(&dropped);
	}

	if (IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_PROBE)) {
		probe_wake();
	}
}

/*
 * Builds the device up to usbd_init(): the strings, the full-speed
 * configuration with the loopback function, the descriptor fields that differ
 * from the stack's defaults and the message callback. Returns the result of
 * the first step that fails, else the result of usbd_init().
 */
static int setup_device(void)
{
	struct usbd_desc_node *const strings[] = {&bringup_lang, &bringup_mfr, &bringup_product};
	int err;

	ARRAY_FOR_EACH(strings, i) {
		err = usbd_add_descriptor(&bringup_usbd, strings[i]);
		if (err != 0) {
			return err;
		}
	}

	err = usbd_add_configuration(&bringup_usbd, USBD_SPEED_FS, &bringup_fs_config);
	if (err != 0) {
		return err;
	}

	err = usbd_register_class(&bringup_usbd, LOOPBACK_INSTANCE, USBD_SPEED_FS, FS_CONFIG_VALUE);
	if (err != 0) {
		return err;
	}

	/*
	 * 0, 0, 0: the interface describes the function. The stack's default
	 * announces an interface association, which the loopback function has not.
	 */
	err = usbd_device_set_code_triple(&bringup_usbd, USBD_SPEED_FS, 0, 0, 0);
	if (err != 0) {
		return err;
	}

	/* A fixed release, not the release number of the Zephyr tree. */
	err = usbd_device_set_bcd_device(&bringup_usbd, DEVICE_RELEASE_BCD);
	if (err != 0) {
		return err;
	}

	err = usbd_msg_register_cb(&bringup_usbd, msg_cb);
	if (err != 0) {
		return err;
	}

	return usbd_init(&bringup_usbd);
}

static void ctrl_regs_read(struct ctrl_regs *regs)
{
#if defined(CONFIG_SOC_SERIES_RP2350)
	regs->sie_ctrl = usb_hw->sie_ctrl;
	regs->usb_pwr = usb_hw->pwr;
	regs->usb_muxing = usb_hw->muxing;
	regs->main_ctrl = usb_hw->main_ctrl;
#else
	/* usb_hw exists only in the HAL of CONFIG_SOC_SERIES_RP2350. */
	ARG_UNUSED(regs);
#endif
}

/*
 * Enables the device unless the set-up failed, then prints the first line and,
 * on CONFIG_SOC_SERIES_RP2350, the controller's registers, and starts the
 * suspend probe where the build has it. Called once. Returns the result of
 * usbd_enable(), or -ECANCELED when it was not called.
 */
static int enable_and_report(int init_err)
{
	struct ctrl_regs regs = {0};
	uint64_t enabled_at_us = 0U;
	int enable_err = -ECANCELED;

	if (init_err == 0) {
		enable_err = usbd_enable(&bringup_usbd);
		/*
		 * Whole microseconds where the system timer has a 64-bit cycle
		 * counter, else whole kernel ticks: without that counter
		 * k_cycle_get_64() fails an assertion where assertions are on,
		 * and returns 0 where they are off.
		 */
		enabled_at_us = IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)
					? k_cyc_to_us_floor64(k_cycle_get_64())
					: k_ticks_to_us_floor64(k_uptime_ticks());
	}

	/*
	 * Only after a successful enable: the driver's enable releases the
	 * controller from reset and writes these registers. Read before the line,
	 * which takes milliseconds on the UART.
	 */
	if (enable_err == 0) {
		ctrl_regs_read(&regs);
	}

	printk("usb_device: build=%s id=%04x:%04x max_power_ma=%d init=%d enable=%d"
	       " enabled_at_us=%llu\n",
	       PNP_BUILD_TEXT, CONFIG_BRINGUP_USB_VID, CONFIG_BRINGUP_USB_PID,
	       CONFIG_BRINGUP_USB_MAX_POWER_MA, init_err, enable_err, enabled_at_us);

	if (IS_ENABLED(CONFIG_SOC_SERIES_RP2350) && (enable_err == 0)) {
		printk("usb_device: sie_ctrl=0x%08x usb_pwr=0x%08x usb_muxing=0x%08x"
		       " main_ctrl=0x%08x\n",
		       regs.sie_ctrl, regs.usb_pwr, regs.usb_muxing, regs.main_ctrl);
	}

	if (IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_PROBE)) {
		probe_start();
	}

	return enable_err;
}

/*
 * On a controller that detects VBUS: enables the device when VBUS comes and
 * disables it when VBUS goes, as the tree's samples do. The first enable
 * prints the first line. Returns the result of the enable or the disable.
 */
static int follow_vbus(enum usbd_msg_type type, bool *reported)
{
	int err = 0;

	if (type == USBD_MSG_VBUS_READY) {
		if (*reported) {
			err = usbd_enable(&bringup_usbd);
		} else {
			err = enable_and_report(0);
			*reported = true;
		}
	} else if (type == USBD_MSG_VBUS_REMOVED) {
		err = usbd_disable(&bringup_usbd);
	} else {
		/* No other message changes the enable. */
	}

	/* Already in the wanted state is not a failure. */
	return (err == -EALREADY) ? 0 : err;
}

/*
 * The state after an event. A suspend keeps the state that it interrupts in
 * resume_to, and a resume gives that state back.
 */
static enum dev_state state_after(enum dev_state state, enum dev_state *resume_to,
				  const struct usb_event *event)
{
	enum dev_state next = state;

	switch (event->type) {
	case USBD_MSG_CONFIGURATION:
		/* The status is the configuration value that the host selected; 0 is none. */
		next = (event->status != 0) ? DEV_STATE_CONFIGURED : DEV_STATE_UNCONFIGURED;
		break;
	case USBD_MSG_RESET:
		next = DEV_STATE_UNCONFIGURED;
		break;
	case USBD_MSG_SUSPEND:
		if (state != DEV_STATE_SUSPENDED) {
			*resume_to = state;
		}
		next = DEV_STATE_SUSPENDED;
		break;
	case USBD_MSG_RESUME:
		if (state == DEV_STATE_SUSPENDED) {
			next = *resume_to;
		}
		break;
	case USBD_MSG_VBUS_REMOVED:
		/*
		 * Without VBUS no host is attached. Where the image disables the
		 * device, usbd_disable() also drops the configuration, and it
		 * sends no message of its own for that.
		 */
		next = DEV_STATE_UNCONFIGURED;
		break;
	default:
		/* The other events leave the state as it is. */
		break;
	}

	return next;
}

static const char *event_name(enum usbd_msg_type type)
{
	const char *name;

	switch (type) {
	case USBD_MSG_VBUS_READY:
		name = "vbus_ready";
		break;
	case USBD_MSG_VBUS_REMOVED:
		name = "vbus_removed";
		break;
	case USBD_MSG_RESUME:
		name = "resume";
		break;
	case USBD_MSG_SUSPEND:
		name = "suspend";
		break;
	case USBD_MSG_RESET:
		name = "reset";
		break;
	case USBD_MSG_CONFIGURATION:
		name = "configuration";
		break;
	case USBD_MSG_UDC_ERROR:
		name = "udc_error";
		break;
	case USBD_MSG_STACK_ERROR:
		name = "stack_error";
		break;
	default:
		name = "other";
		break;
	}

	return name;
}

static const char *state_name(enum dev_state state)
{
	const char *name;

	switch (state) {
	case DEV_STATE_CONFIGURED:
		name = "configured";
		break;
	case DEV_STATE_SUSPENDED:
		name = "suspended";
		break;
	default:
		name = "unconfigured";
		break;
	}

	return name;
}

/* Full duty is a constant level, so the LED adds no switching to a measurement. */
static int led_put(const struct pwm_dt_spec *led, bool on)
{
	return pwm_set_pulse_dt(led, on ? led->period : 0U);
}

/*
 * One colour at a time, since both together draw more than the LED's share of
 * the current, and an error wins: everything off while suspended, after an
 * error too; otherwise red once an error has occurred, until the next start,
 * green while configured without one, and off in every other state. Everything
 * stays off without CONFIG_BRINGUP_USB_DEVICE_LED. The one LED of a board
 * without green shows the state alone.
 */
static void led_show(enum dev_state state, bool error)
{
	bool shown = IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_LED);
	bool configured = shown && (state == DEV_STATE_CONFIGURED);
	bool failed = shown && error && (state != DEV_STATE_SUSPENDED);
	int ret;

	if (!HAS_LED || !led_usable) {
		return;
	}

	if (HAS_GREEN) {
		/*
		 * Green first, so that it is off before red comes on. An error
		 * lasts until the next start: green comes on only while red is off.
		 */
		ret = led_put(&green, configured && !error);
		if (ret == 0) {
			ret = led_put(&red, failed);
		}
	} else {
		ret = led_put(&red, configured);
	}

	/* The lines have no field for it: the LED stops, the lines go on. */
	if (ret != 0) {
		led_usable = false;
	}
}

int main(void)
{
	enum dev_state state = DEV_STATE_UNCONFIGURED;
	enum dev_state resume_to = DEV_STATE_UNCONFIGURED;
	struct usb_event event;
	bool vbus_wait;
	bool reported = false;
	bool error;
	int init_err;

	/* Before anything else, so that the pull-up on D+ comes as early as it can. */
	init_err = setup_device();

	/* The controllers of the boards here cannot detect VBUS: they are enabled at once. */
	vbus_wait = (init_err == 0) && usbd_can_detect_vbus(&bringup_usbd);
	error = (init_err != 0);

	if (!vbus_wait) {
		error = (enable_and_report(init_err) != 0);
		reported = true;
	}

	led_usable = HAS_LED && pwm_is_ready_dt(&red) && (!HAS_GREEN || pwm_is_ready_dt(&green));
	led_show(state, error);

	while (true) {
		if (k_msgq_get(&usb_events, &event, K_FOREVER) != 0) {
			continue;
		}

		if (vbus_wait && (follow_vbus(event.type, &reported) != 0)) {
			error = true;
		}

		if ((event.type == USBD_MSG_UDC_ERROR) || (event.type == USBD_MSG_STACK_ERROR)) {
			error = true;
		}

		state = state_after(state, &resume_to, &event);

		printk("usb_device: t_ms=%lld event=%s status=%d state=%s dropped=%ld\n",
		       event.t_ms, event_name(event.type), event.status, state_name(state),
		       atomic_get(&dropped));

		led_show(state, error);

		if (IS_ENABLED(CONFIG_BRINGUP_USB_DEVICE_SUSPEND_PROBE) &&
		    (state == DEV_STATE_SUSPENDED)) {
			probe_run(&usb_events);
		}
	}

	return 0;
}
