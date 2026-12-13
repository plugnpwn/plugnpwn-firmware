/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The start-up flow, whole, on Zephyr's virtual controller pair. The test is
 * the host, the card is a disk of the test and the status LED a fake that
 * records its changes. The flow runs in a thread of its own, as main() runs
 * it in the product.
 *
 * Each case runs in an image of its own, chosen by a Kconfig option of the
 * test: the flow keeps static state, and the early connect comes once per
 * boot. Every case ends with the device off the bus and nothing queued.
 *
 * Where a test vector of the interpreter has the payload's source, the image
 * is that vector's; the others follow the interpreter's image format, with
 * their PnP Script source above them.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/ztest.h>

#include <plugnpwn/status_led.h>
#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>

#include "disk.h"
#include "fake_led.h"
#include "host.h"
#include "start.h"

/* As the product's main thread: the flow runs on it, and so do the wraps of the test. */
#define FLOW_STACK_SIZE CONFIG_MAIN_STACK_SIZE
#define FLOW_PRIO       K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY)

/* No report earlier than this after the keyboard joins the configuration. */
#define HOLD_OFF_MS 1000

/* The host waits this long for the first data packet of a request. */
#define REQUEST_ANSWER_MS 500

/* The LED's refresh period, and the blink periods of its patterns. */
#define LED_REFRESH_MS 20
#define LED_2HZ_MS     500
#define LED_4HZ_MS     250
#define LED_5HZ_MS     200
/* Injecting ends one blink period after the last report. */
#define LED_TAIL_MS    250

/* How late an event that the flow times may come: a few refreshes. */
#define LATE_MS 60

/* How long a slow card takes to initialise: longer than every deadline. */
#define SLOW_INIT_MS 2500

/* The host-side stop shows each of its two colours this long. */
#define LED_TURN_MS 500

/*
 * How far the host's record of an event may lag the flow's own time: a tick,
 * and two frames of the virtual bus for the answer to a request.
 */
#define HOST_LAG_MS 30

/* How long the host polls for a report that must not come. */
#define QUIET_MS 500

/*
 * A key stroke's next report is submitted within this time of the one before:
 * the key-down time or the gap, 5 ms each, rounded up to the next tick.
 */
#define STROKE_NEXT_MS 30

/* A configuration this long after the first presentation comes shortly before its time-out. */
#define LATE_CONFIGURE_MS (CONFIG_PNP_START_ENUM_TIMEOUT_MS - 200)

/*
 * While the flow's thread is held in the keyboard wait, the host configures
 * the keyboard and resets the bus this long after the first presentation, and
 * the thread wakes at twice that: both well inside the time-out.
 */
#define HELD_JOIN_MS (CONFIG_PNP_START_ENUM_TIMEOUT_MS / 4)
#define HELD_WAKE_MS (2 * HELD_JOIN_MS)

/* A suspend shorter than the limit, and one that ends after the stop at the limit has shown. */
#define SUSPEND_SHORT_MS (CONFIG_PNP_SUSPEND_LIMIT_MS / 2)
#define SUSPEND_LONG_MS  (CONFIG_PNP_SUSPEND_LIMIT_MS + 500)

/*
 * How late the stop at the suspend limit may show: the flow reads the bus
 * state every 10 ms and the LED refreshes every 20 ms, each rounded up to ticks.
 */
#define SUSPEND_LATE_MS 100

BUILD_ASSERT(SUSPEND_LONG_MS > (CONFIG_PNP_SUSPEND_LIMIT_MS + SUSPEND_LATE_MS),
	     "the long suspend must outlast the stop");

/* The strings of the default keyboard. */
#define DEFAULT_NAME   "USB Input Device"
#define DEFAULT_SERIAL "111111111111"

#define REPORT_SIZE 8U

/* clang-format off */
/* Vector first/string-hello: STRING Hello */
static const uint8_t image_hello[] = {
	0x0b, 0x02, 0x08, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0x12, 0x00,
};

/* What the host receives for it: an upper-case letter takes four reports, a lower-case one two. */
static const uint8_t reports_hello[][REPORT_SIZE] = {
	{0x02}, {0x02, 0x00, 0x0b}, {0x02}, {0x00},
	{0x00, 0x00, 0x08}, {0x00},
	{0x00, 0x00, 0x0f}, {0x00},
	{0x00, 0x00, 0x0f}, {0x00},
	{0x00, 0x00, 0x12}, {0x00},
};

/* The index of the e's key-down report in reports_hello: the H takes the four before it. */
#define HELLO_E_DOWN 4U

/*
 * ATTACKMODE HID VID_1209 PID_0001 MAN_Test PROD_Kbd SERIAL_42
 * STRING Hi
 */
static const uint8_t image_statement[] = {
	/* The pool: the two ids as written, then the characters of the strings. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x54, 0x00, 0x65, 0x00, 0x73, 0x00, 0x74, 0x00,
	0x4b, 0x00, 0x62, 0x00, 0x64, 0x00, 0x34, 0x00, 0x32, 0x00, 0xe8, 0xe8,
	/* The statement, with its parts as register numbers. */
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02,
	0xf9, 0xf9, 0x00, 0x03, 0x00, 0x04, 0x00, 0x05, 0x00, 0x06, 0xf9, 0xf9,
	0xfa, 0xfa, 0x00, 0x07, 0x00, 0x08, 0x00, 0x09, 0xfa, 0xfa,
	0xfb, 0xfb, 0x00, 0x0a, 0x00, 0x0b, 0xfb, 0xfb, 0xf1, 0xf1,
	/* H with the shift, then i. */
	0x0b, 0x02, 0x0c, 0x00,
};

static const uint8_t reports_hi[][REPORT_SIZE] = {
	{0x02}, {0x02, 0x00, 0x0b}, {0x02}, {0x00},
	{0x00, 0x00, 0x0c}, {0x00},
};

/* A copy of image_statement cut inside its pool: the pool never closes. */
#define UNCLOSED_LEN 8U

/*
 * ATTACKMODE HID VID_1209 PID_0001
 * VAR $K = ( $_CURRENT_VID - 0x08F5 )
 * INJECT_VAR $K
 * $K = ( $_CURRENT_PID - 0x00E2 )
 * INJECT_VAR $K
 *
 * The statement as vector v1/attackmode-identifiers lays it out. The payload
 * reads the ids in their register form, 0x0912 and 0x0100: the differences are
 * usage 29, the key z, and usage 30, the key 1.
 */
static const uint8_t image_id_literal[] = {
	/* The pool: the two ids as written, $K, then the two constants. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x00, 0xf5, 0x08, 0xe2, 0x00, 0xe8, 0xe8,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	/* The reserved variables by their ids, 0x429B and 0x429C. */
	0xe8, 0x01, 0x00, 0x03, 0x9b, 0x42, 0x00, 0x04, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x03,
	0xe8, 0x01, 0x00, 0x03, 0x9c, 0x42, 0x00, 0x05, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x03,
};

static const uint8_t reports_z1[][REPORT_SIZE] = {
	{0x00, 0x00, 0x1d}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
};

/*
 * VAR $V = 0x0912
 * VAR $P = 0x0100
 * ATTACKMODE HID VID_$V PID_$P
 *
 * The layout of vector v1/attackmode-variable-identifiers. A variable's value
 * is presented with its bytes swapped, so this enumerates as 1209:0001.
 */
static const uint8_t image_id_variable[] = {
	0xe8, 0xe8, 0x00, 0x00, 0x12, 0x09, 0x00, 0x00, 0x00, 0x01, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xe8, 0x01, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x03, 0xf1, 0xf1,
};

/*
 * ATTACKMODE OFF
 * ATTACKMODE HID
 * STRING Hi
 *
 * The statements as vectors first/mode-off and first/mode-hid write them.
 */
static const uint8_t image_leading_off[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf1, 0xf1, 0xf1, 0xf1, 0x0b, 0x02, 0x0c, 0x00,
};

/*
 * STRING a
 * ATTACKMODE OFF
 * STRING b
 * ATTACKMODE HID
 * STRING c
 */
static const uint8_t image_mid_off[] = {
	0x04, 0x00, 0xf0, 0xf0, 0xf0, 0xf0, 0x05, 0x00, 0xf1, 0xf1, 0xf1, 0xf1, 0x06, 0x00,
};

static const uint8_t reports_a[][REPORT_SIZE] = {{0x00, 0x00, 0x04}, {0x00}};
static const uint8_t reports_b[][REPORT_SIZE] = {{0x00, 0x00, 0x05}, {0x00}};
static const uint8_t reports_c[][REPORT_SIZE] = {{0x00, 0x00, 0x06}, {0x00}};

/* Vector first/mode-storage: ATTACKMODE STORAGE */
static const uint8_t image_storage[] = {
	0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * ATTACKMODE HID STORAGE
 * VAR $K = ( $_CURRENT_ATTACKMODE + 29 )
 * INJECT_VAR $K
 *
 * The statement as vector first/mode-hid-storage writes it. Usage 29 is the
 * key z and usage 30 the key 1, so the key shows the mode that the payload reads.
 */
static const uint8_t image_hid_storage[] = {
	/* The pool: $K, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0x1d, 0x00, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	/* The reserved variable by its id, 0x42A0. */
	0xe8, 0x01, 0x00, 0x01, 0xa0, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
};

static const uint8_t reports_1[][REPORT_SIZE] = {{0x00, 0x00, 0x1e}, {0x00}};

/*
 * STRING a
 * DELAY 500
 * VAR $K = ( $_CAPSLOCK_ON + 30 )
 * INJECT_VAR $K
 *
 * The delay as in image_delay. Usage 30 is the key 1 and usage 31 the key 2,
 * so the key shows the Caps Lock state that the payload reads.
 */
static const uint8_t image_caps_read[] = {
	/* The pool: $K, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0x1e, 0x00, 0xe8, 0xe8,
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5,
	/* The reserved variable by its id, 0x4290. */
	0xe8, 0x01, 0x00, 0x01, 0x90, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
};

/*
 * HOLD a
 * ATTACKMODE STORAGE
 *
 * HOLD as vector v1/hold-release-key writes it.
 */
static const uint8_t image_storage_held[] = {
	0xff, 0xf8, 0x04, 0x00, 0xf2, 0xf2, 0xf2, 0xf2,
};

/* The held key, then the empty report of the early end. */
static const uint8_t reports_held[][REPORT_SIZE] = {{0x00, 0x00, 0x04}, {0x00}};

/*
 * STRING Hi
 * WAIT_FOR_BUTTON_PRESS
 *
 * The wait as vector first/wait-button writes it: an instruction that this
 * firmware lacks.
 */
static const uint8_t image_unsupported[] = {
	0x0b, 0x02, 0x0c, 0x00, 0xea, 0xea,
};

/* The text, then the empty report with which the machine ends at the wait. */
static const uint8_t reports_unsupported[][REPORT_SIZE] = {
	{0x02}, {0x02, 0x00, 0x0b}, {0x02}, {0x00},
	{0x00, 0x00, 0x0c}, {0x00},
	{0x00},
};

/*
 * HOLD a
 * HOLD b
 */
static const uint8_t image_holds[] = {
	0xff, 0xf8, 0x04, 0x00, 0xff, 0xf8, 0x05, 0x00,
};

/* A copy of image_holds cut inside the second HOLD: its key never comes. */
#define HOLDS_CUT_LEN 6U

/*
 * STRING a
 * DELAY 500
 * STRING b
 *
 * The delay in units of up to 255 ms, as vector first/delay1000 has it.
 */
static const uint8_t image_delay[] = {
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0x05, 0x00,
};

/* The delay of image_delay. */
#define DELAY_MS 500

static const uint8_t reports_ab[][REPORT_SIZE] = {
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x05}, {0x00},
};

/*
 * HOLD a
 * VAR $D = 2000
 * DELAY $D
 * STRING b
 *
 * The variable and its delay as vector v1/delay-var writes them: the whole
 * delay is one step of the machine.
 */
static const uint8_t image_hold_delay[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xd0, 0x07, 0xe8, 0xe8,
	0xff, 0xf8, 0x04, 0x00,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x05, 0x00,
};

/* The delay of image_hold_delay. */
#define DELAY_LONG_MS 2000

/*
 * LED_OFF
 * DELAY 500
 * ATTACKMODE STORAGE
 *
 * LED_OFF as vector first/leds writes it, the statement as vector first/mode-storage.
 */
static const uint8_t image_off_storage[] = {
	0xea, 0xed, 0x00, 0xff, 0x00, 0xf5, 0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * LED_OFF
 * STRING a
 */
static const uint8_t image_off_a[] = {
	0xea, 0xed, 0x04, 0x00,
};

/*
 * HOLD a
 * HOLD b
 * HOLD c
 */
static const uint8_t image_holds3[] = {
	0xff, 0xf8, 0x04, 0x00, 0xff, 0xf8, 0x05, 0x00, 0xff, 0xf8, 0x06, 0x00,
};

/* A copy of image_holds3 cut inside the third HOLD: the payload ends early there. */
#define HOLDS3_CUT_LEN 10U

/*
 * LED_R
 * DELAY 500
 * STRING a
 * DELAY 500
 * STRING b
 *
 * LED_R as vector first/leds writes it, the delays as in image_delay.
 */
static const uint8_t image_red_strokes[] = {
	0xec, 0xed, 0x00, 0xff, 0x00, 0xf5, 0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0x05, 0x00,
};

/*
 * STRING a
 * LED_R
 */
static const uint8_t image_a_red[] = {
	0x04, 0x00, 0xec, 0xed,
};

/*
 * DISABLE_SYSTEM_LEDS
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING a
 *
 * DISABLE_SYSTEM_LEDS as vector v1/device-buttons-leds writes it, the
 * statement as in image_id_literal.
 */
static const uint8_t image_system_off[] = {
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0x02, 0xed,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * $_INJECTING_LEDS_ENABLED = FALSE
 * STRING a
 * DELAY 500
 * STRING b
 *
 * The write as vector v1/reserved-writes writes one to another LED flag: the
 * variable and FALSE by their words, 0x4288 and 0x4267.
 */
static const uint8_t image_injecting_off[] = {
	0xe8, 0x01, 0x88, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0x05, 0x00,
};

/* RESTART_PAYLOAD, as vector v1/device-storage-payload writes it. */
static const uint8_t image_restart[] = {
	0xea, 0xf1,
};
/* clang-format on */

/* A payload file one unit longer than the card buffer: the card library reads none of it. */
static const uint8_t image_big[CONFIG_PNP_CARD_BUFFER_SIZE + 2] = {0};

/* A suspend that a bus reset ends after the delay of image_delay, and before the limit. */
#define SUSPEND_RESET_MS ((DELAY_MS + CONFIG_PNP_SUSPEND_LIMIT_MS) / 2)

BUILD_ASSERT(DELAY_LONG_MS > (SUSPEND_LONG_MS + LATE_MS), "the host must return inside the delay");
BUILD_ASSERT((SUSPEND_RESET_MS > (DELAY_MS + 100)) &&
		     (SUSPEND_RESET_MS < (CONFIG_PNP_SUSPEND_LIMIT_MS - 100)),
	     "the reset must come after the delay and before the limit");

/* The ids of the identities of the test: the public test pair of pid.codes. */
#define TEST_VID 0x1209U
#define TEST_PID 0x0001U

static K_THREAD_STACK_DEFINE(flow_stack, FLOW_STACK_SIZE);
static struct k_thread flow_thread;
static bool flow_started;
static enum pnp_start_end flow_end;
static int64_t flow_start_ms;
static int64_t flow_end_ms;

static struct usb_device_descriptor desc;

static void flow_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	flow_end = pnp_start_run(fake_led_output);
	flow_end_ms = k_uptime_get();
}

static void flow_start(void)
{
	flow_start_ms = k_uptime_get();
	flow_started = true;
	(void)k_thread_create(&flow_thread, flow_stack, K_THREAD_STACK_SIZEOF(flow_stack),
			      flow_entry, NULL, NULL, NULL, FLOW_PRIO, 0, K_NO_WAIT);
	(void)k_thread_name_set(&flow_thread, "flow");
}

static enum pnp_start_end flow_join(k_timeout_t timeout)
{
	zassert_ok(k_thread_join(&flow_thread, timeout), "the flow did not end");

	return flow_end;
}

/* The flow has not returned: it waits for the host, or sleeps. */
static bool flow_running(void)
{
	return k_thread_join(&flow_thread, K_NO_WAIT) == -EBUSY;
}

/* The flow starts, and the host has a request kept before the card's result. */
static void flow_start_kept(void)
{
	flow_start();
	host_keep_request();
	disk_open_gate();
}

static void check_disconnects(uint32_t early, uint32_t disables)
{
	struct host_disconnects d;

	host_disconnects(&d);
	zassert_equal(d.early, early, "%u early disconnects", d.early);
	zassert_equal(d.disables, disables, "%u disables", d.disables);
	zassert_false(d.stuck, "a transfer that a wrap took back did not come back");
}

/* The LED holds one colour, without a change, from @p from_ms on. */
static void check_led_solid(enum pnp_status_led_colour colour, int64_t from_ms)
{
	struct fake_led_event events[4];
	bool red;
	bool green;
	size_t n;

	k_sleep(K_TIMEOUT_ABS_MS(from_ms + 1000));
	fake_led_state(&red, &green);
	zassert_equal(red, colour == PNP_STATUS_LED_RED, "red is %s", red ? "on" : "off");
	zassert_equal(green, colour == PNP_STATUS_LED_GREEN, "green is %s", green ? "on" : "off");
	n = fake_led_events(from_ms, events, ARRAY_SIZE(events));
	zassert_equal(n, 0U, "the LED changed %lld ms after the flow's end",
		      (n > 0U) ? (events[0].ms - from_ms) : 0);
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
}

/*
 * Between @p from_ms and @p to_ms the green half never lights, and the red
 * half turns on once per @p period_ms, at least @p min_on times. The
 * renderer's start turns both halves off.
 */
static void check_led_red_blink(int64_t from_ms, int64_t to_ms, int64_t period_ms, size_t min_on)
{
	struct fake_led_event events[64];
	const size_t n = fake_led_events(from_ms, events, ARRAY_SIZE(events));
	int64_t last_on = -1;
	size_t on = 0U;

	for (size_t i = 0U; (i < n) && (events[i].ms < to_ms); i++) {
		if (events[i].colour == PNP_STATUS_LED_GREEN) {
			zassert_false(events[i].on, "green lit at %lld ms", events[i].ms);
			continue;
		}

		if (!events[i].on) {
			continue;
		}

		if (last_on >= 0) {
			zassert_within(events[i].ms - last_on, period_ms, LED_REFRESH_MS,
				       "red on after %lld ms", events[i].ms - last_on);
		}

		last_on = events[i].ms;
		on++;
	}

	zassert_true(on >= min_on, "red turned on %zu times", on);
}

/* The LED shows @p colour, without a change, from @p from_ms until @p to_ms. */
static void check_led_steady(enum pnp_status_led_colour colour, int64_t from_ms, int64_t to_ms)
{
	struct fake_led_event event;
	bool red;
	bool green;

	zassert_true(to_ms > from_ms, "no time from %lld ms to %lld ms", from_ms, to_ms);
	fake_led_state_at(from_ms, &red, &green);
	zassert_equal(red, colour == PNP_STATUS_LED_RED, "red is %s at %lld ms", red ? "on" : "off",
		      from_ms);
	zassert_equal(green, colour == PNP_STATUS_LED_GREEN, "green is %s at %lld ms",
		      green ? "on" : "off", from_ms);
	if (fake_led_events(from_ms + 1, &event, 1U) == 1U) {
		zassert_true(event.ms >= to_ms, "the LED changed at %lld ms, before %lld ms",
			     event.ms, to_ms);
	}
}

/*
 * A stroke whose first report the host received at @p first_ms: injecting
 * blinks green at 4 Hz over the payload's @p colour, which shows again once
 * injecting's tail has passed. The tail runs from the stroke's last report.
 */
static void check_led_flicker(enum pnp_status_led_colour colour, int64_t first_ms)
{
	const int64_t green = fake_led_first_on(PNP_STATUS_LED_GREEN, first_ms - LED_REFRESH_MS);
	const int64_t back = fake_led_first_on(colour, first_ms);
	const int64_t tail_end = first_ms + STROKE_NEXT_MS + LED_TAIL_MS;
	struct fake_led_event event;

	TC_PRINT("stroke at %lld ms: green at %lld ms, the colour again at %lld ms\n", first_ms,
		 green, back);
	zassert_between_inclusive(green, first_ms - LED_REFRESH_MS, first_ms + LATE_MS,
				  "green at %lld ms, the stroke at %lld ms", green, first_ms);

	/* Half a blink period later, the green half goes dark, and the colour stays off. */
	zassert_equal(fake_led_events(green + 1, &event, 1U), 1U, "the green half stayed lit");
	zassert_true((event.colour == PNP_STATUS_LED_GREEN) && !event.on,
		     "a change of the %s half at %lld ms",
		     (event.colour == PNP_STATUS_LED_RED) ? "red" : "green", event.ms);
	zassert_within(event.ms - green, LED_4HZ_MS / 2, LED_REFRESH_MS,
		       "the green half went dark after %lld ms", event.ms - green);

	zassert_between_inclusive(back, first_ms + LED_TAIL_MS, tail_end + LATE_MS,
				  "the colour again at %lld ms, the stroke at %lld ms", back,
				  first_ms);
}

/* The invalid indication: red blinking at 2 Hz, from the flow's end on. */
static void check_led_invalid(void)
{
	k_sleep(K_TIMEOUT_ABS_MS(flow_end_ms + 1600));
	check_led_red_blink(flow_end_ms, INT64_MAX, LED_2HZ_MS, 3U);
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
}

/* The device descriptor that the host read last is the identity's. */
static void check_desc(uint16_t vid, uint16_t pid, const char *manufacturer, const char *product,
		       const char *serial)
{
	zassert_equal(sys_le16_to_cpu(desc.idVendor), vid, "idVendor 0x%04x",
		      sys_le16_to_cpu(desc.idVendor));
	zassert_equal(sys_le16_to_cpu(desc.idProduct), pid, "idProduct 0x%04x",
		      sys_le16_to_cpu(desc.idProduct));
	host_check_strings(&desc, manufacturer, product, serial);
}

static void check_desc_default(void)
{
	check_desc(CONFIG_PNP_USB_DEFAULT_VID, CONFIG_PNP_USB_DEFAULT_PID, DEFAULT_NAME,
		   DEFAULT_NAME, DEFAULT_SERIAL);
}

/* The kept request is answered with the device descriptor of the identity. */
static void check_identity(uint16_t vid, uint16_t pid, const char *manufacturer,
			   const char *product, const char *serial)
{
	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc(vid, pid, manufacturer, product, serial);
	host_configure();
}

static void check_identity_default(void)
{
	check_identity(CONFIG_PNP_USB_DEFAULT_VID, CONFIG_PNP_USB_DEFAULT_PID, DEFAULT_NAME,
		       DEFAULT_NAME, DEFAULT_SERIAL);
}

/*
 * The text arrives, and no report since the configuration was submitted, or
 * received, earlier than the hold-off allows. The host receives a report only
 * when it polls, so the submit tells the flow's own time.
 */
static void check_typed(const uint8_t (*expected)[REPORT_SIZE], size_t count)
{
	const struct host_report *reports;
	int64_t submitted;
	int64_t since;

	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	host_clear_reports();
	zassert_ok(host_poll(count, k_uptime_get() + 5000), "the text did not arrive");
	zassert_equal(host_reports(&reports), count);

	submitted = host_first_submit_ms(since);
	TC_PRINT("keyboard configured at %lld ms, first report at %lld ms\n", since, reports[0].ms);
	TC_PRINT("first report since then submitted at %lld ms\n", submitted);
	zassert_true(submitted >= 0, "no report submitted since the configuration");
	zassert_true(submitted >= (since + HOLD_OFF_MS),
		     "a report was submitted %lld ms after the configuration", submitted - since);
	zassert_true(reports[0].ms >= (since + HOLD_OFF_MS),
		     "the first report came %lld ms after the configuration",
		     reports[0].ms - since);
	for (size_t i = 0U; i < count; i++) {
		zassert_mem_equal(reports[i].data, expected[i], REPORT_SIZE, "report %zu", i);
	}
}

/*
 * The payload ran to its end, and the LED holds @p colour once injecting's
 * tail has passed. The test then takes the keyboard off the bus. The flow
 * disconnected the early connect @p early times and disabled the stack
 * @p disables times.
 */
static void check_end(enum pnp_status_led_colour colour, uint32_t early, uint32_t disables)
{
	int64_t since;

	zassert_equal(flow_join(K_SECONDS(5)), PNP_START_COMPLETE, "the flow ended with %d",
		      flow_end);

	/* No step, and no return of a statement, within the hold-off. */
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	zassert_true(flow_end_ms >= (since + HOLD_OFF_MS),
		     "the payload ended %lld ms after the configuration", flow_end_ms - since);
	check_led_solid(colour, flow_end_ms + LED_TAIL_MS + LATE_MS);
	host_down();
	check_disconnects(early, disables + 1U);
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

/* The payload ran to its end without an LED command: idle green. */
static void check_complete(uint32_t early, uint32_t disables)
{
	check_end(PNP_STATUS_LED_GREEN, early, disables);
}

/* No report follows the @p count received since host_clear_reports(). */
static void check_no_more_reports(size_t count)
{
	zassert_equal(host_poll(count + 1U, k_uptime_get() + QUIET_MS), -ETIMEDOUT,
		      "a report came after the last one expected");
}

/*
 * The early end: the flow returns, the keyboard stays configured on the bus,
 * and the invalid indication latches. The test then takes the keyboard off.
 */
static void check_early_end(void)
{
	zassert_equal(flow_join(K_SECONDS(5)), PNP_START_EARLY_END, "the flow ended with %d",
		      flow_end);
	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard left the configuration");
	check_disconnects(0U, 0U);
	check_led_invalid();
	host_down();
	check_disconnects(0U, 1U);
}

/* The host-side stop: red and green in turn, half a second each, from @p from_ms on. */
static void check_led_host_stop(int64_t from_ms)
{
	struct fake_led_event events[64];
	enum pnp_status_led_colour last = PNP_STATUS_LED_OFF;
	int64_t last_on = -1;
	size_t on = 0U;
	size_t n;

	k_sleep(K_TIMEOUT_ABS_MS(from_ms + (4 * LED_TURN_MS) + LATE_MS));
	n = fake_led_events(from_ms, events, ARRAY_SIZE(events));
	for (size_t i = 0U; i < n; i++) {
		if (!events[i].on) {
			continue;
		}

		if (last_on >= 0) {
			zassert_not_equal(events[i].colour, last, "one colour twice at %lld ms",
					  events[i].ms);
			zassert_within(events[i].ms - last_on, LED_TURN_MS, LED_REFRESH_MS,
				       "a colour after %lld ms", events[i].ms - last_on);
		}

		last = events[i].colour;
		last_on = events[i].ms;
		on++;
	}

	zassert_true(on >= 4U, "a colour came on %zu times", on);
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
}

/*
 * The give-up: the flow returns, the device stays off the bus, and the
 * host-side stop latches. The flow disabled the stack @p disables times.
 */
static void check_gave_up(uint32_t disables)
{
	zassert_equal(flow_join(K_SECONDS(3)), PNP_START_GAVE_UP, "the flow ended with %d",
		      flow_end);
	zassert_equal(host_wait_connect(K_MSEC(QUIET_MS)), -EAGAIN,
		      "the device came back after the give-up");
	check_disconnects(0U, disables);
	check_led_host_stop(flow_end_ms);
}

/*
 * The stop at the suspend limit, for a suspend from @p suspended_ms: the
 * host-side stop shows once the limit has passed. Returns the time at which
 * its red first lit.
 */
static int64_t check_stop_at_limit(int64_t suspended_ms)
{
	const int64_t limit = suspended_ms + CONFIG_PNP_SUSPEND_LIMIT_MS;
	const int64_t stop = fake_led_first_on(PNP_STATUS_LED_RED, suspended_ms);

	TC_PRINT("suspended at %lld ms, the stop shown at %lld ms\n", suspended_ms, stop);
	zassert_between_inclusive(stop, limit, limit + SUSPEND_LATE_MS,
				  "the stop shown at %lld ms, the limit at %lld ms", stop, limit);

	return stop;
}

/*
 * The flow stopped at the suspend limit: it returns, the keyboard stays
 * configured on the bus, and the host-side stop holds from @p stop_ms on. The
 * test then takes the keyboard off.
 */
static void check_suspended_end(int64_t stop_ms)
{
	zassert_equal(flow_join(K_SECONDS(3)), PNP_START_SUSPENDED, "the flow ended with %d",
		      flow_end);
	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard left the configuration");
	check_disconnects(0U, 0U);
	check_led_host_stop(stop_ms);
	host_down();
	check_disconnects(0U, 1U);
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

/* A time-out: the device leaves the bus @p after_ms after @p from_ms. */
static void check_removed_after(int64_t from_ms, int64_t after_ms)
{
	int64_t removed;

	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(from_ms + after_ms + 1000)),
		   "the device did not leave the bus");
	removed = host_removed_ms();
	TC_PRINT("removed %lld ms after %lld ms\n", removed - from_ms, from_ms);
	zassert_between_inclusive(removed - from_ms, after_ms - HOST_LAG_MS, after_ms + LATE_MS,
				  "removed %lld ms after %lld ms", removed - from_ms, from_ms);
}

/*
 * A reconnect: the default keyboard comes back after the detach time, and the
 * host enumerates it again, and configures it when @p configure is set.
 */
static void check_reconnected(bool configure)
{
	host_attach(&desc);
	zassert_true((host_connect_ms() - host_removed_ms()) >= CONFIG_PNP_USB_DETACH_MS,
		     "connected again %lld ms after the removal",
		     host_connect_ms() - host_removed_ms());
	check_desc_default();
	if (configure) {
		host_configure();
	}
}

/* An error before any identity: the kept request is never answered, and the device leaves. */
static void check_error(enum pnp_start_end end)
{
	struct pnp_usb_early_status status;

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_equal(flow_join(K_SECONDS(3)), end, "the flow ended with %d", flow_end);
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	check_disconnects(1U, 0U);
	pnp_usb_early_status(&status);
	/* Off, not claimed: the stack never took the controller over. */
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF, "early state %d", status.state);
}

static void stack_print(const struct k_thread *thread, void *user_data)
{
	size_t unused;

	ARG_UNUSED(user_data);

	if (k_thread_stack_space_get(thread, &unused) == 0) {
		TC_PRINT("stack %s: %zu of %zu bytes used\n", k_thread_name_get((k_tid_t)thread),
			 thread->stack_info.size - unused, thread->stack_info.size);
	}
}

/* The flow's thread and the card's have ended: their stacks are measured apart. */
static void stacks_print(void)
{
	size_t used;
	size_t size;

	stack_print(&flow_thread, NULL);
	if (disk_deinit_stack(&used, &size)) {
		TC_PRINT("stack card: %zu of %zu bytes used\n", used, size);
	}

	k_thread_foreach(stack_print, NULL);
}

ZTEST(start, test_default_keyboard)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_DEFAULT_KEYBOARD);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
}

ZTEST(start, test_statement_keyboard)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_STATEMENT_KEYBOARD);

	disk_prepare_volume(true, image_statement, sizeof(image_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, "Test", "Kbd", "42");
	check_typed(reports_hi, ARRAY_SIZE(reports_hi));
	check_complete(0U, 0U);
}

/* Ids written in the statement: the keyboard enumerates with them, and the payload reads them. */
ZTEST(start, test_id_literal)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_ID_LITERAL);

	disk_prepare_volume(true, image_id_literal, sizeof(image_id_literal));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_typed(reports_z1, ARRAY_SIZE(reports_z1));
	check_complete(0U, 0U);
}

ZTEST(start, test_id_variable)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_ID_VARIABLE);

	disk_prepare_volume(true, image_id_variable, sizeof(image_id_variable));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* No leading statement: the default keyboard comes first. */
	check_identity_default();

	/* The statement presents its keyboard after the detach time. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	host_attach(&desc);
	zassert_true((host_connect_ms() - host_removed_ms()) >= CONFIG_PNP_USB_DETACH_MS,
		     "connected again %lld ms after the removal",
		     host_connect_ms() - host_removed_ms());
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	check_complete(0U, 1U);
}

ZTEST(start, test_unclosed_pool)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_UNCLOSED_POOL);

	disk_prepare_volume(true, image_statement, UNCLOSED_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_INVALID);
	check_led_invalid();
}

ZTEST(start, test_no_card)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_NO_CARD);

	disk_prepare_empty();
	disk_set_init(-ENODEV, 0, true);
	flow_start_kept();

	check_error(PNP_START_NO_CARD);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);
	zassert_equal(disk_deinits(), 0U, "%u DEINITs", disk_deinits());
}

ZTEST(start, test_card_fails)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_CARD_FAILS);

	disk_prepare_empty();
	disk_set_init(-EIO, 0, true);
	flow_start_kept();

	check_error(PNP_START_NO_CARD);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);
	zassert_equal(disk_deinits(), 0U, "%u DEINITs", disk_deinits());
}

ZTEST(start, test_no_volume)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_NO_VOLUME);

	disk_prepare_empty();
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_NO_PAYLOAD);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

ZTEST(start, test_no_file)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_NO_FILE);

	disk_prepare_volume(false, NULL, 0U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_NO_PAYLOAD);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

ZTEST(start, test_odd_file)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_ODD_FILE);

	/* The first three bytes of a payload. */
	disk_prepare_volume(true, image_hello, 3U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_INVALID);
	check_led_invalid();
}

ZTEST(start, test_empty_file)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_EMPTY_FILE);

	disk_prepare_volume(true, NULL, 0U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_INVALID);
	check_led_invalid();
}

ZTEST(start, test_big_file)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_BIG_FILE);

	disk_prepare_volume(true, image_big, sizeof(image_big));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_INVALID);
	check_led_invalid();
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

/* The kept request's deadline ends the read of a slow card, ahead of the cap. */
ZTEST(start, test_kept_deadline)
{
	struct pnp_usb_early_status status;
	struct host_disconnects d;
	int64_t deadline;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_KEPT_DEADLINE);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_INIT_MS, false);
	flow_start();
	host_keep_request();

	pnp_usb_early_status(&status);
	zassert_true(status.kept && (status.kept_ms >= status.last_reset_ms),
		     "no request kept after the latest reset");
	deadline = (int64_t)status.kept_ms + REQUEST_ANSWER_MS - CONFIG_PNP_START_ANSWER_MARGIN_MS;
	zassert_true(deadline < (flow_start_ms + CONFIG_PNP_START_CARD_CAP_MS),
		     "the cap would come first");

	check_error(PNP_START_NO_CARD);
	host_disconnects(&d);
	TC_PRINT("request kept at %u ms, deadline at %lld ms, no card at %lld ms\n", status.kept_ms,
		 deadline, d.called_ms);
	zassert_between_inclusive(d.called_ms, deadline, deadline + LATE_MS,
				  "no card at %lld ms, the deadline at %lld ms", d.called_ms,
				  deadline);
	check_led_red_blink(flow_start_ms, d.called_ms - LED_REFRESH_MS, LED_5HZ_MS, 2U);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);

	/* The read ends on its own, and its result is dropped. */
	zassert_true(WAIT_FOR(disk_deinits() == 1U, 3 * USEC_PER_SEC, k_msleep(10)),
		     "the card was not released");
}

/* A request kept before the latest bus reset is stale: the cap ends the read. */
ZTEST(start, test_stale_request)
{
	struct pnp_usb_early_status status;
	struct host_disconnects d;
	int64_t cap;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_STALE_REQUEST);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_INIT_MS, false);
	flow_start();
	host_keep_request();
	host_take_back();
	host_reset();

	pnp_usb_early_status(&status);
	zassert_true(status.kept && (status.kept_ms < status.last_reset_ms),
		     "the request is not kept from before the reset");

	zassert_equal(flow_join(K_SECONDS(3)), PNP_START_NO_CARD, "the flow ended with %d",
		      flow_end);
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	check_disconnects(1U, 0U);

	/* The read starts just before the disk's initialisation. */
	host_disconnects(&d);
	cap = disk_init_ms() + CONFIG_PNP_START_CARD_CAP_MS;
	TC_PRINT("kept at %u ms, reset at %u ms, read from %lld ms, no card at %lld ms\n",
		 status.kept_ms, status.last_reset_ms, disk_init_ms(), d.called_ms);
	zassert_between_inclusive(d.called_ms, cap - 10, cap + LATE_MS,
				  "no card at %lld ms, the cap at %lld ms", d.called_ms, cap);
	check_led_red_blink(flow_start_ms, d.called_ms - LED_REFRESH_MS, LED_5HZ_MS, 5U);
	check_led_solid(PNP_STATUS_LED_RED, flow_end_ms);

	zassert_true(WAIT_FOR(disk_deinits() == 1U, 3 * USEC_PER_SEC, k_msleep(10)),
		     "the card was not released");
}

/*
 * A leading OFF takes the early connect off the bus, kept request and all.
 * The statement after it connects the stack by itself, once the detach time
 * has passed.
 */
ZTEST(start, test_leading_off)
{
	struct pnp_usb_early_status status;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LEADING_OFF);

	disk_prepare_volume(true, image_leading_off, sizeof(image_leading_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");

	host_attach(&desc);
	TC_PRINT("removed at %lld ms, connected at %lld ms\n", host_removed_ms(),
		 host_connect_ms());
	zassert_true((host_connect_ms() - host_removed_ms()) >= CONFIG_PNP_USB_DETACH_MS,
		     "connected again %lld ms after the removal",
		     host_connect_ms() - host_removed_ms());
	check_desc_default();
	host_configure();

	/* The stack took no early connect over. */
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF, "early state %d", status.state);
	zassert_equal(status.handovers, 0U, "%u hand-overs", status.handovers);

	check_typed(reports_hi, ARRAY_SIZE(reports_hi));
	check_complete(1U, 0U);
}

/*
 * OFF in mid-payload: the keyboard leaves, the reports of the payload while it
 * is away are lost, and a later statement presents it again.
 */
ZTEST(start, test_mid_off)
{
	const struct host_report *reports;
	size_t n;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_MID_OFF);

	disk_prepare_volume(true, image_mid_off, sizeof(image_mid_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* The host polls on after a: OFF takes its poll back. */
	host_clear_reports();
	zassert_equal(host_poll(ARRAY_SIZE(reports_a) + 1U, k_uptime_get() + 5000), -ECANCELED,
		      "the keyboard did not leave");
	n = host_reports(&reports);
	zassert_equal(n, ARRAY_SIZE(reports_a), "%zu reports before OFF", n);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(reports[i].data, reports_a[i], REPORT_SIZE, "report %zu", i);
	}

	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");

	/* Nothing waited for the host while the device was away: ATTACKMODE HID came at once. */
	host_attach(&desc);
	TC_PRINT("removed at %lld ms, connected at %lld ms\n", host_removed_ms(),
		 host_connect_ms());
	zassert_between_inclusive(host_connect_ms() - host_removed_ms(), CONFIG_PNP_USB_DETACH_MS,
				  CONFIG_PNP_USB_DETACH_MS + LATE_MS,
				  "connected again %lld ms after the removal",
				  host_connect_ms() - host_removed_ms());
	check_desc_default();
	host_configure();

	/* The first report after the return is c's: b's never reach the host. */
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	check_complete(0U, 1U);
}

/* ATTACKMODE STORAGE before any identity takes the INVALID path. */
ZTEST(start, test_storage_first)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_STORAGE_FIRST);

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_error(PNP_START_INVALID);
	check_led_invalid();
}

/* ATTACKMODE HID STORAGE presents the keyboard alone, and the payload reads mode 1. */
ZTEST(start, test_hid_storage)
{
	uint8_t classes[4];
	size_t n;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_HID_STORAGE);

	disk_prepare_volume(true, image_hid_storage, sizeof(image_hid_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* The statement gives no ids: the keyboard's defaults. */
	check_identity_default();
	n = host_interface_classes(classes, ARRAY_SIZE(classes));
	zassert_equal(n, 1U, "%zu interfaces", n);
	zassert_equal(classes[0], USB_BCC_HID, "interface class 0x%02x", classes[0]);

	check_typed(reports_1, ARRAY_SIZE(reports_1));
	check_complete(0U, 0U);
}

/*
 * The host turns Caps Lock on inside the payload's delay, with SET_REPORT and
 * with an output report: the keyboard keeps the LED byte, the payload still
 * reads the lock key as 0, and its next key goes out at the delay's end.
 */
ZTEST(start, test_output_report)
{
	const uint8_t both = HID_KBD_LED_NUM_LOCK | HID_KBD_LED_CAPS_LOCK;
	const struct host_report *reports;
	int64_t released;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_OUTPUT_REPORT);

	disk_prepare_volume(true, image_caps_read, sizeof(image_caps_read));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	zassert_equal(pnp_usb_keyboard_leds(), HID_KBD_LED_CAPS_LOCK, "LEDs 0x%02x",
		      pnp_usb_keyboard_leds());
	host_send_leds(both);
	zassert_true(WAIT_FOR(pnp_usb_keyboard_leds() == both, USEC_PER_SEC, k_msleep(1)),
		     "LEDs 0x%02x", pnp_usb_keyboard_leds());
	zassert_true(k_uptime_get() < (released + DELAY_MS - HOST_LAG_MS),
		     "the LEDs were sent after the delay");

	check_typed(reports_1, ARRAY_SIZE(reports_1));
	(void)host_reports(&reports);
	TC_PRINT("a up at %lld ms, the key 1 at %lld ms\n", released, reports[0].ms);
	zassert_between_inclusive(reports[0].ms - released, DELAY_MS - HOST_LAG_MS,
				  DELAY_MS + LATE_MS, "the key 1 came %lld ms after a",
				  reports[0].ms - released);
	check_complete(0U, 0U);
}

/* ATTACKMODE STORAGE while a key is held ends the payload early, with every key let go. */
ZTEST(start, test_storage_held)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_STORAGE_HELD);

	disk_prepare_volume(true, image_storage_held, sizeof(image_storage_held));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, ARRAY_SIZE(reports_held));
	check_no_more_reports(ARRAY_SIZE(reports_held));
	check_early_end();
}

/* A payload types, then reaches an instruction that this firmware lacks: the early end. */
ZTEST(start, test_unsupported_end)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_UNSUPPORTED_END);

	disk_prepare_volume(true, image_unsupported, sizeof(image_unsupported));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	/* The machine's own empty report ends it: the flow sends no second one. */
	check_typed(reports_unsupported, ARRAY_SIZE(reports_unsupported));
	check_no_more_reports(ARRAY_SIZE(reports_unsupported));
	check_early_end();
}

/* A HOLD, then one whose key unit the end of the image cuts off: the flow lets the key go. */
ZTEST(start, test_truncated_hold)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_TRUNCATED_HOLD);

	disk_prepare_volume(true, image_holds, HOLDS_CUT_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, ARRAY_SIZE(reports_held));
	check_no_more_reports(ARRAY_SIZE(reports_held));
	check_early_end();
}

/*
 * A host that enumerates the device and never configures it: two time-outs
 * reconnect, the third gives up.
 */
ZTEST(start, test_never_configured)
{
	int64_t answered;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_NEVER_CONFIGURED);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();

	/* The time-out runs from the presentation, and again from each reconnect. */
	check_removed_after(answered, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_gave_up(3U);
}

/*
 * A host that configures the keyboard shortly before the time-out: the
 * hold-off runs past it, and the device is not reconnected.
 */
ZTEST(start, test_late_configure)
{
	int64_t answered;
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LATE_CONFIGURE);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();

	k_sleep(K_TIMEOUT_ABS_MS(answered + LATE_CONFIGURE_MS));
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	TC_PRINT("answered at %lld ms, configured at %lld ms\n", answered, since);
	zassert_true(since < (answered + CONFIG_PNP_START_ENUM_TIMEOUT_MS),
		     "configured %lld ms after the answer", since - answered);

	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
}

/*
 * A configuration and a bus reset while the flow's thread is held inside the
 * keyboard wait: the thread wakes once, after both, and finds the keyboard
 * not configured. The time of the join tells the wait that the keyboard left,
 * and its time-out starts again from that wake, not from the presentation.
 */
ZTEST(start, test_configure_reset)
{
	int64_t answered;
	int64_t joined;
	int64_t resumed;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_CONFIGURE_RESET);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();

	/* By now the flow waits for the keyboard: nothing else is left for it to do. */
	k_sleep(K_TIMEOUT_ABS_MS(answered + HELD_JOIN_MS));
	k_thread_suspend(&flow_thread);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	host_reset();

	k_sleep(K_TIMEOUT_ABS_MS(answered + HELD_WAKE_MS));
	zassert_false(pnp_usb_keyboard_ready(NULL), "the reset did not end the configuration");
	resumed = k_uptime_get();
	k_thread_resume(&flow_thread);
	TC_PRINT("answered at %lld ms, joined at %lld ms, resumed at %lld ms\n", answered, joined,
		 resumed);

	/* From the presentation, the time-out would end about HELD_WAKE_MS earlier. */
	check_removed_after(resumed, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(true);
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 1U);
}

/*
 * A host that configures the keyboard and never polls it: each report that
 * it does not take is a time-out. Two reconnect, the third gives up.
 */
ZTEST(start, test_never_polled)
{
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_NEVER_POLLED);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* A report leaves at the end of the hold-off, and its time-out runs from there. */
	for (int i = 0; i < 2; i++) {
		zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
		check_removed_after(since, HOLD_OFF_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
		check_reconnected(true);
	}

	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_removed_after(since, HOLD_OFF_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_gave_up(3U);
}

/*
 * A bus reset inside the payload's delay, and a new configuration: no report
 * within one second of it, and the rest of the payload arrives.
 */
ZTEST(start, test_reset_reconfigure)
{
	const struct host_report *reports;
	int64_t first;
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_RESET_RECONFIGURE);

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_true(pnp_usb_keyboard_ready(&first), "the keyboard is not configured");
	(void)host_reports(&reports);

	host_enumerate(&desc);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	TC_PRINT("configured at %lld and %lld ms, a up at %lld ms\n", first, since,
		 reports[ARRAY_SIZE(reports_a) - 1U].ms);
	zassert_true(since > first, "the keyboard did not join a new configuration");
	/* Without the hold-off, b would go out at the delay's end. */
	zassert_true(since < (reports[ARRAY_SIZE(reports_a) - 1U].ms + DELAY_MS),
		     "configured again after the delay");

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * A bus reset inside the payload's delay, after which the host never
 * configures the keyboard again: the report's wait times out three times.
 */
ZTEST(start, test_reset_unconfigured)
{
	const struct host_report *reports;
	int64_t released;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_RESET_UNCONFIGURED);

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	host_enumerate(&desc);

	/* The report's wait begins when the delay ends, and its time-out with it. */
	check_removed_after(released, DELAY_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_gave_up(3U);
}

/* A suspend shorter than the limit in mid-payload: the payload goes on, and no report is lost. */
ZTEST(start, test_suspend_short)
{
	const struct host_report *reports;
	int64_t suspended;
	size_t n;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_SUSPEND_SHORT);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* After the H, with the e's first report queued: it leaves first after the resume. */
	check_typed(reports_hello, HELLO_E_DOWN);
	k_msleep(STROKE_NEXT_MS);
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_SHORT_MS));
	zassert_true(flow_running(), "the flow ended while the bus was suspended");
	host_resume();

	zassert_ok(host_poll(ARRAY_SIZE(reports_hello), k_uptime_get() + 5000),
		   "the text did not arrive after the resume");
	n = host_reports(&reports);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(reports[i].data, reports_hello[i], REPORT_SIZE, "report %zu", i);
	}

	check_no_more_reports(n);
	check_complete(0U, 0U);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, suspended), -1,
		      "red lit after the suspend");
}

/*
 * A suspend longer than the limit in mid-payload, which begins as soon as a
 * key has gone down: the key's release finds the bus suspended and waits for
 * the host. The stop shows at the limit, and after the resume the host
 * receives that one empty report and nothing else.
 */
ZTEST(start, test_suspend_long)
{
	const struct host_report *reports;
	int64_t suspended;
	int64_t stop;
	size_t n;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_SUSPEND_LONG);

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* The test's thread is cooperative: the bus suspends before the flow's next tick. */
	host_clear_reports();
	zassert_ok(host_poll(HELLO_E_DOWN + 1U, k_uptime_get() + 5000), "the text did not arrive");
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_LONG_MS));
	stop = check_stop_at_limit(suspended);

	/* The device stays on the bus, suspended, and the flow waits for the host's return. */
	zassert_true(flow_running(), "the flow ended while the bus was suspended");
	check_disconnects(0U, 0U);
	host_resume();

	/* The one report after the resume is the e's release, an empty report. */
	zassert_ok(host_poll(HELLO_E_DOWN + 2U, k_uptime_get() + 5000),
		   "no report after the resume");
	n = host_reports(&reports);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(reports[i].data, reports_hello[i], REPORT_SIZE, "report %zu", i);
	}

	check_no_more_reports(n);
	check_suspended_end(stop);
}

/*
 * A suspend longer than the limit while the payload sleeps in a delay with a
 * key held: the stop shows at the limit while the flow sleeps, and the
 * payload stops at its next step, at the delay's end, with the key's release.
 */
ZTEST(start, test_suspend_delay)
{
	const struct host_report *reports;
	int64_t suspended;
	int64_t stop;
	int64_t held;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_SUSPEND_DELAY);

	disk_prepare_volume(true, image_hold_delay, sizeof(image_hold_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, 1U);
	(void)host_reports(&reports);
	held = reports[0].ms;
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_LONG_MS));
	stop = check_stop_at_limit(suspended);
	zassert_true(stop < (held + DELAY_LONG_MS - HOST_LAG_MS), "the stop shown after the delay");
	zassert_true(flow_running(), "the flow ended inside its delay");

	/* The host returns inside the delay: the release waits for the delay's end. */
	host_resume();
	zassert_ok(host_poll(ARRAY_SIZE(reports_held), k_uptime_get() + 5000),
		   "the key was not let go");
	(void)host_reports(&reports);
	zassert_mem_equal(reports[1].data, reports_held[1], REPORT_SIZE,
			  "the release is not empty");
	TC_PRINT("a held at %lld ms, let go at %lld ms\n", held, reports[1].ms);
	zassert_between_inclusive(reports[1].ms - held, DELAY_LONG_MS - HOST_LAG_MS,
				  DELAY_LONG_MS + LATE_MS, "let go %lld ms after the key went down",
				  reports[1].ms - held);

	/* The payload's b never comes. */
	check_no_more_reports(ARRAY_SIZE(reports_held));
	check_suspended_end(stop);
}

/*
 * A suspend that a bus reset ends before the limit, while a report waits for
 * the host's return: the report waits for the new configuration and its
 * hold-off, and the payload goes on.
 */
ZTEST(start, test_suspend_reset)
{
	int64_t first;
	int64_t since;
	int64_t suspended;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_SUSPEND_RESET);

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_true(pnp_usb_keyboard_ready(&first), "the keyboard is not configured");

	/* The delay ends inside the suspend: b's first report finds the bus suspended. */
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_RESET_MS));
	zassert_true(flow_running(), "the flow ended while the bus was suspended");

	host_enumerate(&desc);
	zassert_false(pnp_usb_keyboard_suspended(), "the reset did not end the suspend");
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	zassert_true(since > first, "the keyboard did not join a new configuration");

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, suspended), -1,
		      "red lit after the suspend");
}

/* LED_OFF, then the early end: its red blinking shows through LED_OFF. */
ZTEST(start, test_led_off_early_end)
{
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LED_OFF_EARLY_END);

	disk_prepare_volume(true, image_off_storage, sizeof(image_off_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_early_end();

	/* Dark from LED_OFF, the first step, until the early end. */
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS,
			 flow_end_ms - LED_REFRESH_MS);
}

/*
 * LED_OFF, then the give-up: the host-side stop shows through LED_OFF. The
 * host configures the keyboard once and never polls it, and does not
 * configure it again after a reconnect.
 */
ZTEST(start, test_led_off_gave_up)
{
	struct host_disconnects d;
	int64_t since;
	int64_t stop;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LED_OFF_GAVE_UP);

	disk_prepare_volume(true, image_off_a, sizeof(image_off_a));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_removed_after(since, HOLD_OFF_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_gave_up(3U);

	/* Dark from LED_OFF until the give-up: the reconnects and their waits show nothing. */
	host_disconnects(&d);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, d.called_ms);
	stop = fake_led_first_on(PNP_STATUS_LED_RED, d.called_ms);
	zassert_between_inclusive(stop, d.called_ms, d.called_ms + LATE_MS,
				  "the stop shown at %lld ms, the give-up at %lld ms", stop,
				  d.called_ms);
}

/*
 * An early end whose release the host does not take: that is the third
 * time-out, and the flow gives up. The early end's red blinking stays. The
 * host configures the keyboard after every reconnect and never polls it.
 */
ZTEST(start, test_early_end_gave_up)
{
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_EARLY_END_GAVE_UP);

	disk_prepare_volume(true, image_holds3, HOLDS3_CUT_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* The two HOLDs: each report that the host does not take is a time-out. */
	for (int i = 0; i < 2; i++) {
		zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
		check_removed_after(since, HOLD_OFF_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
		check_reconnected(true);
	}

	/* The cut HOLD ends the payload early, and its release meets the third time-out. */
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_removed_after(since, HOLD_OFF_MS + CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	zassert_equal(flow_join(K_SECONDS(3)), PNP_START_EARLY_END, "the flow ended with %d",
		      flow_end);
	zassert_equal(host_wait_connect(K_MSEC(QUIET_MS)), -EAGAIN,
		      "the device came back after the give-up");
	check_disconnects(0U, 3U);

	/* Red blinking while the release waits, through the give-up, and after it. */
	check_led_red_blink(since + HOLD_OFF_MS, flow_end_ms, LED_2HZ_MS, 3U);
	check_led_invalid();
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
}

/*
 * A bare LED_R shows between key strokes, and injecting's green blink paints
 * over it while keys go out. The payload ends red.
 */
ZTEST(start, test_led_red_strokes)
{
	const struct host_report *reports;
	int64_t since;
	int64_t a;
	int64_t b;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LED_RED_STROKES);

	disk_prepare_volume(true, image_red_strokes, sizeof(image_red_strokes));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	(void)host_reports(&reports);
	a = reports[0].ms;
	b = reports[2].ms;

	/* No step before the hold-off has passed: LED_R and the delay come first, then a. */
	zassert_true(a >= (since + HOLD_OFF_MS + DELAY_MS - HOST_LAG_MS),
		     "a came %lld ms after the configuration", a - since);
	check_end(PNP_STATUS_LED_RED, 0U, 0U);

	/* Red from LED_R to the first stroke, and again from the end of its tail to the second. */
	check_led_steady(PNP_STATUS_LED_RED, since + HOLD_OFF_MS + LATE_MS, a - LED_REFRESH_MS);
	check_led_flicker(PNP_STATUS_LED_RED, a);
	check_led_steady(PNP_STATUS_LED_RED, a + STROKE_NEXT_MS + LED_TAIL_MS + LATE_MS,
			 b - LED_REFRESH_MS);
	check_led_flicker(PNP_STATUS_LED_RED, b);
}

/* A payload that ends on a bare LED_R stays red: an LED command leaves no idle green. */
ZTEST(start, test_led_red_end)
{
	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LED_RED_END);

	disk_prepare_volume(true, image_a_red, sizeof(image_a_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_end(PNP_STATUS_LED_RED, 0U, 0U);
}

/*
 * DISABLE_SYSTEM_LEDS hides the attack-mode change of a new identity and its
 * enumeration, and leaves idle green at the end.
 */
ZTEST(start, test_system_leds_off)
{
	int64_t since;
	int64_t connected;
	int64_t joined;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_SYSTEM_LEDS_OFF);

	disk_prepare_volume(true, image_system_off, sizeof(image_system_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* No leading statement: the default keyboard comes first. */
	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	host_attach(&desc);
	connected = host_connect_ms();
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_complete(0U, 1U);

	/* No red after the first step, and dark while the new identity waits for its hold-off. */
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, since + HOLD_OFF_MS + LATE_MS), -1,
		      "red lit after DISABLE_SYSTEM_LEDS");
	check_led_steady(PNP_STATUS_LED_OFF, connected + LATE_MS,
			 joined + HOLD_OFF_MS - LED_REFRESH_MS);
}

/*
 * FALSE on $_INJECTING_LEDS_ENABLED hides processing and injecting: the
 * payload runs and types in the dark. Idle green shows at the end.
 */
ZTEST(start, test_injecting_leds_off)
{
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_INJECTING_LEDS_OFF);

	disk_prepare_volume(true, image_injecting_off, sizeof(image_injecting_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	check_complete(0U, 0U);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS,
			 flow_end_ms - LED_REFRESH_MS);
}

/* LED_OFF, then the end: the payload types in the dark, and the end shows no idle green. */
ZTEST(start, test_led_off_end)
{
	int64_t since;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_LED_OFF_END);

	disk_prepare_volume(true, image_off_a, sizeof(image_off_a));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_end(PNP_STATUS_LED_OFF, 0U, 0U);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, k_uptime_get());
}

/* A thread below the flow's: it runs only while the flow sleeps or waits. */
#define LOW_STACK_SIZE 512
#define LOW_PRIO       K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY + 1)

/* How long the test lets a payload that only restarts run on. */
#define RESTART_RUN_MS 1000

static K_THREAD_STACK_DEFINE(low_stack, LOW_STACK_SIZE);
static struct k_thread low_thread;
static atomic_t low_runs;

static void low_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		(void)atomic_inc(&low_runs);
		k_sleep(K_TICKS(1));
	}
}

/*
 * A payload that only restarts: none of its steps waits. The flow still
 * pauses between bursts of steps, so that a thread below it runs, and the
 * payload stops at the suspend limit like any other.
 */
ZTEST(start, test_restart_only)
{
	atomic_val_t runs;
	int64_t suspended;
	int64_t since;
	int64_t stop;

	Z_TEST_SKIP_IFNDEF(CONFIG_TEST_START_RESTART_ONLY);

	disk_prepare_volume(true, image_restart, sizeof(image_restart));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");

	/* The payload runs from the end of the hold-off on: the thread starts after that. */
	k_sleep(K_TIMEOUT_ABS_MS(since + HOLD_OFF_MS + LATE_MS));
	(void)k_thread_create(&low_thread, low_stack, K_THREAD_STACK_SIZEOF(low_stack), low_entry,
			      NULL, NULL, NULL, LOW_PRIO, 0, K_NO_WAIT);
	(void)k_thread_name_set(&low_thread, "low");
	k_msleep(RESTART_RUN_MS);
	runs = atomic_get(&low_runs);
	stack_print(&low_thread, NULL);
	k_thread_abort(&low_thread);

	TC_PRINT("the thread below the flow ran %ld times in %d ms\n", (long)runs, RESTART_RUN_MS);
	zassert_true(flow_running(), "the flow ended");

	/* Nothing in the payload ends it: the suspend limit does. */
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_LONG_MS));
	stop = check_stop_at_limit(suspended);
	host_resume();
	check_suspended_end(stop);

	/* Checked last: a flow that never pauses has then ended as well. */
	zassert_true(runs > 0, "no thread below the flow ran in %d ms", RESTART_RUN_MS);
}

static void *start_setup(void)
{
	disk_register();
	host_init();

	return NULL;
}

/* After the case: nothing here asserts, as ztest stops the run on a failure in a hook. */
static void start_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (!flow_started) {
		return;
	}

	/* A case that failed may leave the flow waiting for the host. */
	if (k_thread_join(&flow_thread, K_NO_WAIT) != 0) {
		k_thread_abort(&flow_thread);
	}

	host_cleanup();
	stacks_print();
	flow_started = false;
}

ZTEST_SUITE(start, NULL, start_setup, NULL, start_after, NULL);
