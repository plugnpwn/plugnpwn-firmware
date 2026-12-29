/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The start-up flow, whole, on Zephyr's virtual controller pair. The test is
 * the host, the card is a disk of the test and the status LED a fake that
 * records its changes. The host reaches the drive with the commands of the
 * Bulk-Only Transport. The flow runs in a thread of its own, as main() runs
 * it in the product. The flow never returns: the test reads its state, and
 * waits for a state.
 *
 * Each case runs in an image of its own, chosen by a Kconfig option of the
 * test: the flow keeps static state, and the early connect comes once per
 * boot. The image registers that case alone (START_CASE), so ztest runs it
 * right after the boot and the console carries nothing of the other cases.
 * Every case ends with the device off the bus and nothing queued.
 *
 * The image holds no supervisor library: the test gives the flow its start
 * cause, a power-on unless the case sets another. The flow's thread and the
 * card worker both lend the card, and the record of each card call names the
 * thread that made it. The device's button is a device of the test, which
 * reports its key events itself: the flow's callback runs in the test's
 * thread, which preempts the flow's. The test's target chooses no entropy
 * device: the test is the flow's entropy source, which gives the same 16
 * bytes in every case, or fails where the case asks.
 *
 * Where a test vector of the interpreter has the payload's source, the image
 * is that vector's; the others follow the interpreter's image format, with
 * their PnP Script source above them.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/app_version.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/class/hid.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/ztest.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/prng.h>
#include <plugnpwn/status_led.h>
#include <plugnpwn/supervisor.h>
#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_early.h>
#include <plugnpwn/usb_keyboard.h>
#include <plugnpwn/vm.h>

#include "bot.h"
#include "disk.h"
#include "fake_button.h"
#include "fake_led.h"
#include "host.h"
#include "start.h"
#include "start_priv.h"

/* As the product's main thread: the flow runs on it, and so do the wraps of the test. */
#define FLOW_STACK_SIZE CONFIG_MAIN_STACK_SIZE
#define FLOW_PRIO       K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY)

/* No report earlier than this after the keyboard joins the first configuration. */
#define HOLD_OFF_MS 1000

/*
 * A configuration after the first adds no hold-off: a report that waits for it
 * is submitted within this time of the join.
 */
#define PROMPT_MS 200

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
 * While the flow's thread is held in the wait for the host, the host
 * configures the keyboard and resets the bus this long after the first
 * presentation, and the thread wakes at twice that: both well inside the
 * time-out.
 */
#define HELD_JOIN_MS (CONFIG_PNP_START_ENUM_TIMEOUT_MS / 4)
#define HELD_WAKE_MS (2 * HELD_JOIN_MS)

/* A suspend in mid-payload: half a second, and three seconds. */
#define SUSPEND_SHORT_MS 500
#define SUSPEND_LONG_MS  3000

/*
 * While the bus is suspended, a report's wait looks again this often: it finds
 * a resume whose message did not reach the flow.
 */
#define SUSPENDED_LOOK_MS 500

/* Longer than three enumeration time-outs. */
#define PAST_TIMEOUTS_MS ((3 * CONFIG_PNP_START_ENUM_TIMEOUT_MS) + 500)

/* How long the test waits for a state that comes at once. */
#define STATE_WAIT_MS 3000

/* How long a host leaves a report untaken where a case asks for that: longer than any pause. */
#define UNTAKEN_MS 1000

/*
 * A copy of REFUSED_PAUSE_MS of the flow's port, app/src/port.c: the flow
 * tries a refused report again within this time, or at the next tick where a
 * tick is longer; an event of the flow may end the pause sooner.
 */
#define REFUSED_PAUSE_MS 2

/* The pauses of a standstill that an event may end early: a few, though none is expected. */
#define REFUSED_EARLY_MAX 3U

/* The refused submits of image_hello that a case reads at most. */
#define HELLO_REFUSED_MAX 8U

/* The host lets the enumeration category show this long, then configures the keyboard. */
#define ENUMERATION_SHOWN_MS 1200

BUILD_ASSERT(ENUMERATION_SHOWN_MS < (CONFIG_PNP_START_ENUM_TIMEOUT_MS - LATE_MS),
	     "the host must configure the keyboard before the time-out");

/*
 * An armed device has no time-out: the host lets the enumeration category show
 * for a few blink periods, then configures the drive.
 */
#define ARMED_SHOWN_MS 1600

/*
 * After the delay of image_delay has ended with the bus suspended, the host
 * resumes the bus this long after the delay's end: just after the second look
 * of the report's wait. A wait that looked once a second would find the
 * resume only some 950 ms after it.
 */
#define RESUME_LATE_MS ((2 * SUSPENDED_LOOK_MS) + 50)

/* The strings of the default keyboard. */
#define DEFAULT_NAME   "USB Input Device"
#define DEFAULT_SERIAL "111111111111"

/*
 * Before a set whose drive is lent leaves the bus, the flow waits for a pause
 * of the host of this long, and at most this long for it.
 */
#define DRIVE_QUIET_MS       100
#define DRIVE_QUIET_LIMIT_MS 2000

/* Under the drive alone the flow looks again at least this often, in every state. */
#define DRIVE_LOOK_MS 500

/*
 * After a power-on the lend initialises the card again: the start's read is
 * the card's first initialisation, the first lend its second.
 */
#define LEND_INIT 2U

/* A lend that takes long: the card's initialisation at the lend takes this long. */
#define SLOW_LEND_MS 800

/* A lend at the configuration that takes long, and ends well inside the hold-off. */
#define LEND_LAST_INIT_MS 300

/*
 * A card call of the look that first finds the set configured, which outlasts
 * the hold-off: the card's initialisation at that call takes this long.
 */
#define PAST_HOLD_INIT_MS (HOLD_OFF_MS + 500)

/*
 * A lend of the card worker that outlasts the way of image_storage_keyboard to
 * its second statement: the start's deadline, the hold-off and the delay.
 */
#define LONG_LEND_MS 2500

/* The lends that a case reads at most: as many as the host's record keeps. */
#define LEND_RECORDS 8U

/*
 * A lend that finds the card's token held stays owed, and the flow makes it
 * again at each look: from the configuration to the end of a slow read, one
 * lend for each look and the one that succeeds.
 */
BUILD_ASSERT(((SLOW_INIT_MS / DRIVE_LOOK_MS) + 2) <= LEND_RECORDS,
	     "the lends of a slow read must fit in the host's record");

/* A call that the host has seen act is recorded within this long. */
#define CALL_RECORD_MS 1000

/* $_HOST_CONFIGURATION_REQUEST_COUNT. */
#define ID_REQUEST_COUNT 0x429FU

/* The reserved variables of the persona: $_CURRENT_VID, _PID and _ATTACKMODE. */
#define ID_CURRENT_VID        0x429BU
#define ID_CURRENT_PID        0x429CU
#define ID_CURRENT_ATTACKMODE 0x42A0U

/* $_STORAGE_ACTIVITY_TIMEOUT and $_STORAGE_ACTIVE. */
#define ID_STORAGE_TIMEOUT 0x4298U
#define ID_STORAGE_ACTIVE  0x42A4U

/* $_BUTTON_PUSH_RECEIVED. */
#define ID_BUTTON_PUSH 0x4284U

/* $_RANDOM_SEED. */
#define ID_RANDOM_SEED 0x42F2U

/*
 * While a set with the drive is configured, the host's storage countdown runs
 * from the storage time-out, 1000 ms at the start, and the transfer blink
 * lasts this long after each read or write of the host.
 */
#define STORAGE_TIMEOUT_MS 1000
#define STORAGE_TAIL_MS    200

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
 * $K = ( $_CURRENT_VID - 0x8A11 )
 * INJECT_VAR $K
 * $K = ( $_CURRENT_PID - 0xA6F3 )
 * INJECT_VAR $K
 *
 * The statement as vector first/mode-hid-storage writes it, the reserved
 * variables as in image_id_literal. Usage 29 is the key z and usage 30 the key
 * 1, so the first key shows the mode that the payload reads: usage 32, the key
 * 3, for mode 3. The statement gives no ids, and the payload reads the default
 * ones in their register form, 0x8A2E and 0xA711: the keys z and 1.
 */
static const uint8_t image_hid_storage[] = {
	/* The pool: $K, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0x1d, 0x00, 0x11, 0x8a, 0xf3, 0xa6, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	/* The reserved variables by their ids, 0x42A0, 0x429B and 0x429C. */
	0xe8, 0x01, 0x00, 0x01, 0xa0, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x00, 0x01, 0x9b, 0x42, 0x00, 0x03, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x00, 0x01, 0x9c, 0x42, 0x00, 0x04, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x01,
};

BUILD_ASSERT((CONFIG_PNP_USB_DEFAULT_VID == 0x2E8A) && (CONFIG_PNP_USB_DEFAULT_PID == 0x11A7),
	     "the constants of image_hid_storage follow the default ids");

static const uint8_t reports_1[][REPORT_SIZE] = {{0x00, 0x00, 0x1e}, {0x00}};
static const uint8_t reports_2[][REPORT_SIZE] = {{0x00, 0x00, 0x1f}, {0x00}};
static const uint8_t reports_3z1[][REPORT_SIZE] = {
	{0x00, 0x00, 0x20}, {0x00},
	{0x00, 0x00, 0x1d}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
};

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
 * STRING a
 * ATTACKMODE STORAGE
 * STRING b
 * DELAY 500
 * ATTACKMODE HID STORAGE
 * STRING c
 *
 * The statements as vectors first/mode-storage and first/mode-hid-storage
 * write them, the delay as in image_delay.
 */
static const uint8_t image_storage_reports[] = {
	0x04, 0x00, 0xf2, 0xf2, 0xf2, 0xf2, 0x05, 0x00, 0x00, 0xff, 0x00, 0xf5,
	0xf3, 0xf3, 0xf3, 0xf3, 0x06, 0x00,
};

/* The held key, then the empty report of the early end. */
static const uint8_t reports_held[][REPORT_SIZE] = {{0x00, 0x00, 0x04}, {0x00}};

/*
 * STRING Hi
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 *
 * The read as vector random/no-pool writes it: a statement that this firmware
 * cannot carry out, a read of a random key in an image without a register
 * pool.
 */
static const uint8_t image_unsupported[] = {
	0x0b, 0x02, 0x0c, 0x00, 0xe9, 0xe9, 0xfa, 0x42,
};

/* The text, then the empty report with which the machine ends at the read. */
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
 * LED_OFF
 * DELAY 500
 * HOLD
 *
 * LED_OFF as vector first/leds writes it, the delay as in image_delay. The end
 * of the image cuts off the HOLD's key unit.
 */
static const uint8_t image_off_cut_hold[] = {
	0xea, 0xed, 0x00, 0xff, 0x00, 0xf5, 0xff, 0xf8,
};

/*
 * LED_OFF
 * STRING a
 */
static const uint8_t image_off_a[] = {
	0xea, 0xed, 0x04, 0x00,
};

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

/*
 * STRING a
 * VAR $K = ( $_HOST_CONFIGURATION_REQUEST_COUNT + 29 )
 * INJECT_VAR $K
 * $_HOST_CONFIGURATION_REQUEST_COUNT = FALSE
 * ATTACKMODE HID VID_1209 PID_0001
 * $K = ( $_HOST_CONFIGURATION_REQUEST_COUNT + 29 )
 * INJECT_VAR $K
 * $_HOST_CONFIGURATION_REQUEST_COUNT = 65534
 * STRING b
 *
 * The reserved variable by its id, 0x429F, the rest as in image_hid_storage
 * and image_statement_red. Usage 29 is the key z and usage 30 the key 1, so
 * a key shows the count that the payload reads.
 */
static const uint8_t image_request_count[] = {
	/* The pool: $K, the constant, the two ids as written, then the count to write. */
	0xe8, 0xe8, 0x00, 0x00, 0x1d, 0x00, 0x12, 0x09, 0x00, 0x01, 0xfe, 0xff, 0xe8, 0xe8,
	0x04, 0x00,
	0xe8, 0x01, 0x00, 0x01, 0x9f, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x9f, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x03, 0xf6, 0xf6, 0x00, 0x04, 0xf1, 0xf1,
	0xe8, 0x01, 0x00, 0x01, 0x9f, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x9f, 0x42, 0x00, 0x05, 0x00, 0x00,
	0x05, 0x00,
};

/*
 * STRING a
 * VAR $K = ( $_HOST_CONFIGURATION_REQUEST_COUNT + 29 )
 * INJECT_VAR $K
 * $_HOST_CONFIGURATION_REQUEST_COUNT = ( $_HOST_CONFIGURATION_REQUEST_COUNT + 2 )
 * RESTART_PAYLOAD
 *
 * As image_request_count, RESTART_PAYLOAD as in image_restart.
 */
static const uint8_t image_request_restart[] = {
	/* The pool: $K, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0x1d, 0x00, 0x02, 0x00, 0xe8, 0xe8,
	0x04, 0x00,
	0xe8, 0x01, 0x00, 0x01, 0x9f, 0x42, 0x00, 0x02, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x9f, 0x42, 0x9f, 0x42, 0x00, 0x03, 0xe8, 0x02,
	0xea, 0xf1,
};

/*
 * STRING a
 * $_HOST_CONFIGURATION_REQUEST_COUNT = 7
 * ATTACKMODE HID VID_1209 PID_0001
 *
 * As image_request_count and image_statement_red.
 */
static const uint8_t image_request_arming[] = {
	/* The pool: the two ids as written, then the count to write. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x07, 0x00, 0xe8, 0xe8,
	0x04, 0x00,
	0xe8, 0x01, 0x9f, 0x42, 0x00, 0x03, 0x00, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
};

static const uint8_t reports_a1[][REPORT_SIZE] = {
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
};
static const uint8_t reports_1b[][REPORT_SIZE] = {
	{0x00, 0x00, 0x1e}, {0x00},
	{0x00, 0x00, 0x05}, {0x00},
};
static const uint8_t reports_a4[][REPORT_SIZE] = {
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x21}, {0x00},
};
static const uint8_t reports_a8[][REPORT_SIZE] = {
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x25}, {0x00},
};

/*
 * STRING a
 * DELAY 500
 * LED_R
 * STRING b
 *
 * The delay as in image_delay, LED_R as in image_red_strokes.
 */
static const uint8_t image_delay_red[] = {
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0xec, 0xed, 0x05, 0x00,
};

/*
 * STRING a
 * ATTACKMODE HID VID_1209 PID_0001
 * LED_R
 *
 * The statement as in image_system_off, LED_R as in image_red_strokes.
 */
static const uint8_t image_statement_red[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0x04, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0xec, 0xed,
};

/* A copy of image_statement_red without its LED_R: the statement is the last instruction. */
#define STATEMENT_LAST_LEN (sizeof(image_statement_red) - 2U)

/*
 * LED_OFF
 * ATTACKMODE HID VID_1209 PID_0001
 *
 * LED_OFF as in image_off_a, the statement as in image_system_off.
 */
static const uint8_t image_off_statement[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0xea, 0xed,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
};

/*
 * LED_R
 * STRING a
 * VAR $D = 3000
 * DELAY $D
 * STRING b
 *
 * The variable and its delay laid out as vector v1/delay-var writes them, with
 * a longer delay: the whole delay is one step of the machine. LED_R as in
 * image_red_strokes.
 */
static const uint8_t image_red_long_delay[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xec, 0xed,
	0x04, 0x00,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x05, 0x00,
};

/*
 * ATTACKMODE STORAGE VID_1209 PID_0001
 * VAR $A = ( $_CURRENT_ATTACKMODE + 29 )
 * VAR $B = ( $_CURRENT_VID - 0x08F5 )
 * VAR $C = ( $_CURRENT_PID - 0x00E2 )
 * ATTACKMODE OFF
 * VAR $D = ( $_CURRENT_ATTACKMODE + $_CURRENT_VID )
 * $D = ( $D + $_CURRENT_PID )
 * $D = ( $D + 4 )
 * ATTACKMODE HID
 * INJECT_VAR $A
 * INJECT_VAR $B
 * INJECT_VAR $C
 * INJECT_VAR $D
 * $A = ( $_CURRENT_ATTACKMODE + 29 )
 * INJECT_VAR $A
 *
 * The statements and the reserved variables as in image_id_literal and
 * image_hid_storage. Under the drive alone the payload reads mode 2 and the
 * ids in their register form: the keys 2, z and 1. Under OFF it reads 0 for
 * all three: the key a. Under the keyboard it reads mode 1: the key 1.
 */
static const uint8_t image_storage_registers[] = {
	/* The pool: the two ids as written, $A to $D, then the constants. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x1d, 0x00, 0xf5, 0x08, 0xe2, 0x00, 0x04, 0x00, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf2, 0xf2,
	0xe8, 0x01, 0x00, 0x03, 0xa0, 0x42, 0x00, 0x07, 0xe8, 0x02,
	0xe8, 0x01, 0x00, 0x04, 0x9b, 0x42, 0x00, 0x08, 0xe8, 0x03,
	0xe8, 0x01, 0x00, 0x05, 0x9c, 0x42, 0x00, 0x09, 0xe8, 0x03,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe8, 0x01, 0x00, 0x06, 0xa0, 0x42, 0x9b, 0x42, 0xe8, 0x02,
	0xe8, 0x01, 0x00, 0x06, 0x00, 0x06, 0x9c, 0x42, 0xe8, 0x02,
	0xe8, 0x01, 0x00, 0x06, 0x00, 0x06, 0x00, 0x0a, 0xe8, 0x02,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xe9, 0xe9, 0x00, 0x03, 0xe9, 0xe9, 0x00, 0x04, 0xe9, 0xe9, 0x00, 0x05,
	0xe9, 0xe9, 0x00, 0x06,
	0xe8, 0x01, 0x00, 0x03, 0xa0, 0x42, 0x00, 0x07, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x03,
};

static const uint8_t reports_2z1a1[][REPORT_SIZE] = {
	{0x00, 0x00, 0x1f}, {0x00},
	{0x00, 0x00, 0x1d}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
};

/*
 * ATTACKMODE STORAGE SERIAL_
 * ATTACKMODE HID SERIAL_
 * STRING a
 *
 * Each statement names the serial number, and leaves it empty.
 */
static const uint8_t image_empty_serial[] = {
	0xf2, 0xf2, 0xfb, 0xfb, 0xfb, 0xfb, 0xf2, 0xf2,
	0xf1, 0xf1, 0xfb, 0xfb, 0xfb, 0xfb, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING a
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING b
 * ATTACKMODE HID VID_1209 PID_0002
 * STRING c
 * ATTACKMODE HID STORAGE VID_1209 PID_0002
 * STRING a
 *
 * The statements as in image_id_literal.
 */
static const uint8_t image_same_persona[] = {
	/* The pool: the vendor id and the two product ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x02, 0xe8, 0xe8,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x04, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x05, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x03, 0xf1, 0xf1,
	0x06, 0x00,
	0xf3, 0xf3, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x03, 0xf3, 0xf3,
	0x04, 0x00,
};

/*
 * ATTACKMODE OFF
 * ATTACKMODE STORAGE
 *
 * The statements as vectors first/mode-off and first/mode-storage write them.
 */
static const uint8_t image_leading_off_storage[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * ATTACKMODE STORAGE
 * DELAY 500
 * ATTACKMODE HID
 * STRING a
 *
 * The statements as vectors first/mode-storage and first/mode-hid write them,
 * the delay as in image_delay.
 */
static const uint8_t image_storage_keyboard[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0x00, 0xff, 0x00, 0xf5, 0xf1, 0xf1, 0xf1, 0xf1, 0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * STRING b
 *
 * The statement as vector first/mode-hid-storage writes it.
 */
static const uint8_t image_hid_storage_b[] = {
	0xf3, 0xf3, 0xf3, 0xf3, 0x05, 0x00,
};

/*
 * VAR $D = 3000
 * ATTACKMODE STORAGE
 * DELAY $D
 *
 * The delay as in image_red_long_delay, with the pool's value.
 */
static const uint8_t image_storage_long_delay[] = {
	0xe8, 0xe8, 0xb8, 0x0b, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xe7, 0xe9, 0x00, 0x01,
};

/*
 * STRING a
 * DELAY 500
 * ATTACKMODE HID STORAGE
 * STRING b
 *
 * The delay as in image_delay, the statement as vector first/mode-hid-storage
 * writes it.
 */
static const uint8_t image_hid_storage_late[] = {
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0xf3, 0xf3, 0xf3, 0xf3, 0x05, 0x00,
};

/*
 * ATTACKMODE STORAGE
 * ATTACKMODE OFF
 *
 * The statements as vectors first/mode-storage and first/mode-off write them.
 */
static const uint8_t image_storage_off[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0xf0, 0xf0, 0xf0, 0xf0,
};

/*
 * ATTACKMODE HID VID_1209 PID_0001
 * SAVE_ATTACKMODE
 * ATTACKMODE STORAGE
 * RESTORE_ATTACKMODE
 * VAR $K = ( $_CURRENT_ATTACKMODE + 29 )
 * INJECT_VAR $K
 * $K = ( $_CURRENT_VID - 0x08F5 )
 * INJECT_VAR $K
 * $K = ( $_CURRENT_PID - 0x00E2 )
 * INJECT_VAR $K
 *
 * The save and the restore as vector slot/is-no-mode-statement writes them,
 * the rest as in image_id_literal and image_hid_storage. After the restore the
 * payload reads mode 1 and the ids of the keyboard: the keys 1, z and 1.
 */
static const uint8_t image_restore_keyboard[] = {
	/* The pool: the two ids as written, $K, then the constants. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x00, 0x1d, 0x00, 0xf5, 0x08, 0xe2, 0x00,
	0xe8, 0xe8,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0xea, 0xe9,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xeb, 0xe9,
	0xe8, 0x01, 0x00, 0x03, 0xa0, 0x42, 0x00, 0x04, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x03,
	0xe8, 0x01, 0x00, 0x03, 0x9b, 0x42, 0x00, 0x05, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x03,
	0xe8, 0x01, 0x00, 0x03, 0x9c, 0x42, 0x00, 0x06, 0xe8, 0x03,
	0xe9, 0xe9, 0x00, 0x03,
};

static const uint8_t reports_1z1[][REPORT_SIZE] = {
	{0x00, 0x00, 0x1e}, {0x00},
	{0x00, 0x00, 0x1d}, {0x00},
	{0x00, 0x00, 0x1e}, {0x00},
};

/*
 * ATTACKMODE OFF
 * SAVE_ATTACKMODE
 * ATTACKMODE HID
 * STRING a
 * RESTORE_ATTACKMODE
 * VAR $K = ( $_CURRENT_ATTACKMODE + $_CURRENT_VID )
 * $K = ( $K + $_CURRENT_PID )
 * $K = ( $K + 5 )
 * ATTACKMODE HID
 * INJECT_VAR $K
 *
 * The save and the restore as in image_restore_keyboard. Under the restored
 * OFF the payload reads 0 for all three variables: the key b.
 */
static const uint8_t image_restore_off[] = {
	/* The pool: $K, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0xe8, 0xe8,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xea, 0xe9,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
	0xeb, 0xe9,
	0xe8, 0x01, 0x00, 0x01, 0xa0, 0x42, 0x9b, 0x42, 0xe8, 0x02,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x01, 0x9c, 0x42, 0xe8, 0x02,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x02, 0xe8, 0x02,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xe9, 0xe9, 0x00, 0x01,
};

/*
 * RESTORE_ATTACKMODE
 * STRING a
 * SAVE_ATTACKMODE
 * RESTORE_ATTACKMODE
 * STRING b
 *
 * The save and the restore as in image_restore_keyboard.
 */
static const uint8_t image_restore_idle[] = {
	0xeb, 0xe9, 0x04, 0x00, 0xea, 0xe9, 0xeb, 0xe9, 0x05, 0x00,
};

/*
 * ATTACKMODE HID VID_1209 PID_0002
 * RESTORE_ATTACKMODE
 * STRING a
 * ATTACKMODE HID VID_1209 PID_0001
 * SAVE_ATTACKMODE
 * RESTART_PAYLOAD
 *
 * The statements as in image_same_persona, the save and the restore as in
 * image_restore_keyboard, RESTART_PAYLOAD as in image_restart.
 */
static const uint8_t image_slot_restart[] = {
	/* The pool: the vendor id and the two product ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x02, 0xe8, 0xe8,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x03, 0xf1, 0xf1,
	0xeb, 0xe9,
	0x04, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0xea, 0xe9,
	0xea, 0xf1,
};

/*
 * STRING a
 * HIDE_PAYLOAD
 * STRING b
 * HIDE_PAYLOAD
 * STRING c
 *
 * The statement as vector v1/device-storage-payload writes it.
 */
static const uint8_t image_hide_keyboard[] = {
	0x04, 0x00, 0xf8, 0xe9, 0x05, 0x00, 0xf8, 0xe9, 0x06, 0x00,
};

static const uint8_t reports_abc[][REPORT_SIZE] = {
	{0x00, 0x00, 0x04}, {0x00},
	{0x00, 0x00, 0x05}, {0x00},
	{0x00, 0x00, 0x06}, {0x00},
};

/*
 * ATTACKMODE OFF
 * HIDE_PAYLOAD
 * ATTACKMODE STORAGE
 *
 * The statements as vectors first/mode-off, v1/device-storage-payload and
 * first/mode-storage write them.
 */
static const uint8_t image_off_hide_storage[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf8, 0xe9, 0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * STRING a
 * DELAY 500
 * HIDE_PAYLOAD
 *
 * The delay as in image_delay, the statement as in image_hide_keyboard.
 */
static const uint8_t image_delay_hide[] = {
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0xf8, 0xe9,
};

/*
 * ATTACKMODE OFF
 * HIDE_PAYLOAD
 * ATTACKMODE HID STORAGE
 *
 * The statements as in image_off_hide_storage and image_hid_storage_b.
 */
static const uint8_t image_off_hide_both[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf8, 0xe9, 0xf3, 0xf3, 0xf3, 0xf3,
};

/*
 * ATTACKMODE OFF
 * HIDE_PAYLOAD
 * ATTACKMODE HID STORAGE
 * STRING b
 *
 * The statements as in image_off_hide_both and image_hid_storage_b.
 */
static const uint8_t image_off_hide_both_b[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf8, 0xe9, 0xf3, 0xf3, 0xf3, 0xf3, 0x05, 0x00,
};

/*
 * HIDE_PAYLOAD
 * VAR $A = 5
 * RESTORE_PAYLOAD
 * STRING a
 *
 * The statements as vector v1/device-storage-payload writes them, the store
 * as vector v1/attackmode-variable-identifiers writes it: $A is register 1.
 */
static const uint8_t image_restore_now[] = {
	/* The pool: $A, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0xe8, 0xe8,
	0xf8, 0xe9,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0x04, 0x00,
};

/*
 * ATTACKMODE OFF
 * VAR $A = 5
 * RESTORE_PAYLOAD
 * $A = 6
 * ATTACKMODE HID
 * RESTORE_PAYLOAD
 *
 * The statements and the stores as in image_restore_now.
 */
static const uint8_t image_restore_waits[] = {
	/* The pool: $A, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0x06, 0x00, 0xe8, 0xe8,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xf9, 0xe9,
};

/*
 * ATTACKMODE OFF
 * VAR $A = 5
 * RESTORE_PAYLOAD
 * $A = 6
 * HIDE_PAYLOAD
 * ATTACKMODE HID
 * RESTORE_PAYLOAD
 *
 * The statements and the stores as in image_restore_now.
 */
static const uint8_t image_hide_drops[] = {
	/* The pool: $A, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0x06, 0x00, 0xe8, 0xe8,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00,
	0xf8, 0xe9,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xf9, 0xe9,
};

/*
 * ATTACKMODE HID STORAGE
 * STRING a
 * HIDE_PAYLOAD
 * STRING b
 *
 * The statements as in image_hid_storage_b and image_hide_keyboard.
 */
static const uint8_t image_lent_hide[] = {
	0xf3, 0xf3, 0xf3, 0xf3, 0x04, 0x00, 0xf8, 0xe9, 0x05, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * STRING a
 * VAR $A = 5
 * RESTORE_PAYLOAD
 * STRING b
 *
 * The statements and the store as in image_lent_hide and image_restore_now.
 */
static const uint8_t image_lent_restore[] = {
	/* The pool: $A, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	0x04, 0x00,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0x05, 0x00,
};

/*
 * VAR $D = 3000
 * ATTACKMODE HID STORAGE
 * STRING a
 * DELAY 500
 * HIDE_PAYLOAD
 * DELAY $D
 * ATTACKMODE HID
 * STRING b
 *
 * The long delay as in image_storage_long_delay, the rest as in
 * image_lent_hide and image_delay.
 */
static const uint8_t image_lent_suspended[] = {
	0xe8, 0xe8, 0xb8, 0x0b, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0xf8, 0xe9,
	0xe7, 0xe9, 0x00, 0x01,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x05, 0x00,
};

/*
 * VAR $D = 3000
 * ATTACKMODE HID STORAGE
 * STRING a
 * DELAY 500
 * VAR $A = 5
 * RESTORE_PAYLOAD
 * DELAY $D
 * $A = 6
 * RESTORE_PAYLOAD
 * STRING b
 *
 * The statements, the delays and the stores as in image_lent_suspended and
 * image_restore_waits: $A is register 1, and $D register 4.
 */
static const uint8_t image_lent_restores[] = {
	/* The pool: $A, the constants, then $D. */
	0xe8, 0xe8, 0x00, 0x00, 0x05, 0x00, 0x06, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0xe7, 0xe9, 0x00, 0x04,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00,
	0xf9, 0xe9,
	0x05, 0x00,
};

/*
 * ATTACKMODE STORAGE
 * HIDE_PAYLOAD
 *
 * The statements as in image_off_hide_storage.
 */
static const uint8_t image_storage_hide[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0xf8, 0xe9,
};

/*
 * HIDE_PAYLOAD
 * STRING a
 *
 * The statement as in image_hide_keyboard.
 */
static const uint8_t image_hide_a[] = {
	0xf8, 0xe9, 0x04, 0x00,
};

/*
 * RESTORE_PAYLOAD
 * STRING a
 *
 * The statement as in image_restore_now.
 */
static const uint8_t image_restore_a[] = {
	0xf9, 0xe9, 0x04, 0x00,
};

/*
 * ATTACKMODE OFF
 * HIDE_PAYLOAD
 * ATTACKMODE HID
 *
 * The statements as in image_off_hide_storage and image_leading_off.
 */
static const uint8_t image_off_hide_keyboard[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf8, 0xe9, 0xf1, 0xf1, 0xf1, 0xf1,
};

/*
 * ATTACKMODE OFF
 * HIDE_PAYLOAD
 * ATTACKMODE HID
 * STRING a
 *
 * The statements as in image_off_hide_keyboard.
 */
static const uint8_t image_off_hide_keyboard_a[] = {
	0xf0, 0xf0, 0xf0, 0xf0, 0xf8, 0xe9, 0xf1, 0xf1, 0xf1, 0xf1, 0x04, 0x00,
};

/*
 * ATTACKMODE OFF
 * $A = 5
 * RESTORE_PAYLOAD
 * $A = 6
 * ATTACKMODE HID
 *
 * The code of a payload whose pool the case builds in front of it: $A, the
 * constants 5 and 6, and registers that the code never uses, too many to keep
 * behind the payload. The statements and the stores as in image_restore_waits.
 */
static const uint8_t no_room_code[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xf9, 0xe9,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00,
	0xf1, 0xf1, 0xf1, 0xf1,
};

/*
 * ATTACKMODE STORAGE
 * LED_R
 *
 * The statement as vector first/mode-storage writes it, LED_R as in
 * image_red_strokes: the payload's red shows where no category does, and no
 * idle green comes after the end.
 */
static const uint8_t image_storage_red[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0xec, 0xed,
};

/*
 * ATTACKMODE STORAGE
 * $_LED_SHOW_STORAGE_ACTIVITY = FALSE
 *
 * The write as in image_injecting_off: the variable by its word, 0x4285. The
 * idle green shows after the end.
 */
static const uint8_t image_storage_activity_off[] = {
	0xf2, 0xf2, 0xf2, 0xf2,
	0xe8, 0x01, 0x85, 0x42, 0x67, 0x42, 0x00, 0x00,
};

/*
 * ATTACKMODE STORAGE
 * LED_R
 * $_STORAGE_ACTIVITY_TIMEOUT = 3000
 *
 * As image_storage_red, the write as in image_request_count: the variable by
 * its word, 0x4298.
 */
static const uint8_t image_storage_timeout[] = {
	/* The pool: the time-out to write. */
	0xe8, 0xe8, 0xb8, 0x0b, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xec, 0xed,
	0xe8, 0x01, 0x98, 0x42, 0x00, 0x01, 0x00, 0x00,
};

/* The time-out of image_storage_timeout. */
#define TIMEOUT_WRITTEN_MS 3000

/*
 * VAR $D = 1000
 * ATTACKMODE HID
 * LED_R
 * $_STORAGE_ACTIVITY_TIMEOUT = FALSE
 * DELAY $D
 * STRING a
 * ATTACKMODE STORAGE
 * DELAY $D
 * $_STORAGE_ACTIVITY_TIMEOUT = 2000
 * DELAY $D
 * $_STORAGE_ACTIVITY_TIMEOUT = FALSE
 *
 * The delays as in image_storage_long_delay, the writes as in
 * image_storage_timeout and image_request_count.
 */
static const uint8_t image_storage_zero[] = {
	/* The pool: $D, then the time-out to write. */
	0xe8, 0xe8, 0xe8, 0x03, 0xd0, 0x07, 0xe8, 0xe8,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xec, 0xed,
	0xe8, 0x01, 0x98, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x04, 0x00,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x98, 0x42, 0x00, 0x02, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x98, 0x42, 0x67, 0x42, 0x00, 0x00,
};

/* The delays and the time-out written of image_storage_zero. */
#define ZERO_DELAY_MS   1000
#define ZERO_WRITTEN_MS 2000

/*
 * ATTACKMODE HID STORAGE
 * $_STORAGE_ACTIVITY_TIMEOUT = FALSE
 * STRING b
 *
 * The statement as in image_hid_storage_b, the write as in image_storage_zero.
 */
static const uint8_t image_storage_data_zero[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	0xe8, 0x01, 0x98, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x05, 0x00,
};

/*
 * VAR $D = 1000
 * ATTACKMODE STORAGE
 * $_STORAGE_ACTIVITY_TIMEOUT = 3000
 * DELAY $D
 * ATTACKMODE HID
 * VAR $A = $_STORAGE_ACTIVITY_TIMEOUT
 * VAR $K = ( $_STORAGE_ACTIVE + 29 )
 * INJECT_VAR $K
 * DELAY 500
 * $K = ( $A - $_STORAGE_ACTIVITY_TIMEOUT )
 * $K = ( $K + 29 )
 * INJECT_VAR $K
 * ATTACKMODE OFF
 * DELAY $D
 * ATTACKMODE HID STORAGE
 * $K = ( $_STORAGE_ACTIVE + 29 )
 * INJECT_VAR $K
 *
 * The statements, the reserved variables and the delays as in
 * image_storage_registers, image_storage_timeout and image_storage_zero, the
 * short delay as in image_delay. Usage 29 is the key z and usage 30 the key
 * 1: under the keyboard alone the payload reads no storage activity and a
 * time-out that stays, the keys z and z, and under the set of both the
 * activity, the key 1.
 */
static const uint8_t image_storage_personas[] = {
	/* The pool: $D, $A, $K, then the constants. */
	0xe8, 0xe8, 0xe8, 0x03, 0x00, 0x00, 0x00, 0x00, 0xb8, 0x0b, 0x1d, 0x00, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xe8, 0x01, 0x98, 0x42, 0x00, 0x04, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xf1, 0xf1, 0xf1, 0xf1,
	0xe8, 0x01, 0x00, 0x02, 0x98, 0x42, 0x00, 0x00,
	0xe8, 0x01, 0x00, 0x03, 0xa4, 0x42, 0x00, 0x05, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x03,
	0x00, 0xff, 0x00, 0xf5,
	0xe8, 0x01, 0x00, 0x03, 0x00, 0x02, 0x98, 0x42, 0xe8, 0x03,
	0xe8, 0x01, 0x00, 0x03, 0x00, 0x03, 0x00, 0x05, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x03,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe7, 0xe9, 0x00, 0x01,
	0xf3, 0xf3, 0xf3, 0xf3,
	0xe8, 0x01, 0x00, 0x03, 0xa4, 0x42, 0x00, 0x05, 0xe8, 0x02,
	0xe9, 0xe9, 0x00, 0x03,
};

static const uint8_t reports_zz[][REPORT_SIZE] = {
	{0x00, 0x00, 0x1d}, {0x00},
	{0x00, 0x00, 0x1d}, {0x00},
};

/* The time-out and the long delay of image_storage_personas. */
#define PERSONAS_TIMEOUT_MS 3000
#define PERSONAS_DELAY_MS   1000

/*
 * VAR $D = 2500
 * ATTACKMODE STORAGE
 * LED_OFF
 * $_STORAGE_ACTIVITY_TIMEOUT = 1000
 * $_LED_SHOW_STORAGE_ACTIVITY = TRUE
 * DELAY $D
 * $_LED_SHOW_STORAGE_ACTIVITY = FALSE
 * $_STORAGE_LEDS_ENABLED = TRUE
 * DELAY $D
 * $_STORAGE_LEDS_ENABLED = FALSE
 * DELAY $D
 *
 * LED_OFF as in image_off_a, the writes as in image_storage_timeout and
 * image_injecting_off, TRUE by its word, 0x4268, and the delays as in
 * image_storage_zero.
 */
static const uint8_t image_storage_flags[] = {
	/* The pool: $D, then the time-out to write. */
	0xe8, 0xe8, 0xc4, 0x09, 0xe8, 0x03, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xea, 0xed,
	0xe8, 0x01, 0x98, 0x42, 0x00, 0x02, 0x00, 0x00,
	0xe8, 0x01, 0x85, 0x42, 0x68, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x85, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe8, 0x01, 0x87, 0x42, 0x68, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x87, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
};

/* The delay of image_storage_flags: each LED flag holds its value this long. */
#define FLAGS_PHASE_MS 2500

/*
 * VAR $T = 10000
 * ATTACKMODE STORAGE
 * $_STORAGE_ACTIVITY_TIMEOUT = $T
 * HIDE_PAYLOAD
 *
 * The write as in image_storage_timeout, the hide as in image_storage_hide.
 */
static const uint8_t image_storage_own_calls[] = {
	/* The pool: $T. */
	0xe8, 0xe8, 0x10, 0x27, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xe8, 0x01, 0x98, 0x42, 0x00, 0x01, 0x00, 0x00,
	0xf8, 0xe9,
};

/* The time-out of image_storage_own_calls: longer than the way to the hide's removal. */
#define OWN_CALLS_TIMEOUT_MS 10000

/*
 * VAR $D = 1500
 * ATTACKMODE STORAGE
 * LED_R
 * DELAY $D
 * ATTACKMODE OFF
 *
 * As image_storage_red, the delay as in image_storage_zero, then OFF as in
 * image_storage_off.
 */
static const uint8_t image_storage_leave[] = {
	/* The pool: $D. */
	0xe8, 0xe8, 0xdc, 0x05, 0xe8, 0xe8,
	0xf2, 0xf2, 0xf2, 0xf2,
	0xec, 0xed,
	0xe7, 0xe9, 0x00, 0x01,
	0xf0, 0xf0, 0xf0, 0xf0,
};

/* The delay of image_storage_leave. */
#define LEAVE_DELAY_MS 1500

/*
 * ATTACKMODE STORAGE
 * LED_R
 * ATTACKMODE OFF
 *
 * As image_storage_red, then OFF as in image_storage_off.
 */
static const uint8_t image_storage_red_off[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0xec, 0xed, 0xf0, 0xf0, 0xf0, 0xf0,
};

/*
 * LED_OFF
 * $_LED_SHOW_STORAGE_ACTIVITY = FALSE
 * $_STORAGE_LEDS_ENABLED = FALSE
 * ATTACKMODE HID VID_1209 PID_0001
 *
 * As image_off_statement, the writes as in image_storage_flags.
 */
static const uint8_t image_storage_armed[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0xea, 0xed,
	0xe8, 0x01, 0x85, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe8, 0x01, 0x87, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
};

/*
 * VAR $D = 1500
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 * DELAY $D
 * $_BUTTON_TIMEOUT = 300
 * STRING c
 * DELAY $D
 * $_BUTTON_TIMEOUT = FALSE
 * STRING a
 * DELAY $D
 *
 * The handler's definition as vector handler/out-of-a-delay writes it, the
 * delay as in image_red_long_delay, and the reserved variable by its id,
 * 0x4299.
 */
static const uint8_t image_button_cooldown[] = {
	/* The pool: $D, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0xdc, 0x05, 0x2c, 0x01, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x99, 0x42, 0x00, 0x03, 0x00, 0x00,
	0x06, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0xe8, 0x01, 0x99, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
};

/*
 * DISABLE_BUTTON
 * STRING a
 * DELAY 500
 * $_BUTTON_PUSH_RECEIVED = FALSE
 * STRING b
 * VAR $D = 1500
 * DELAY $D
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING c
 * DELAY 500
 * RESTART_PAYLOAD
 *
 * DISABLE_BUTTON as vector v1/device-buttons-leds writes it, the reserved
 * variable by its id, 0x4284, the delays as in image_delay and
 * image_red_long_delay, the statement as in image_statement_red.
 */
static const uint8_t image_button_push[] = {
	/* The pool: the two ids as written, $D, then the constant. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0x00, 0x00, 0xdc, 0x05, 0xe8, 0xe8,
	0xeb, 0xee,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0xe8, 0x01, 0x84, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x05, 0x00,
	0xe8, 0x01, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x03,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x06, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0xea, 0xf1,
};

/*
 * DISABLE_BUTTON
 * STRING a
 * DELAY 500
 * $_BUTTON_PUSH_RECEIVED = FALSE
 * STRING b
 *
 * As image_button_push.
 */
static const uint8_t image_button_disabled[] = {
	0xeb, 0xee,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0xe8, 0x01, 0x84, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x05, 0x00,
};

/*
 * VAR $D = 1500
 * VAR $E = 1000
 * BUTTON_DEF
 *     STRING b
 *     DELAY $D
 *     STRING c
 * END_BUTTON
 * STRING a
 * DELAY $E
 * STRING a
 *
 * As image_button_cooldown.
 */
static const uint8_t image_button_delay[] = {
	/* The pool: $D, $E, then the constants. */
	0xe8, 0xe8, 0x00, 0x00, 0x00, 0x00, 0xdc, 0x05, 0xe8, 0x03, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x03, 0x00, 0x00,
	0xe8, 0x01, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00,
	0xea, 0xee, 0x00, 0x01,
	0x05, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x06, 0x00,
	0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x02,
	0x04, 0x00,
};

/*
 * VAR $A = FALSE
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 * WHILE TRUE
 *     $A = FALSE
 * END_WHILE
 *
 * The loop as vector v1/while-bare-var lays it out, with TRUE as its
 * condition: it runs instructions without a wait for ever. The rest as in
 * image_button_cooldown.
 */
static const uint8_t image_button_loop[] = {
	/* The pool: $A. */
	0xe8, 0xe8, 0x00, 0x00, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x67, 0x42, 0x00, 0x00,
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xef, 0xef, 0x68, 0x42, 0x00, 0x02,
	0xe8, 0x01, 0x00, 0x01, 0x67, 0x42, 0x00, 0x00,
	/* Back to the WHILE, word 13. */
	0xf8, 0xf8, 0x0d, 0x00,
	0x1f, 0xf4, 0x00, 0x02,
};

/*
 * VAR $A = FALSE
 * STRING a
 * WHILE TRUE
 *     $A = FALSE
 * END_WHILE
 *
 * As image_button_loop.
 */
static const uint8_t image_button_steps[] = {
	/* The pool: $A. */
	0xe8, 0xe8, 0x00, 0x00, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x67, 0x42, 0x00, 0x00,
	0x04, 0x00,
	0xef, 0xef, 0x68, 0x42, 0x00, 0x01,
	0xe8, 0x01, 0x00, 0x01, 0x67, 0x42, 0x00, 0x00,
	/* Back to the WHILE, word 8. */
	0xf8, 0xf8, 0x08, 0x00,
	0x1f, 0xf4, 0x00, 0x01,
};

/*
 * BUTTON_DEF
 *     LED_R
 *     STRING b
 * END_BUTTON
 * STRING a
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING c
 *
 * LED_R as in image_red_strokes, the statement as in image_statement_red, the
 * rest as in image_button_cooldown.
 */
static const uint8_t image_button_statement[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0xea, 0xee, 0x00, 0x01, 0xec, 0xed, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x06, 0x00,
};

static const uint8_t reports_bc[][REPORT_SIZE] = {
	{0x00, 0x00, 0x05}, {0x00},
	{0x00, 0x00, 0x06}, {0x00},
};

/*
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * $_BUTTON_USER_DEFINED = FALSE
 * STRING a
 * DELAY 500
 * STRING c
 *
 * The reserved variable by its id, 0x4281, the delay as in image_delay, the
 * rest as in image_button_cooldown.
 */
static const uint8_t image_button_cleared[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0xe8, 0x01, 0x81, 0x42, 0x67, 0x42, 0x00, 0x00,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	0x06, 0x00,
};

/*
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 *
 * Vector handler/after-the-end.
 */
static const uint8_t image_button_end[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01, 0x04, 0x00,
};

/*
 * BUTTON_DEF
 *     RESTART_PAYLOAD
 * END_BUTTON
 * STRING a
 *
 * Vector handler/restart-inside.
 */
static const uint8_t image_button_restart[] = {
	0xea, 0xee, 0x00, 0x01, 0xea, 0xf1, 0xeb, 0xf4, 0x00, 0x01, 0x04, 0x00,
};

/*
 * BUTTON_DEF
 *     a call beyond the image
 * END_BUTTON
 * STRING a
 *
 * The call as vector handler/refused-after-a-fault writes it: a fault in the
 * handler.
 */
static const uint8_t image_button_fault_inside[] = {
	0xea, 0xee, 0x00, 0x01, 0xf7, 0xf7, 0xff, 0xff, 0xeb, 0xf4, 0x00, 0x01, 0x04, 0x00,
};

/*
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 * a call beyond the image
 *
 * Vector handler/refused-after-a-fault, with a key before the fault.
 */
static const uint8_t image_button_fault[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xf7, 0xf7, 0xff, 0xff,
};

/*
 * VAR $D = 3000
 * STRING a
 * ATTACKMODE OFF
 * DELAY $D
 * STRING b
 *
 * OFF as in image_mid_off, the delay as in image_red_long_delay.
 */
static const uint8_t image_button_off[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0x04, 0x00,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe7, 0xe9, 0x00, 0x01,
	0x05, 0x00,
};

/*
 * ATTACKMODE STORAGE
 * DELAY 500
 * HIDE_PAYLOAD
 *
 * As image_storage_hide, with the delay of image_delay between.
 */
static const uint8_t image_button_lent_hide[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0x00, 0xff, 0x00, 0xf5, 0xf8, 0xe9,
};

/*
 * VAR $D = 3000
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 * DELAY $D
 * STRING c
 *
 * As image_button_cooldown.
 */
static const uint8_t image_button_presses[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x06, 0x00,
};

/*
 * VAR $D = 3000
 * DISABLE_BUTTON
 * STRING a
 * DELAY $D
 * STRING b
 *
 * As image_button_push.
 */
static const uint8_t image_button_full[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0xeb, 0xee,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	0x05, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_NUM_CHANGE
 * STRING b
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING a
 * WAIT_FOR_CAPS_CHANGE
 * STRING b
 * ATTACKMODE HID
 * STRING a
 * WAIT_FOR_SCROLL_CHANGE
 * STRING b
 *
 * The waits as vector v1/device-lock-waits writes them, the statements as in
 * image_statement_red and image_storage_registers.
 */
static const uint8_t image_lock_first[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0x04, 0x00, 0x06, 0xea, 0x05, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x04, 0x00, 0x03, 0xea, 0x05, 0x00,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00, 0x09, 0xea, 0x05, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_ON
 * STRING c
 * WAIT_FOR_CAPS_OFF
 * STRING d
 * WAIT_FOR_CAPS_CHANGE
 * STRING e
 * WAIT_FOR_NUM_ON
 * STRING f
 * WAIT_FOR_NUM_OFF
 * STRING g
 * WAIT_FOR_NUM_CHANGE
 * STRING h
 * WAIT_FOR_SCROLL_ON
 * STRING i
 * WAIT_FOR_SCROLL_OFF
 * STRING j
 * WAIT_FOR_SCROLL_CHANGE
 * STRING k
 *
 * The waits as vector v1/device-lock-waits writes them: the key after each
 * wait tells which wait ended.
 */
static const uint8_t image_lock_waits[] = {
	0x04, 0x00,
	0x01, 0xea, 0x06, 0x00, 0x02, 0xea, 0x07, 0x00, 0x03, 0xea, 0x08, 0x00,
	0x04, 0xea, 0x09, 0x00, 0x05, 0xea, 0x0a, 0x00, 0x06, 0xea, 0x0b, 0x00,
	0x07, 0xea, 0x0c, 0x00, 0x08, 0xea, 0x0d, 0x00, 0x09, 0xea, 0x0e, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_CHANGE
 * STRING b
 * WAIT_FOR_CAPS_CHANGE
 * STRING c
 *
 * As image_lock_waits.
 */
static const uint8_t image_lock_ways[] = {
	0x04, 0x00, 0x03, 0xea, 0x05, 0x00, 0x03, 0xea, 0x06, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_NUM_CHANGE
 * STRING b
 * WAIT_FOR_SCROLL_CHANGE
 * STRING c
 *
 * As image_lock_waits.
 */
static const uint8_t image_lock_no_change[] = {
	0x04, 0x00, 0x06, 0xea, 0x05, 0x00, 0x09, 0xea, 0x06, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_ON
 * STRING b
 *
 * As image_lock_waits.
 */
static const uint8_t image_lock_caps_on[] = {
	0x04, 0x00, 0x01, 0xea, 0x05, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_NUM_ON
 * STRING b
 *
 * As image_lock_waits.
 */
static const uint8_t image_lock_num_on[] = {
	0x04, 0x00, 0x04, 0xea, 0x05, 0x00,
};

/*
 * STRING a
 * DELAY 500
 * WAIT_FOR_CAPS_ON
 * STRING b
 *
 * The delay as in image_delay, the wait as in image_lock_waits.
 */
static const uint8_t image_lock_before_wait[] = {
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0x01, 0xea, 0x05, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_CHANGE
 * STRING b
 *
 * As image_lock_waits.
 */
static const uint8_t image_lock_caps_change[] = {
	0x04, 0x00, 0x03, 0xea, 0x05, 0x00,
};

/*
 * BUTTON_DEF
 *     STRING b
 *     DELAY 500
 *     STRING c
 * END_BUTTON
 * STRING a
 * WAIT_FOR_CAPS_ON
 * STRING a
 *
 * The handler's definition as in image_button_cooldown, the delay as in
 * image_delay, the wait as in image_lock_waits.
 */
static const uint8_t image_lock_handler[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0x00, 0xff, 0x00, 0xf5, 0x06, 0x00,
	0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00, 0x01, 0xea, 0x04, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_CHANGE
 * STRING b
 * SAVE_HOST_KEYBOARD_LOCK_STATE
 * STRING c
 * ATTACKMODE HID VID_1209 PID_0001
 * STRING d
 * WAIT_FOR_SCROLL_CHANGE
 * STRING e
 *
 * The save as vector v1/device-lock-save-restore writes it, the statement as
 * in image_statement_red, the waits as in image_lock_waits.
 */
static const uint8_t image_lock_saved[] = {
	/* The pool: the two ids as written. */
	0xe8, 0xe8, 0x12, 0x09, 0x00, 0x01, 0xe8, 0xe8,
	0x04, 0x00, 0x03, 0xea, 0x05, 0x00,
	0xea, 0xeb,
	0x06, 0x00,
	0xf1, 0xf1, 0xf5, 0xf5, 0x00, 0x01, 0xf6, 0xf6, 0x00, 0x02, 0xf1, 0xf1,
	0x07, 0x00, 0x09, 0xea, 0x08, 0x00,
};

/*
 * SAVE_HOST_KEYBOARD_LOCK_STATE
 * STRING a
 * WAIT_FOR_CAPS_CHANGE
 * RESTORE_HOST_KEYBOARD_LOCK_STATE
 * STRING b
 *
 * The save and the restore as vector v1/device-lock-save-restore writes
 * them, the wait as in image_lock_waits.
 */
static const uint8_t image_lock_save_zeros[] = {
	0xea, 0xeb,
	0x04, 0x00, 0x03, 0xea,
	0xeb, 0xeb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x05, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_CAPS_ON
 * SAVE_HOST_KEYBOARD_LOCK_STATE
 * DELAY 500
 * RESTORE_HOST_KEYBOARD_LOCK_STATE
 * STRING b
 *
 * As image_lock_save_zeros, the delay as in image_delay.
 */
static const uint8_t image_lock_restore[] = {
	0x04, 0x00, 0x01, 0xea,
	0xea, 0xeb,
	0x00, 0xff, 0x00, 0xf5,
	0xeb, 0xeb, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x05, 0x00,
};

/* The keys of Num Lock and of Scroll Lock that a restore strikes, then b. */
static const uint8_t reports_num_scroll_b[][REPORT_SIZE] = {
	{0x00, 0x00, 0x53}, {0x00},
	{0x00, 0x00, 0x47}, {0x00},
	{0x00, 0x00, 0x05}, {0x00},
};

/*
 * ATTACKMODE STORAGE
 * WAIT_FOR_CAPS_ON
 *
 * The statement as in image_storage_red, the wait as in image_lock_waits.
 */
static const uint8_t image_lock_no_keyboard[] = {
	0xf2, 0xf2, 0xf2, 0xf2, 0x01, 0xea,
};

/*
 * BUTTON_DEF
 *     STRING b
 * END_BUTTON
 * STRING a
 * DELAY 500
 * WAIT_FOR_BUTTON_PRESS
 * STRING c
 *
 * The handler's definition as in image_button_cooldown, the delay as in
 * image_delay, the wait as vector first/wait-button writes it.
 */
static const uint8_t image_wait_button_before[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0xea, 0xea, 0x06, 0x00,
};

/*
 * STRING a
 * WAIT_FOR_BUTTON_PRESS
 * STRING b
 * WAIT_FOR_BUTTON_PRESS
 * STRING c
 *
 * As image_wait_button_before.
 */
static const uint8_t image_wait_button_twice[] = {
	0x04, 0x00, 0xea, 0xea, 0x05, 0x00, 0xea, 0xea, 0x06, 0x00,
};

/*
 * DISABLE_BUTTON
 * STRING a
 * WAIT_FOR_BUTTON_PRESS
 * STRING b
 *
 * DISABLE_BUTTON as in image_button_push, the wait as in
 * image_wait_button_before.
 */
static const uint8_t image_wait_button_disabled[] = {
	0xeb, 0xee, 0x04, 0x00, 0xea, 0xea, 0x05, 0x00,
};

/*
 * BUTTON_DEF
 *     STRING b
 *     WAIT_FOR_BUTTON_PRESS
 *     STRING c
 * END_BUTTON
 * STRING a
 *
 * As image_wait_button_before.
 */
static const uint8_t image_wait_button_handler[] = {
	0xea, 0xee, 0x00, 0x01, 0x05, 0x00, 0xea, 0xea, 0x06, 0x00, 0xeb, 0xf4, 0x00, 0x01,
	0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * STRING a
 * DELAY 500
 * WAIT_FOR_STORAGE_ACTIVITY
 * STRING b
 *
 * The statement as vector first/mode-hid-storage writes it, the delay as in
 * image_delay, the wait as vector v1/device-storage-payload writes it.
 */
static const uint8_t image_wait_active[] = {
	0xf3, 0xf3, 0xf3, 0xf3, 0x04, 0x00, 0x00, 0xff, 0x00, 0xf5, 0xee, 0xea, 0x05, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * STRING a
 * WAIT_FOR_STORAGE_INACTIVITY
 * STRING b
 *
 * As image_wait_active.
 */
static const uint8_t image_wait_idle[] = {
	0xf3, 0xf3, 0xf3, 0xf3, 0x04, 0x00, 0xef, 0xea, 0x05, 0x00,
};

/*
 * VAR $D = 1500
 * STRING a
 * WAIT_FOR_STORAGE_INACTIVITY
 * STRING b
 * ATTACKMODE HID STORAGE
 * STRING c
 * DELAY $D
 * WAIT_FOR_STORAGE_INACTIVITY
 * STRING d
 *
 * The delay as in image_button_cooldown, the rest as in image_wait_active.
 */
static const uint8_t image_wait_idle_over[] = {
	/* The pool: $D, then the constant. */
	0xe8, 0xe8, 0x00, 0x00, 0xdc, 0x05, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00,
	0x04, 0x00, 0xef, 0xea, 0x05, 0x00,
	0xf3, 0xf3, 0xf3, 0xf3,
	0x06, 0x00, 0xe7, 0xe9, 0x00, 0x01, 0xef, 0xea, 0x07, 0x00,
};

/*
 * The map of the random keys as vector random/map-without-its-word writes it:
 * the pool's last 36 registers, the keys of a to z, then those of 1 to 0, each
 * with the shift.
 */
#define RANDOM_MAP                                                                            \
	0xe8, 0xe8,                                                                           \
	0x04, 0x02, 0x05, 0x02, 0x06, 0x02, 0x07, 0x02, 0x08, 0x02, 0x09, 0x02, 0x0a, 0x02,   \
	0x0b, 0x02, 0x0c, 0x02, 0x0d, 0x02, 0x0e, 0x02, 0x0f, 0x02, 0x10, 0x02, 0x11, 0x02,   \
	0x12, 0x02, 0x13, 0x02, 0x14, 0x02, 0x15, 0x02, 0x16, 0x02, 0x17, 0x02, 0x18, 0x02,   \
	0x19, 0x02, 0x1a, 0x02, 0x1b, 0x02, 0x1c, 0x02, 0x1d, 0x02, 0x1e, 0x02, 0x1f, 0x02,   \
	0x20, 0x02, 0x21, 0x02, 0x22, 0x02, 0x23, 0x02, 0x24, 0x02, 0x25, 0x02, 0x26, 0x02,   \
	0x27, 0x02,                                                                           \
	0xe8, 0xe8

/* INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE, as that vector writes it. */
#define RANDOM_KEY 0xe9, 0xe9, 0xfa, 0x42

/*
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE, eight times
 *
 * Each read draws a number below 26 and types the key of a to z in its slot,
 * with the shift cleared.
 */
static const uint8_t image_draws[] = {
	RANDOM_MAP,
	RANDOM_KEY, RANDOM_KEY, RANDOM_KEY, RANDOM_KEY,
	RANDOM_KEY, RANDOM_KEY, RANDOM_KEY, RANDOM_KEY,
};

/* The keys that image_draws types. */
#define DRAW_KEYS 8U

/*
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * RESTART_PAYLOAD
 *
 * The restart as in image_restart: each run types one key, and the draws go
 * on from run to run.
 */
static const uint8_t image_draw_restart[] = {
	RANDOM_MAP,
	RANDOM_KEY, 0xea, 0xf1,
};

/*
 * $_JITTER_ENABLED = TRUE
 * STRING ab
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 *
 * The write as vector jitter/every-gap writes it. Each release starts a gap
 * of one draw from 0 to the jitter maximum, 20 ms until the payload writes it,
 * and each read waits for the gap before it draws its key.
 */
static const uint8_t image_jitter_draws[] = {
	RANDOM_MAP,
	0xe8, 0x01, 0xa2, 0x42, 0x68, 0x42, 0x00, 0x00,
	0x04, 0x00, 0x05, 0x00,
	RANDOM_KEY, RANDOM_KEY,
};

/* The jitter maximum until the payload writes it, in milliseconds. */
#define JITTER_MAX_MS 20U

/*
 * ATTACKMODE HID VID_RANDOM PID_RANDOM MAN_RANDOM_UPPER RANDOM_UPPER SERIAL_RANDOM_DIGIT
 *
 * Vector random/identifiers: the vendor and product ids are drawn below 65536,
 * each letter of the manufacturer below 26 and the serial number's digit below
 * 10, in that order. The product string is the default.
 */
static const uint8_t image_identifiers[] = {
	0xf1, 0xf1, 0xf5, 0xf5, 0xf3, 0x42, 0xf6, 0xf6, 0xf3, 0x42,
	0xf9, 0xf9, 0xf5, 0x42, 0xf5, 0x42, 0xf9, 0xf9, 0xfb, 0xfb, 0xf7, 0x42, 0xfb, 0xfb,
	0xf1, 0xf1,
};

/*
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * HIDE_PAYLOAD
 * RESTORE_PAYLOAD
 * DELAY 500
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 *
 * The hide and the restore as vector v1/device-storage-payload writes them,
 * the delay as in image_delay.
 */
static const uint8_t image_draw_hide_restore[] = {
	RANDOM_MAP,
	RANDOM_KEY, 0xf8, 0xe9, 0xf9, 0xe9, 0x00, 0xff, 0x00, 0xf5, RANDOM_KEY,
};

/*
 * HOLD a
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * DELAY 500
 * RELEASE a
 * STRING b
 *
 * The hold and the release as vector v1/hold-release-key writes them, the
 * delay as in image_delay. The random key goes out on top of the held a.
 */
static const uint8_t image_seed_held[] = {
	RANDOM_MAP,
	0xff, 0xf8, 0x04, 0x00, RANDOM_KEY, 0x00, 0xff, 0x00, 0xf5, 0xee, 0xe8, 0x04, 0x00,
	0x05, 0x00,
};

/*
 * HOLD a
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * ATTACKMODE STORAGE
 *
 * The statement as in image_storage, which leaves the keyboard's set while a
 * is held.
 */
static const uint8_t image_seed_held_storage[] = {
	RANDOM_MAP,
	0xff, 0xf8, 0x04, 0x00, RANDOM_KEY, 0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * ATTACKMODE HID STORAGE VID_RANDOM
 * STRING a
 *
 * The drawn vendor id as vector attackmode/random-without-source writes it,
 * for the set of both.
 */
static const uint8_t image_seed_both[] = {
	0xf3, 0xf3, 0xf5, 0xf5, 0xf3, 0x42, 0xf3, 0xf3, 0x04, 0x00,
};

/*
 * VAR $R = $_RANDOM_INT
 * ATTACKMODE HID STORAGE
 * DELAY $D
 * ATTACKMODE HID
 * STRING a
 *
 * The draw as vector random/integer-default-bounds writes it, which types
 * nothing; the delay of 3000 ms as in image_lent_suspended, from register 2.
 */
static const uint8_t image_seed_lend_later[] = {
	/* The pool: $R, then $D. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0xa8, 0x42, 0x00, 0x00,
	0xf3, 0xf3, 0xf3, 0xf3,
	0xe7, 0xe9, 0x00, 0x02,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * VAR $R = $_RANDOM_INT
 * DELAY $D
 * STRING a
 *
 * The draw and the delay as in image_seed_lend_later.
 */
static const uint8_t image_seed_arm[] = {
	/* The pool: $R, then $D. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	0xe8, 0x01, 0x00, 0x01, 0xa8, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x02,
	0x04, 0x00,
};

/*
 * VAR $R = $_RANDOM_INT
 * DELAY $D
 * HIDE_PAYLOAD
 * STRING a
 *
 * The draw and the delay as in image_seed_lend_later, the hide as in
 * image_hide_a.
 */
static const uint8_t image_seed_appears[] = {
	/* The pool: $R, then $D. */
	0xe8, 0xe8, 0x00, 0x00, 0xb8, 0x0b, 0xe8, 0xe8,
	0xe8, 0x01, 0x00, 0x01, 0xa8, 0x42, 0x00, 0x00,
	0xe7, 0xe9, 0x00, 0x02,
	0xf8, 0xe9,
	0x04, 0x00,
};

/*
 * HIDE_PAYLOAD
 * RESTORE_PAYLOAD
 * STRING a
 *
 * The statements as in image_draw_hide_restore, with no draw.
 */
static const uint8_t image_hide_restore_a[] = {
	0xf8, 0xe9, 0xf9, 0xe9, 0x04, 0x00,
};

/*
 * HIDE_PAYLOAD
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * RESTORE_PAYLOAD
 * STRING a
 *
 * The statements as in image_draw_hide_restore, the draw between them.
 */
static const uint8_t image_seed_hide_draw[] = {
	RANDOM_MAP,
	0xf8, 0xe9, RANDOM_KEY, 0xf9, 0xe9, 0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * VAR $R = $_RANDOM_INT
 * STRING a
 * RESTORE_PAYLOAD
 * STRING b
 *
 * The draw as in image_seed_lend_later, the rest as in image_lent_restore.
 */
static const uint8_t image_seed_lent_restore[] = {
	/* The pool: $R. */
	0xe8, 0xe8, 0x00, 0x00, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	0xe8, 0x01, 0x00, 0x01, 0xa8, 0x42, 0x00, 0x00,
	0x04, 0x00,
	0xf9, 0xe9,
	0x05, 0x00,
};

/*
 * ATTACKMODE OFF
 * VAR $R = $_RANDOM_INT
 * ATTACKMODE HID
 * STRING a
 *
 * The draw as in image_seed_lend_later, the rest as in
 * image_off_hide_keyboard_a.
 */
static const uint8_t image_seed_off_keyboard[] = {
	/* The pool: $R. */
	0xe8, 0xe8, 0x00, 0x00, 0xe8, 0xe8,
	0xf0, 0xf0, 0xf0, 0xf0,
	0xe8, 0x01, 0x00, 0x01, 0xa8, 0x42, 0x00, 0x00,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * HOLD a
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * HIDE_PAYLOAD
 * RELEASE a
 * DELAY 500
 * RESTORE_PAYLOAD
 * STRING b
 *
 * As image_seed_held, with a hide before the release and a restore after the
 * delay, both as in image_draw_hide_restore.
 */
static const uint8_t image_seed_held_hide[] = {
	RANDOM_MAP,
	0xff, 0xf8, 0x04, 0x00, RANDOM_KEY, 0xf8, 0xe9, 0xee, 0xe8, 0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5, 0xf9, 0xe9, 0x05, 0x00,
};

/*
 * INJECT_VAR $_RANDOM_LOWER_LETTER_KEYCODE
 * STRING a
 * HIDE_PAYLOAD
 * STRING b
 *
 * The draw as in image_draws, the strings and the hide as in
 * image_hide_keyboard.
 */
static const uint8_t image_seed_draw_hide[] = {
	RANDOM_MAP,
	RANDOM_KEY, 0x04, 0x00, 0xf8, 0xe9, 0x05, 0x00,
};
/* clang-format on */

/* The delay of image_red_long_delay. */
#define DELAY_LONG_MS 3000

/*
 * Inside that delay, the host resets the bus this long after a: once
 * injecting's tail has passed, and the payload's red shows again.
 */
#define DELAY_RESET_MS 600

/* A payload file one unit longer than the card buffer: the card library reads none of it. */
static const uint8_t image_big[CONFIG_PNP_CARD_BUFFER_SIZE + 2] = {0};

/* A suspend that a bus reset ends after the delay of image_delay, while the next report waits. */
#define SUSPEND_RESET_MS (DELAY_MS + 250)

BUILD_ASSERT(SUSPEND_RESET_MS > (DELAY_MS + 100), "the reset must come after the delay");

BUILD_ASSERT((DELAY_RESET_MS + ENUMERATION_SHOWN_MS + 500) < DELAY_LONG_MS,
	     "the new configuration must come well inside the delay");

BUILD_ASSERT(LONG_LEND_MS > (REQUEST_ANSWER_MS + HOLD_OFF_MS + DELAY_MS + 200),
	     "the lend must still run when the payload reaches its second statement");

/* The ids of the identities of the test: the public test pair of pid.codes. */
#define TEST_VID 0x1209U
#define TEST_PID 0x0001U

/* A cause beyond the library's last one, as a later version of the library may add. */
#define CAUSE_BEYOND ((enum pnp_start_cause)(PNP_START_CAUSE_FAULT + 1))

static K_THREAD_STACK_DEFINE(flow_stack, FLOW_STACK_SIZE);
static struct k_thread flow_thread;
static bool flow_started;
static int64_t flow_start_ms;

/* The cause that the flow reads: the case sets it before the flow starts. */
static enum pnp_start_cause start_cause = PNP_START_CAUSE_POWER;

/* The uptime at which the early connect kept the host's request. */
static int64_t kept_ms;

static struct usb_device_descriptor desc;

/* The drive's logical unit in the configuration that the host set last. */
static struct bot_lun lun;

/* The interfaces of each set, in the order of the configuration. */
static const uint8_t classes_keyboard[] = {USB_BCC_HID};
static const uint8_t classes_drive[] = {USB_BCC_MASS_STORAGE};
static const uint8_t classes_both[] = {USB_BCC_HID, USB_BCC_MASS_STORAGE};

/* The supervisor library's function, which the flow calls: the image holds no library. */
enum pnp_start_cause pnp_supervisor_start_cause(void)
{
	return start_cause;
}

/* The bytes that the entropy source gives in every case; a case sets whether it fails. */
static const uint8_t source_bytes[SEED_MADE] = {
	0x9e, 0x37, 0x79, 0xb9, 0x7f, 0x4a, 0x7c, 0x15,
	0xf3, 0x9c, 0xc0, 0x60, 0x5c, 0xed, 0xc8, 0x34,
};

static bool source_fails;
static atomic_t source_calls;

/*
 * The flow's entropy source, which an image without an entropy device
 * supplies. A source that fails here leaves its bytes behind, which the flow
 * must not take.
 */
bool start_seed_source(uint8_t bytes[SEED_MADE])
{
	(void)atomic_inc(&source_calls);
	memcpy(bytes, source_bytes, SEED_MADE);

	return !source_fails;
}

static void flow_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pnp_start_run(fake_led_output);
}

static void flow_start(void)
{
	flow_start_ms = k_uptime_get();
	flow_started = true;
	/* The wraps record the looks and calls of the flow's thread from its first step. */
	host_flow_thread(&flow_thread);
	(void)k_thread_create(&flow_thread, flow_stack, K_THREAD_STACK_SIZEOF(flow_stack),
			      flow_entry, NULL, NULL, NULL, FLOW_PRIO, 0, K_NO_WAIT);
	(void)k_thread_name_set(&flow_thread, "flow");
}

/* The flow's thread has not ended. */
static bool flow_alive(void)
{
	return k_thread_join(&flow_thread, K_NO_WAIT) == -EBUSY;
}

/*
 * Waits up to @p timeout_ms for the flow's state @p state, and returns the
 * uptime at which the test found it: the test reads the state once per
 * millisecond.
 */
static int64_t flow_wait_state(enum pnp_start_state state, int32_t timeout_ms)
{
	const bool reached =
		WAIT_FOR(pnp_start_state() == state, timeout_ms * USEC_PER_MSEC, k_msleep(1));

	zassert_true(reached, "state %d, not %d", pnp_start_state(), state);

	return k_uptime_get();
}

/*
 * The flow reaches @p state with @p error, and its thread goes on. Returns the
 * uptime at which the test found the state.
 */
static int64_t check_state(enum pnp_start_state state, enum pnp_start_error error,
			   int32_t timeout_ms)
{
	const int64_t at = flow_wait_state(state, timeout_ms);

	zassert_equal(pnp_start_error(), error, "error %d, not %d", pnp_start_error(), error);
	zassert_true(flow_alive(), "the flow's thread ended");

	return at;
}

/* The payload runs, and nothing is latched. */
static void check_running(void)
{
	zassert_equal(pnp_start_state(), PNP_START_RUNNING, "state %d", pnp_start_state());
	zassert_equal(pnp_start_error(), PNP_START_ERROR_NONE, "error %d", pnp_start_error());
}

/* Notes when the early connect kept the host's request. */
static void kept_note(void)
{
	struct pnp_usb_early_status status;

	pnp_usb_early_status(&status);
	zassert_true(status.kept, "no request kept");
	kept_ms = status.kept_ms;
}

/*
 * The flow starts, and the host has a request kept before the card's result.
 * The state is BOOT before the flow starts, and while the disk holds the read.
 */
static void flow_start_kept(void)
{
	zassert_equal(pnp_start_state(), PNP_START_BOOT, "state %d before the flow",
		      pnp_start_state());
	flow_start();
	host_keep_request();
	kept_note();
	zassert_equal(pnp_start_state(), PNP_START_BOOT, "state %d while the card is read",
		      pnp_start_state());
	disk_open_gate();
}

/*
 * The flow starts after a start of @p cause, and the host has a request kept.
 * The flow reads no card, so a gated initialisation of the disk is the lend's:
 * the case opens the gate.
 */
static void flow_start_cause(enum pnp_start_cause cause)
{
	zassert_equal(pnp_start_state(), PNP_START_BOOT, "state %d before the flow",
		      pnp_start_state());
	start_cause = cause;
	flow_start();
	host_keep_request();
	kept_note();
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
	zassert_equal(n, 0U, "the LED changed %lld ms after %lld ms",
		      (n > 0U) ? (events[0].ms - from_ms) : 0, from_ms);
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
}

/*
 * Between @p from_ms and @p to_ms the other half never lights, and the half of
 * @p colour turns on once per @p period_ms, at least @p min_on times. The
 * renderer's start turns both halves off.
 */
static void check_led_blink(enum pnp_status_led_colour colour, int64_t from_ms, int64_t to_ms,
			    int64_t period_ms, size_t min_on)
{
	const char *const name = (colour == PNP_STATUS_LED_RED) ? "red" : "green";
	struct fake_led_event events[64];
	const size_t n = fake_led_events(from_ms, events, ARRAY_SIZE(events));
	int64_t last_on = -1;
	size_t on = 0U;

	for (size_t i = 0U; (i < n) && (events[i].ms < to_ms); i++) {
		if (events[i].colour != colour) {
			zassert_false(events[i].on, "the other half lit at %lld ms", events[i].ms);
			continue;
		}

		if (!events[i].on) {
			continue;
		}

		if (last_on >= 0) {
			zassert_within(events[i].ms - last_on, period_ms, LED_REFRESH_MS,
				       "%s on after %lld ms", name, events[i].ms - last_on);
		}

		last_on = events[i].ms;
		on++;
	}

	zassert_true(on >= min_on, "%s turned on %zu times", name, on);
}

static void check_led_red_blink(int64_t from_ms, int64_t to_ms, int64_t period_ms, size_t min_on)
{
	check_led_blink(PNP_STATUS_LED_RED, from_ms, to_ms, period_ms, min_on);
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

/* The invalid indication: red blinking at 2 Hz, from the end that the test found at @p end_ms. */
static void check_led_invalid(int64_t end_ms)
{
	k_sleep(K_TIMEOUT_ABS_MS(end_ms + 1600));
	check_led_red_blink(end_ms, INT64_MAX, LED_2HZ_MS, 3U);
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
 * received, earlier than the hold-off of the first configuration allows. The
 * host receives a report only when it polls, so the submit tells the flow's
 * own time.
 */
static void check_typed(const uint8_t (*expected)[REPORT_SIZE], size_t count)
{
	const struct host_report *reports;
	const int64_t first = host_first_config_ms();
	int64_t submitted;
	int64_t since;

	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	host_clear_reports();
	zassert_ok(host_poll(count, k_uptime_get() + 5000), "the text did not arrive");
	zassert_equal(host_reports(&reports), count);

	submitted = host_first_submit_ms(since);
	TC_PRINT("first configuration at %lld ms, the keyboard's latest at %lld ms\n", first,
		 since);
	TC_PRINT("first report since then submitted at %lld ms, received at %lld ms\n", submitted,
		 reports[0].ms);
	zassert_true(submitted >= 0, "no report submitted since the configuration");
	zassert_true(submitted >= (first + HOLD_OFF_MS),
		     "a report was submitted %lld ms after the first configuration",
		     submitted - first);
	zassert_true(reports[0].ms >= (first + HOLD_OFF_MS),
		     "the first report came %lld ms after the first configuration",
		     reports[0].ms - first);
	for (size_t i = 0U; i < count; i++) {
		zassert_mem_equal(reports[i].data, expected[i], REPORT_SIZE, "report %zu", i);
	}
}

/*
 * A configuration after the first adds no hold-off: the report that waited
 * for the join at @p joined_ms was submitted within PROMPT_MS of it.
 */
static void check_prompt(int64_t joined_ms)
{
	const int64_t submitted = host_first_submit_ms(joined_ms);

	TC_PRINT("joined at %lld ms, the next report submitted at %lld ms\n", joined_ms, submitted);
	zassert_true(submitted >= 0, "no report submitted since the join");
	zassert_true((submitted - joined_ms) <= PROMPT_MS,
		     "a report submitted %lld ms after the join", submitted - joined_ms);
}

/*
 * The lends that took the card, the flow's and the card worker's: the withdraw
 * of each ends it with a DEINIT.
 */
static uint32_t lends_taken(void)
{
	struct host_call lends[8];
	const size_t n = host_calls(HOST_CALL_LEND, lends, ARRAY_SIZE(lends));
	uint32_t taken = 0U;

	zassert_true(n <= ARRAY_SIZE(lends), "%zu lends", n);
	for (size_t i = 0U; i < n; i++) {
		if (lends[i].ret == 0) {
			taken++;
		}
	}

	return taken;
}

/*
 * The card calls of the flow on the card's files that released the disk:
 * each write, removal and read of one byte that initialised it. The test's
 * disk always holds a volume, so a call that ends with "no card" did not
 * initialise the disk, and one that finds the card's token held did not reach
 * it.
 */
static uint32_t writes_released(void)
{
	static const enum host_call_kind kinds[] = {HOST_CALL_CARD_WRITE, HOST_CALL_CARD_REMOVE,
						    HOST_CALL_CARD_READ_HEAD};
	struct host_call calls[8];
	uint32_t released = 0U;

	ARRAY_FOR_EACH(kinds, k) {
		const size_t n = host_calls(kinds[k], calls, ARRAY_SIZE(calls));

		zassert_true(n <= ARRAY_SIZE(calls), "%zu card calls of kind %d", n, (int)kinds[k]);
		for (size_t i = 0U; i < n; i++) {
			if ((calls[i].ret != PNP_CARD_BUSY) && (calls[i].ret != PNP_CARD_NO_CARD)) {
				released++;
			}
		}
	}

	return released;
}

/*
 * The host's storage countdown under the set with the drive that the host
 * configured last, as the host's records tell it: from the first look after
 * the configuration, and again from each command of the host to the drive
 * and from each piece of its data, which comes before the command's status.
 * With nothing latched and nothing above the storage categories open from
 * @p from_ms on, the LED shows red, once the transfer blink of the last read
 * has passed, until the time-out has passed since the configuration and since
 * the last command were sent; then green, at the latest once it has passed
 * since that look and since the last command's status. The red is checked
 * here; returns the time from which the green holds.
 */
static int64_t check_storage_red(int64_t from_ms)
{
	const int64_t red_until = MAX(host_config_ms(), host_drive_sent_ms()) + STORAGE_TIMEOUT_MS;
	int64_t green_from;
	int64_t red_from;
	int64_t look;

	/* The look that found the configuration comes before the countdown can run out. */
	k_sleep(K_TIMEOUT_ABS_MS(red_until));
	look = host_configured_look_ms();
	zassert_true(look >= 0, "no look after the configuration");
	red_from =
		MAX(MAX(from_ms, look + LATE_MS), host_drive_done_ms() + STORAGE_TAIL_MS + LATE_MS);
	green_from = MAX(look, host_drive_done_ms()) + STORAGE_TIMEOUT_MS;
	TC_PRINT("configured at %lld ms, looked at %lld ms, last command from %lld to %lld ms\n",
		 host_config_ms(), look, host_drive_sent_ms(), host_drive_done_ms());
	if (red_from < red_until) {
		check_led_steady(PNP_STATUS_LED_RED, red_from, red_until);
	}

	return MAX(from_ms, green_from + LATE_MS);
}

/*
 * The payload ran to its end, and the LED holds @p colour once injecting's
 * tail has passed, and under a set with the drive once the host's storage
 * countdown has run out, with red before. The test then takes the set off the
 * bus. The flow disconnected the early connect @p early times and disabled
 * the stack @p disables times. Returns the uptime at which the test found the
 * end.
 */
static int64_t check_end(enum pnp_status_led_colour colour, uint32_t early, uint32_t disables)
{
	const int64_t end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, 5000);
	const int64_t first = host_first_config_ms();
	int64_t shown = end + LED_TAIL_MS + LATE_MS;

	/* No step, and no return of a statement, within the hold-off. */
	if ((pnp_usb_device_functions() & PNP_USB_FN_KEYBOARD) != 0U) {
		zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard is not configured");
	} else {
		zassert_true(pnp_usb_device_configured(), "the drive is not configured");
	}

	zassert_true(end >= (first + HOLD_OFF_MS),
		     "the payload ended %lld ms after the first configuration", end - first);
	if ((pnp_usb_device_functions() & PNP_USB_FN_DRIVE) != 0U) {
		shown = check_storage_red(shown);
	}

	check_led_solid(colour, shown);
	host_down();
	check_disconnects(early, disables + 1U);
	/* The start's read, the withdraw of every lend, and every card call on the files. */
	zassert_equal(disk_deinits(), 1U + lends_taken() + writes_released(), "%u DEINITs",
		      disk_deinits());

	return end;
}

/* The payload ran to its end without an LED command: idle green. */
static int64_t check_complete(uint32_t early, uint32_t disables)
{
	return check_end(PNP_STATUS_LED_GREEN, early, disables);
}

/* No report follows the @p count received since host_clear_reports(). */
static void check_no_more_reports(size_t count)
{
	zassert_equal(host_poll(count + 1U, k_uptime_get() + QUIET_MS), -ETIMEDOUT,
		      "a report came after the last one expected");
}

/*
 * The early end: the state is COMPLETE with the error "invalid", the keyboard
 * stays configured on the bus, and the invalid indication latches. The test
 * then takes the keyboard off. Returns the uptime at which the test found the
 * end.
 */
static int64_t check_early_end(void)
{
	const int64_t end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_INVALID, 5000);

	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard left the configuration");
	check_disconnects(0U, 0U);
	check_led_invalid(end);
	host_down();
	check_disconnects(0U, 1U);

	return end;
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
 * A presentation again: the keyboard with @p vid and @p pid and the default
 * strings comes back after the detach time, and the host enumerates it again,
 * and configures it when @p configure is set.
 */
static void check_presented_again(uint16_t vid, uint16_t pid, bool configure)
{
	host_attach(&desc);
	zassert_true((host_connect_ms() - host_removed_ms()) >= CONFIG_PNP_USB_DETACH_MS,
		     "connected again %lld ms after the removal",
		     host_connect_ms() - host_removed_ms());
	check_desc(vid, pid, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	if (configure) {
		host_configure();
	}
}

/* The default keyboard, presented again. */
static void check_reconnected(bool configure)
{
	check_presented_again(CONFIG_PNP_USB_DEFAULT_VID, CONFIG_PNP_USB_DEFAULT_PID, configure);
}

/*
 * An early end after a key that the host took: the state and the error are
 * set at once, while the release waits for the host. The keyboard stays
 * configured and the invalid indication latches; the release arrives when the
 * host asks for it. The test then takes the keyboard off.
 */
static void check_release_waits(void)
{
	const struct host_report *reports;
	int64_t end;

	(void)host_reports(&reports);
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_INVALID, STATE_WAIT_MS);
	TC_PRINT("the key taken at %lld ms, the early end at %lld ms\n", reports[0].ms, end);
	zassert_true((end - reports[0].ms) <= LATE_MS, "the early end came %lld ms after the key",
		     end - reports[0].ms);
	zassert_true(pnp_usb_keyboard_ready(NULL), "the keyboard left the configuration");
	check_disconnects(0U, 0U);
	check_led_invalid(end);

	zassert_ok(host_poll(ARRAY_SIZE(reports_held), k_uptime_get() + 1000),
		   "the release did not arrive");
	(void)host_reports(&reports);
	zassert_mem_equal(reports[1].data, reports_held[1], REPORT_SIZE,
			  "the release is not empty");
	check_no_more_reports(ARRAY_SIZE(reports_held));
	host_down();
	check_disconnects(0U, 1U);
}

/* The configuration that the host set last has the interfaces of @p classes, in their order. */
static void check_interfaces(const uint8_t *classes, size_t count)
{
	uint8_t found[4];
	const size_t n = host_interface_classes(found, ARRAY_SIZE(found));

	zassert_equal(n, count, "%zu interfaces", n);
	for (size_t i = 0U; i < count; i++) {
		zassert_equal(found[i], classes[i], "interface %zu of class 0x%02x", i, found[i]);
	}
}

/* Runs one command on the drive, with @p length bytes of data to the host. Returns its status. */
static uint8_t drive_command(const uint8_t *cb, size_t cb_len, uint8_t *data, uint32_t length)
{
	struct bot_result res;
	int err;

	err = bot_command(&lun, cb, cb_len, (length > 0U) ? BOT_DIR_IN : BOT_DIR_NONE, data, length,
			  &res);
	zassert_ok(err, "command 0x%02x failed (%d)", cb[0], err);

	return res.status;
}

/* The drive shows no medium: TEST UNIT READY fails with NOT READY, MEDIUM NOT PRESENT. */
static void check_no_medium(void)
{
	uint8_t sense[BOT_SENSE_LEN];
	uint8_t cb[BOT_CB_MAX];
	size_t len;

	len = bot_cb_test_unit_ready(cb);
	zassert_equal(drive_command(cb, len, NULL, 0U), BOT_STATUS_FAILED,
		      "the drive has a medium");
	len = bot_cb_request_sense(cb, BOT_SENSE_LEN);
	zassert_equal(drive_command(cb, len, sense, sizeof(sense)), BOT_STATUS_PASSED,
		      "REQUEST SENSE failed");
	zassert_equal(sense[BOT_SENSE_KEY] & BOT_SENSE_KEY_MASK, BOT_SENSE_NOT_READY,
		      "sense key 0x%02x", sense[BOT_SENSE_KEY]);
	zassert_equal(sense[BOT_SENSE_ASC], BOT_ASC_NO_MEDIUM, "ASC 0x%02x", sense[BOT_SENSE_ASC]);
}

/* The drive shows the card: TEST UNIT READY passes, and the capacity is the card's. */
static void check_medium(void)
{
	uint8_t capacity[BOT_CAPACITY_LEN];
	uint8_t cb[BOT_CB_MAX];
	size_t len;

	len = bot_cb_test_unit_ready(cb);
	zassert_equal(drive_command(cb, len, NULL, 0U), BOT_STATUS_PASSED,
		      "the drive has no medium");
	len = bot_cb_read_capacity(cb);
	zassert_equal(drive_command(cb, len, capacity, sizeof(capacity)), BOT_STATUS_PASSED,
		      "READ CAPACITY failed");
	zassert_equal(sys_get_be32(&capacity[0]), DISK_SECTOR_COUNT - 1U, "last block %u",
		      sys_get_be32(&capacity[0]));
	zassert_equal(sys_get_be32(&capacity[4]), DISK_SECTOR_SIZE, "blocks of %u bytes",
		      sys_get_be32(&capacity[4]));
}

/* @p text as the drive answers it: cut, or padded with spaces, to @p len characters. */
static void text_padded(char *out, size_t len, const char *text)
{
	const size_t n = MIN(strlen(text), len);

	memcpy(out, text, n);
	memset(&out[n], ' ', len - n);
	out[len] = '\0';
}

/*
 * The drive answers INQUIRY with the options' vendor and product, and with
 * the application's major and minor version as its revision.
 */
static void check_inquiry(void)
{
	char expected[PNP_USB_DRIVE_PRODUCT_LEN + 1U];
	uint8_t data[BOT_INQUIRY_LEN];
	char version[PNP_USB_DRIVE_REVISION_LEN + 1U];
	uint8_t cb[BOT_CB_MAX];
	size_t len;

	len = bot_cb_inquiry(cb, BOT_INQUIRY_LEN);
	zassert_equal(drive_command(cb, len, data, sizeof(data)), BOT_STATUS_PASSED,
		      "INQUIRY failed");
	TC_PRINT("INQUIRY: \"%.8s\" \"%.16s\" \"%.4s\"\n", (const char *)&data[BOT_INQUIRY_VENDOR],
		 (const char *)&data[BOT_INQUIRY_PRODUCT],
		 (const char *)&data[BOT_INQUIRY_REVISION]);

	text_padded(expected, PNP_USB_DRIVE_VENDOR_LEN, CONFIG_PNP_START_DRIVE_VENDOR);
	zassert_mem_equal(&data[BOT_INQUIRY_VENDOR], expected, PNP_USB_DRIVE_VENDOR_LEN,
			  "not the vendor of the option");
	text_padded(expected, PNP_USB_DRIVE_PRODUCT_LEN, CONFIG_PNP_START_DRIVE_PRODUCT);
	zassert_mem_equal(&data[BOT_INQUIRY_PRODUCT], expected, PNP_USB_DRIVE_PRODUCT_LEN,
			  "not the product of the option");
	(void)snprintk(version, sizeof(version), "%u.%u", APP_VERSION_MAJOR, APP_VERSION_MINOR);
	text_padded(expected, PNP_USB_DRIVE_REVISION_LEN, version);
	zassert_mem_equal(&data[BOT_INQUIRY_REVISION], expected, PNP_USB_DRIVE_REVISION_LEN,
			  "not the revision of version %s", version);
}

/*
 * Copies the calls of @p kind, the flow's and the card worker's, to @p out:
 * exactly @p count of them. A call is recorded when it returns, and the host
 * sees a removal before that, so the copy waits for the record first.
 */
static void calls_get(enum host_call_kind kind, struct host_call *out, size_t count)
{
	size_t n;

	(void)WAIT_FOR(host_calls(kind, NULL, 0U) >= count, CALL_RECORD_MS * USEC_PER_MSEC,
		       k_msleep(1));
	n = host_calls(kind, out, count);
	zassert_equal(n, count, "%zu calls of kind %d, not %zu", n, (int)kind, count);
}

/* Waits for the @p nth lend of either thread, counted from 1, to return, and copies it. */
static void lend_wait(size_t nth, int32_t timeout_ms, struct host_call *lend)
{
	struct host_call lends[4];

	zassert_true(nth <= ARRAY_SIZE(lends));
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_LEND, lends, ARRAY_SIZE(lends)) >= nth,
			      timeout_ms * USEC_PER_MSEC, k_msleep(1)),
		     "lend %zu did not return", nth);
	*lend = lends[nth - 1U];
	TC_PRINT("lend %zu from %lld to %lld ms: %d, set 0x%x\n", nth, lend->called_ms,
		 lend->returned_ms, lend->ret, lend->functions);
}

/*
 * A lend that came first: with no set presented, once the detach time had
 * passed since the device left the bus at @p removed_ms, and before the
 * presentation that the host saw connect.
 */
static void check_lend_first(const struct host_call *lend, int64_t removed_ms)
{
	zassert_ok(lend->ret, "the lend failed (%d)", lend->ret);
	zassert_equal(lend->functions, 0U, "set 0x%x presented at the lend", lend->functions);
	zassert_true((lend->called_ms - removed_ms) >= CONFIG_PNP_USB_DETACH_MS,
		     "lent %lld ms after the removal", lend->called_ms - removed_ms);
	zassert_true(host_connect_ms() >= lend->returned_ms,
		     "connected at %lld ms, before the lend returned at %lld ms", host_connect_ms(),
		     lend->returned_ms);
}

/*
 * The flow left a set whose drive was lent: a pause of the host came after
 * DRIVE_QUIET_MS, the drive was withdrawn after it, and the set that no longer
 * held the card was removed after that.
 */
static void check_leave(const struct host_call *quiet, const struct host_call *withdraw,
			const struct host_call *removal)
{
	TC_PRINT("pause from %lld to %lld ms: %d; withdraw at %lld ms; removal at %lld ms\n",
		 quiet->called_ms, quiet->returned_ms, quiet->ret, withdraw->called_ms,
		 removal->called_ms);
	zassert_ok(quiet->ret, "no pause of the host");
	zassert_between_inclusive(quiet->returned_ms - quiet->called_ms, DRIVE_QUIET_MS,
				  DRIVE_QUIET_MS + LATE_MS, "the pause came after %lld ms",
				  quiet->returned_ms - quiet->called_ms);
	zassert_true(withdraw->lent, "the drive was not lent at the withdraw");
	zassert_true(withdraw->called_ms >= quiet->returned_ms, "withdrawn before the pause");
	zassert_ok(withdraw->ret, "the withdraw reported %d", withdraw->ret);
	zassert_false(removal->lent, "the drive was lent at the removal");
	zassert_true(removal->called_ms >= withdraw->returned_ms, "removed before the withdraw");
	zassert_ok(removal->ret, "the removal failed (%d)", removal->ret);
}

/*
 * The flow looked at least every @p period_ms from @p from_ms to @p to_ms,
 * with a margin for a late wake: no stretch of the time without a look is
 * longer.
 */
static void check_looks(int64_t from_ms, int64_t to_ms, int64_t period_ms)
{
	int64_t gap;
	const size_t n = host_looks(from_ms, to_ms, &gap);

	TC_PRINT("%zu looks from %lld to %lld ms, at most %lld ms without one\n", n, from_ms, to_ms,
		 gap);
	zassert_true(gap <= (period_ms + LATE_MS), "%lld ms without a look", gap);
}

/* The reserved variables of the persona, as the port answers them now. */
static void check_persona_values(uint16_t mode, uint16_t vid, uint16_t pid)
{
	uint16_t value;

	zassert_true(start_port.reserved_get(NULL, ID_CURRENT_ATTACKMODE, &value));
	zassert_equal(value, mode, "$_CURRENT_ATTACKMODE %u", value);
	zassert_true(start_port.reserved_get(NULL, ID_CURRENT_VID, &value));
	zassert_equal(value, vid, "$_CURRENT_VID 0x%04x", value);
	zassert_true(start_port.reserved_get(NULL, ID_CURRENT_PID, &value));
	zassert_equal(value, pid, "$_CURRENT_PID 0x%04x", value);
}

/* Without the keyboard a report is dropped at once: the port returns without a submit. */
static void check_report_dropped(void)
{
	const size_t count = host_submit_count();
	const int64_t called = k_uptime_get();

	start_port.report(NULL, reports_a[0]);
	/* The uptime moves in ticks: a call that did not wait may still cross one boundary. */
	zassert_true((k_uptime_get() - called) <= k_ticks_to_ms_ceil32(1), "the report waited");
	zassert_equal(host_submit_count(), count, "the report was submitted");
}

/* Copies the latest lend that the record holds; false, and an empty record, while there is none. */
static bool lend_latest(struct host_call *lend)
{
	struct host_call lends[LEND_RECORDS];
	const size_t n = host_calls(HOST_CALL_LEND, lends, ARRAY_SIZE(lends));

	*lend = (struct host_call){0};
	if ((n == 0U) || (n > ARRAY_SIZE(lends))) {
		return false;
	}

	*lend = lends[n - 1U];

	return true;
}

/*
 * The presentation that took the early connect over answered the kept request
 * within the host's wait: it came at the latest at the start's deadline for
 * the request, the answer margin before that wait runs out.
 */
static void check_kept_answered(const struct host_call *present)
{
	const int64_t deadline =
		kept_ms + REQUEST_ANSWER_MS - (int64_t)CONFIG_PNP_START_ANSWER_MARGIN_MS;

	TC_PRINT("request kept at %lld ms, deadline at %lld ms, presented from %lld to %lld ms\n",
		 kept_ms, deadline, present->called_ms, present->returned_ms);
	zassert_ok(present->ret, "the presentation failed (%d)", present->ret);
	zassert_true(present->called_ms <= (deadline + LATE_MS),
		     "presented %lld ms after the deadline", present->called_ms - deadline);
	zassert_true(present->returned_ms < (kept_ms + REQUEST_ANSWER_MS),
		     "presented %lld ms after the request", present->returned_ms - kept_ms);
}

/*
 * The card worker lent the card for the presentation that took the early
 * connect over, with no set presented, and the lend ended before that
 * presentation: the drive was lent at it when the lend took the card.
 */
static void check_worker_lend(const struct host_call *lend, const struct host_call *present)
{
	TC_PRINT("the worker lent from %lld to %lld ms: %d; presented at %lld ms\n",
		 lend->called_ms, lend->returned_ms, lend->ret, present->called_ms);
	zassert_equal(lend->caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_equal(lend->functions, 0U, "set 0x%x presented at the lend", lend->functions);
	zassert_true(lend->returned_ms <= present->called_ms,
		     "the lend returned %lld ms after the presentation",
		     lend->returned_ms - present->called_ms);
	zassert_equal(present->lent, lend->ret == 0, "the drive was %s at the presentation",
		      present->lent ? "lent" : "not lent");
}

/*
 * The first persona holds the drive: the card worker lent the card, and the
 * lend took it, before the presentation that took the early connect over.
 */
static void check_first_lend(void)
{
	struct host_call present;
	struct host_call lend;

	zassert_true(host_calls(HOST_CALL_PRESENT, &present, 1U) >= 1U, "nothing presented");
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_worker_lend(&lend, &present);
}

/*
 * The test takes the drive off the bus. The flow disconnected the early
 * connect @p early times and disabled the stack @p disables times before. The
 * disk went back @p released times at the start's read, once at the withdraw
 * of each lend that took the card, and once at each card call on the files.
 */
static void check_drive_down(uint32_t early, uint32_t disables, uint32_t released)
{
	host_down();
	check_disconnects(early, disables + 1U);
	zassert_equal(disk_deinits(), released + lends_taken() + writes_released(), "%u DEINITs",
		      disk_deinits());
}

/*
 * The armed device presented the drive alone at @p presented_ms, with nothing
 * latched. The host lets the enumeration category show, then configures the
 * drive. The look that finds it configured makes no card call: the host's
 * storage countdown shows from that look, red, then green once it has run
 * out.
 */
static void check_armed_idle(int64_t presented_ms)
{
	k_sleep(K_TIMEOUT_ABS_MS(presented_ms + ARMED_SHOWN_MS));
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);

	TC_PRINT("presented at %lld ms, configured at %lld ms\n", presented_ms, host_config_ms());
	/* The change of persona shows for its minimum time after the presentation, at most. */
	check_led_blink(PNP_STATUS_LED_GREEN, presented_ms + LED_5HZ_MS + LATE_MS,
			host_config_ms() - LED_REFRESH_MS, LED_2HZ_MS, 2U);
	check_led_solid(PNP_STATUS_LED_GREEN, check_storage_red(host_config_ms() + LATE_MS));
}

/*
 * No host: the third time-out arms the device without an error. Arming takes
 * the set presented off the bus, and presents the drive alone with the default
 * identity once the detach time has passed, with the card lent first. The host
 * finds the medium, and the test then takes the drive off. The flow disabled
 * the stack @p disables times, at the arming's removal included. Returns the
 * uptime of the arming's removal.
 */
static int64_t check_no_host(uint32_t disables)
{
	struct host_disconnects d;
	struct host_call lend;

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	host_disconnects(&d);
	check_disconnects(0U, disables);

	host_attach(&desc);
	check_desc_default();
	zassert_true(lend_latest(&lend), "no lend");
	check_lend_first(&lend, host_removed_ms());
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	check_armed_idle(host_connect_ms());
	check_medium();

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, disables, 1U);

	return d.called_ms;
}

/*
 * A statement after the default keyboard presents the keyboard 1209:0001,
 * which the host enumerates and never configures: two time-outs present it
 * again, and the third arms the device without an error. Returns the uptime
 * of the arming's removal.
 */
static int64_t check_statement_no_host(void)
{
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	for (int i = 0; i < 3; i++) {
		check_presented_again(TEST_VID, TEST_PID, false);
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	/* The default keyboard's removal, two presentations again, and the arming's removal. */
	return check_no_host(4U);
}

/*
 * An error of the start: the flow arms with @p error, latched when the state
 * shows. The card worker lends the card, and the drive alone with the default
 * identity answers the kept request in time once the lend has ended. The host
 * configures the drive. Copies the worker's lend to @p lend, and returns the
 * uptime at which the presentation returned.
 */
static int64_t check_error(enum pnp_start_error error, struct host_call *lend)
{
	struct host_call present;

	check_state(PNP_START_ARMING, error, STATE_WAIT_MS);
	zassert_ok(host_kept_result(&desc, K_SECONDS(3)), "the kept request was not answered");
	check_desc_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	lend_wait(1U, 1000, lend);
	check_worker_lend(lend, &present);

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_disconnects(0U, 0U);
	check_state(PNP_START_ARMING, error, 0);

	return present.returned_ms;
}

/*
 * A start of @p cause: the device arms with no error and reads nothing of the
 * card. The card worker lends the card, and the drive alone with the default
 * identity answers the kept request in time once the lend has ended. The host
 * finds the medium, and the first read of the disk is the host's.
 */
static void check_cause(enum pnp_start_cause cause)
{
	uint8_t block[DISK_SECTOR_SIZE];
	struct host_call present;
	struct host_call lend;
	uint8_t cb[BOT_CB_MAX];
	int64_t sent;
	size_t len;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_cause(cause);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	disk_open_gate();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	lend_wait(1U, 1000, &lend);
	check_worker_lend(&lend, &present);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);

	check_armed_idle(present.returned_ms);
	check_medium();

	/* The lend's initialisation is the disk's only one, and no read came before the host's. */
	TC_PRINT("initialised %u times, first at %lld ms; %u reads\n", disk_inits(), disk_init_ms(),
		 disk_reads());
	zassert_equal(disk_inits(), 1U, "%u initialisations", disk_inits());
	zassert_true(disk_init_ms() >= lend.called_ms, "initialised before the lend");
	zassert_equal(disk_reads(), 0U, "%u reads before the host's", disk_reads());
	sent = k_uptime_get();
	len = bot_cb_read(cb, 0U, 1U);
	zassert_equal(drive_command(cb, len, block, sizeof(block)), BOT_STATUS_PASSED,
		      "READ failed");
	zassert_true(disk_reads() > 0U, "the host's read did not reach the disk");
	zassert_true(disk_first_read_ms() >= sent, "read at %lld ms, before the host's at %lld ms",
		     disk_first_read_ms(), sent);

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 0U);
}

/*
 * A start that is not a power-on, and a lend that fails with @p err: the case
 * holds the lend's initialisation until it has seen the state with nothing
 * latched. The failed lend latches "no card", which shows; the drive alone
 * answers the kept request in time, and the host finds no medium. A card that
 * is missing gets one try, a card that does not initialise two.
 */
static void check_cause_lend_fails(int err)
{
	struct host_call present;
	struct host_call lend;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(err, 0, true);
	flow_start_cause(PNP_START_CAUSE_OTHER);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	disk_open_gate();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	lend_wait(1U, 1000, &lend);
	check_worker_lend(&lend, &present);
	zassert_equal(lend.ret, err, "the lend returned %d", lend.ret);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NO_CARD, 0);

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_no_medium();
	/* The latch came with the lend's end, before the presentation. */
	check_led_solid(PNP_STATUS_LED_RED, present.returned_ms + LATE_MS);
	check_drive_down(0U, 0U, 0U);
	zassert_equal(disk_inits(), (err == -ENODEV) ? 1U : 2U, "%u initialisations", disk_inits());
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

/*
 * The card worker has ended: its stack is measured apart, at the release of
 * its read and at the return of its lend, which is its last call.
 */
static void stacks_print(void)
{
	size_t used;
	size_t size;

	if (disk_deinit_stack(&used, &size)) {
		TC_PRINT("stack card at the read's release: %zu of %zu bytes used\n", used, size);
	}

	if (host_worker_stack(&used, &size)) {
		TC_PRINT("stack card at the lend's return: %zu of %zu bytes used\n", used, size);
	}

	k_thread_foreach(stack_print, NULL);
}

/*
 * A case and the option that selects it. The image registers the selected case
 * with ztest and only compiles the others: they are not run, not skipped and
 * not printed. The registered case defines the constant that the end of the
 * file asserts, so an image that registers no case does not build. ZTEST()
 * must not begin a line: twister reads a line that begins with it as a case.
 */
#define START_CASE(name, option)                                                                   \
	COND_CODE_1(option, (enum { START_CASE_REGISTERED = 1 }; ZTEST(start, name)),              \
		    (static void __maybe_unused start_##name(void)))

START_CASE(test_default_keyboard, CONFIG_TEST_START_DEFAULT_KEYBOARD)
{
	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
}

START_CASE(test_statement_keyboard, CONFIG_TEST_START_STATEMENT_KEYBOARD)
{
	disk_prepare_volume(true, image_statement, sizeof(image_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, "Test", "Kbd", "42");
	check_typed(reports_hi, ARRAY_SIZE(reports_hi));
	check_complete(0U, 0U);
}

/* Ids written in the statement: the keyboard enumerates with them, and the payload reads them. */
START_CASE(test_id_literal, CONFIG_TEST_START_ID_LITERAL)
{
	disk_prepare_volume(true, image_id_literal, sizeof(image_id_literal));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_typed(reports_z1, ARRAY_SIZE(reports_z1));
	check_complete(0U, 0U);
}

START_CASE(test_id_variable, CONFIG_TEST_START_ID_VARIABLE)
{
	int64_t joined;
	int64_t end;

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
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	end = check_complete(0U, 1U);

	/* The second configuration adds no hold-off: the payload ends at once. */
	TC_PRINT("joined again at %lld ms, the end at %lld ms\n", joined, end);
	zassert_true((end - joined) <= PROMPT_MS, "the payload ended %lld ms after the join",
		     end - joined);
}

/* An image cut inside its opening pool: the machine faults before any identity. */
START_CASE(test_unclosed_pool, CONFIG_TEST_START_UNCLOSED_POOL)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_volume(true, image_statement, UNCLOSED_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_invalid(presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/* No card: the lend finds none either, and the host finds no medium. */
START_CASE(test_no_card, CONFIG_TEST_START_NO_CARD)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_empty();
	disk_set_init(-ENODEV, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_NO_CARD, &lend);
	zassert_equal(lend.ret, -ENODEV, "the lend returned %d", lend.ret);
	check_no_medium();
	check_led_solid(PNP_STATUS_LED_RED, presented + LATE_MS);
	check_drive_down(0U, 0U, 0U);
	/* No medium: one try at the start's read and one at the lend. */
	zassert_equal(disk_inits(), 2U, "%u initialisations", disk_inits());
}

/*
 * A card that does not initialise, at either of its two tries, counts as no
 * card, at the start and at the lend.
 */
START_CASE(test_card_fails, CONFIG_TEST_START_CARD_FAILS)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_empty();
	disk_set_init(-EIO, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_NO_CARD, &lend);
	zassert_equal(lend.ret, -EIO, "the lend returned %d", lend.ret);
	check_no_medium();
	check_led_solid(PNP_STATUS_LED_RED, presented + LATE_MS);
	check_drive_down(0U, 0U, 0U);
	zassert_equal(disk_inits(), 4U, "%u initialisations", disk_inits());
}

/* A card without a volume is lent like any other: the host finds the medium. */
START_CASE(test_no_volume, CONFIG_TEST_START_NO_VOLUME)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_empty();
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_NO_PAYLOAD, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_solid(PNP_STATUS_LED_RED, presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

START_CASE(test_no_file, CONFIG_TEST_START_NO_FILE)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_volume(false, NULL, 0U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_NO_PAYLOAD, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_solid(PNP_STATUS_LED_RED, presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

START_CASE(test_odd_file, CONFIG_TEST_START_ODD_FILE)
{
	struct host_call lend;
	int64_t presented;

	/* The first three bytes of a payload. */
	disk_prepare_volume(true, image_hello, 3U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_invalid(presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

START_CASE(test_empty_file, CONFIG_TEST_START_EMPTY_FILE)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_volume(true, NULL, 0U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_invalid(presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

START_CASE(test_big_file, CONFIG_TEST_START_BIG_FILE)
{
	struct host_call lend;
	int64_t presented;

	disk_prepare_volume(true, image_big, sizeof(image_big));
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	check_led_invalid(presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/*
 * The kept request's deadline ends the read of a slow card, ahead of the cap:
 * "no card" is latched, and the drive alone answers the request by the
 * deadline. The read ends on its own and its result is dropped; the worker
 * then lends the card, and the medium appears without a new enumeration.
 */
START_CASE(test_kept_deadline, CONFIG_TEST_START_KEPT_DEADLINE)
{
	struct pnp_usb_early_status status;
	struct host_call present;
	struct host_call lend;
	int64_t deadline;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_INIT_MS, false);
	/* Only the read is slow: the card is ready by the lend. */
	disk_set_init_at(LEND_INIT, 0, 0);
	flow_start();
	host_keep_request();

	pnp_usb_early_status(&status);
	zassert_true(status.kept && (status.kept_ms >= status.last_reset_ms),
		     "no request kept after the latest reset");
	deadline = (int64_t)status.kept_ms + REQUEST_ANSWER_MS - CONFIG_PNP_START_ANSWER_MARGIN_MS;
	zassert_true(deadline < (flow_start_ms + CONFIG_PNP_START_CARD_CAP_MS),
		     "the cap would come first");

	check_state(PNP_START_ARMING, PNP_START_ERROR_NO_CARD, STATE_WAIT_MS);
	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	TC_PRINT("request kept at %u ms, deadline at %lld ms, presented at %lld ms\n",
		 status.kept_ms, deadline, present.called_ms);
	zassert_ok(present.ret, "the presentation failed (%d)", present.ret);
	zassert_between_inclusive(present.called_ms, deadline, deadline + LATE_MS,
				  "presented at %lld ms, the deadline at %lld ms",
				  present.called_ms, deadline);
	zassert_false(present.lent, "the drive was lent at the presentation");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_no_medium();

	lend_wait(1U, SLOW_INIT_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true(lend.called_ms >= (disk_init_ms() + SLOW_INIT_MS),
		     "lent at %lld ms, before the read's end", lend.called_ms);
	zassert_equal(disk_deinits(), 1U, "the read did not give the card back");
	check_medium();
	check_disconnects(0U, 0U);

	check_led_red_blink(flow_start_ms, present.called_ms - LED_REFRESH_MS, LED_5HZ_MS, 2U);
	check_led_solid(PNP_STATUS_LED_RED, present.returned_ms + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/*
 * A request kept before the latest bus reset is stale: the cap ends the read,
 * and the drive alone is presented then, without a request to answer. The
 * worker lends the card once the read has ended.
 */
START_CASE(test_stale_request, CONFIG_TEST_START_STALE_REQUEST)
{
	struct pnp_usb_early_status status;
	struct host_call present;
	struct host_call lend;
	int64_t cap;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_INIT_MS, false);
	disk_set_init_at(LEND_INIT, 0, 0);
	flow_start();
	host_keep_request();
	host_take_back();
	host_reset();

	pnp_usb_early_status(&status);
	zassert_true(status.kept && (status.kept_ms < status.last_reset_ms),
		     "the request is not kept from before the reset");

	check_state(PNP_START_ARMING, PNP_START_ERROR_NO_CARD, STATE_WAIT_MS);
	calls_get(HOST_CALL_PRESENT, &present, 1U);

	/* The read starts just before the disk's initialisation. */
	cap = disk_init_ms() + CONFIG_PNP_START_CARD_CAP_MS;
	TC_PRINT("kept at %u ms, reset at %u ms, read from %lld ms, presented at %lld ms\n",
		 status.kept_ms, status.last_reset_ms, disk_init_ms(), present.called_ms);
	zassert_ok(present.ret, "the presentation failed (%d)", present.ret);
	zassert_between_inclusive(present.called_ms, cap - 10, cap + LATE_MS,
				  "presented at %lld ms, the cap at %lld ms", present.called_ms,
				  cap);
	host_enumerate(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_no_medium();

	lend_wait(1U, SLOW_INIT_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true(lend.called_ms >= (disk_init_ms() + SLOW_INIT_MS),
		     "lent at %lld ms, before the read's end", lend.called_ms);
	zassert_equal(disk_deinits(), 1U, "the read did not give the card back");
	check_medium();
	check_disconnects(0U, 0U);

	check_led_red_blink(flow_start_ms, present.called_ms - LED_REFRESH_MS, LED_5HZ_MS, 5U);
	check_led_solid(PNP_STATUS_LED_RED, present.returned_ms + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/*
 * A leading OFF takes the early connect off the bus, kept request and all.
 * The statement after it connects the stack by itself, once the detach time
 * has passed.
 */
START_CASE(test_leading_off, CONFIG_TEST_START_LEADING_OFF)
{
	struct pnp_usb_early_status status;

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
START_CASE(test_mid_off, CONFIG_TEST_START_MID_OFF)
{
	const struct host_report *reports;
	int64_t joined;
	size_t n;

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
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");

	/* The first report after the return is c's: b's never reach the host. */
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	check_prompt(joined);
	check_complete(0U, 1U);
}

/*
 * A leading ATTACKMODE STORAGE takes the early connect over with the drive
 * alone, and the card worker lends the card for that presentation. The lend
 * takes longer than the kept request allows: the presentation comes at the
 * start's deadline, while the lend runs, and the host sees the drive without a
 * medium; the medium comes with the end of the lend, without a new
 * enumeration. The drive answers INQUIRY with the options' texts and the
 * application's version.
 */
START_CASE(test_storage_first, CONFIG_TEST_START_STORAGE_FIRST)
{
	struct host_call present;
	struct host_call lend;
	int64_t deadline;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, SLOW_LEND_MS);
	flow_start_kept();

	/* The statement gives no ids: the defaults, with the serial number that the drive needs. */
	check_identity_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	deadline = kept_ms + REQUEST_ANSWER_MS - CONFIG_PNP_START_ANSWER_MARGIN_MS;
	zassert_true(present.called_ms >= deadline, "presented %lld ms before the deadline",
		     deadline - present.called_ms);
	zassert_false(present.lent, "the drive was lent at the presentation");
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_inquiry();
	check_no_medium();
	zassert_equal(host_calls(HOST_CALL_LEND, &lend, 1U), 0U,
		      "the lend returned before the host's commands");

	lend_wait(1U, SLOW_LEND_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_equal(lend.functions, 0U, "set 0x%x presented at the lend", lend.functions);
	zassert_true(lend.called_ms < present.called_ms, "lent after the presentation");
	zassert_true((lend.returned_ms - lend.called_ms) >= SLOW_LEND_MS, "the lend took %lld ms",
		     lend.returned_ms - lend.called_ms);
	check_medium();
	check_disconnects(0U, 0U);
	check_complete(0U, 0U);
}

/*
 * A leading ATTACKMODE HID STORAGE presents the keyboard and the drive, the
 * keyboard as interface 0. The card worker's lend is quick: it ends before the
 * presentation, which follows it at once and answers the kept request. The
 * payload reads mode 3 and the default ids.
 */
START_CASE(test_hid_storage, CONFIG_TEST_START_HID_STORAGE)
{
	struct host_call present;
	struct host_call lend;

	disk_prepare_volume(true, image_hid_storage, sizeof(image_hid_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* The statement gives no ids: the defaults. */
	check_identity_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	lend_wait(1U, 1000, &lend);
	check_worker_lend(&lend, &present);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_true((present.called_ms - lend.returned_ms) <= LATE_MS,
		     "presented %lld ms after the lend", present.called_ms - lend.returned_ms);
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_inquiry();
	check_medium();

	check_typed(reports_3z1, ARRAY_SIZE(reports_3z1));
	check_complete(0U, 0U);
}

/*
 * The host reports Caps Lock on inside the payload's delay, with SET_REPORT,
 * then Num Lock on as well, with an output report: the keyboard keeps the LED
 * byte, the payload reads Caps Lock as 1, so its next key is the key 2, and
 * that key goes out at the delay's end.
 */
START_CASE(test_output_report, CONFIG_TEST_START_OUTPUT_REPORT)
{
	const uint8_t both = HID_KBD_LED_NUM_LOCK | HID_KBD_LED_CAPS_LOCK;
	const struct host_report *reports;
	int64_t released;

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

	check_typed(reports_2, ARRAY_SIZE(reports_2));
	(void)host_reports(&reports);
	TC_PRINT("a up at %lld ms, the key 2 at %lld ms\n", released, reports[0].ms);
	zassert_between_inclusive(reports[0].ms - released, DELAY_MS - HOST_LAG_MS,
				  DELAY_MS + LATE_MS, "the key 2 came %lld ms after a",
				  reports[0].ms - released);
	check_complete(0U, 0U);
}

/*
 * Keys before, under and after the drive alone. The drive alone takes the
 * keyboard's place: the card is lent before the presentation, and the key
 * under it is dropped at once, so the delay runs from the configuration. The
 * set of both takes the drive's place only after a pause of the host, with
 * the card withdrawn before the removal, and its key comes at once.
 */
START_CASE(test_storage_reports, CONFIG_TEST_START_STORAGE_REPORTS)
{
	struct host_call removals[2];
	struct host_call lends[2];
	struct host_call withdraw;
	struct host_call quiet;
	int64_t configured;
	int64_t removed;
	int64_t joined;
	size_t count;

	disk_prepare_volume(true, image_storage_reports, sizeof(image_storage_reports));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	count = host_submit_count();

	/* The drive alone, with the card lent before it is presented. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	configured = host_config_ms();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	calls_get(HOST_CALL_REMOVE, removals, 1U);
	zassert_equal(removals[0].functions, PNP_USB_FN_KEYBOARD, "set 0x%x removed",
		      removals[0].functions);
	lend_wait(1U, 1000, &lends[0]);
	check_lend_first(&lends[0], removals[0].returned_ms);
	host_drive_lun(&lun);
	check_medium();

	/* The set of both, after the delay. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	removed = host_removed_ms();
	host_attach(&desc);
	check_desc_default();
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	zassert_equal(host_submit_count(), count, "a report was submitted under the drive alone");

	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, removals, 2U);
	check_leave(&quiet, &withdraw, &removals[1]);
	zassert_equal(removals[1].functions, PNP_USB_FN_DRIVE, "set 0x%x removed",
		      removals[1].functions);
	TC_PRINT("drive configured at %lld ms, the change began at %lld ms, removed at %lld ms\n",
		 configured, quiet.called_ms, removed);
	zassert_between_inclusive(quiet.called_ms - configured, DELAY_MS, DELAY_MS + LATE_MS,
				  "the change began %lld ms after the configuration",
				  quiet.called_ms - configured);
	lend_wait(2U, 1000, &lends[1]);
	check_lend_first(&lends[1], removals[1].returned_ms);
	host_drive_lun(&lun);
	check_medium();

	/* c's report is the first since a's: b's was dropped, and no hold-off came again. */
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	check_prompt(joined);
	check_complete(0U, 2U);
}

/* A payload types, then reaches a statement that this firmware cannot carry out: the early end. */
START_CASE(test_unsupported_end, CONFIG_TEST_START_UNSUPPORTED_END)
{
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
START_CASE(test_truncated_hold, CONFIG_TEST_START_TRUNCATED_HOLD)
{
	disk_prepare_volume(true, image_holds, HOLDS_CUT_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, ARRAY_SIZE(reports_held));
	check_no_more_reports(ARRAY_SIZE(reports_held));
	check_early_end();
}

/* The truncated HOLD, and a host that does not take the release at once. */
START_CASE(test_truncated_unpolled, CONFIG_TEST_START_TRUNCATED_UNPOLLED)
{
	disk_prepare_volume(true, image_holds, HOLDS_CUT_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, 1U);
	check_release_waits();
}

/*
 * The statement that this firmware cannot carry out, and a host that does not
 * take the machine's empty report at once: the report waits inside the
 * faulting step, so the payload runs, with nothing latched, until the host
 * takes it. Only then does the payload end early.
 */
START_CASE(test_unsupported_unpolled, CONFIG_TEST_START_UNSUPPORTED_UNPOLLED)
{
	const struct host_report *reports;
	int64_t typed;
	int64_t end;

	disk_prepare_volume(true, image_unsupported, sizeof(image_unsupported));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_unsupported, ARRAY_SIZE(reports_unsupported) - 1U);
	typed = k_uptime_get();
	zassert_true(WAIT_FOR(host_submit_count() == ARRAY_SIZE(reports_unsupported), USEC_PER_SEC,
			      k_msleep(1)),
		     "the machine's report was not submitted");

	k_sleep(K_TIMEOUT_ABS_MS(typed + UNTAKEN_MS));
	check_running();
	check_disconnects(0U, 0U);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, typed), -1,
		      "red lit before the host took the report");

	zassert_ok(host_poll(ARRAY_SIZE(reports_unsupported), k_uptime_get() + 1000),
		   "the machine's report did not arrive");
	(void)host_reports(&reports);
	zassert_mem_equal(reports[ARRAY_SIZE(reports_unsupported) - 1U].data,
			  reports_unsupported[ARRAY_SIZE(reports_unsupported) - 1U], REPORT_SIZE,
			  "the machine's report is not empty");
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_INVALID, STATE_WAIT_MS);
	check_led_invalid(end);
	check_no_more_reports(ARRAY_SIZE(reports_unsupported));
	host_down();
	check_disconnects(0U, 1U);
}

/*
 * A payload that runs to its end: RUNNING from its first identity on, while it
 * waits for the host and inside its delay, then COMPLETE with no error.
 */
START_CASE(test_running_complete, CONFIG_TEST_START_RUNNING_COMPLETE)
{
	const struct host_report *reports;

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	check_running();
	host_configure();

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	zassert_true(k_uptime_get() < (reports[ARRAY_SIZE(reports_a) - 1U].ms + DELAY_MS - LATE_MS),
		     "the delay is over");
	check_running();

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * The runner goes on after the payload's end: a bus reset opens the
 * enumeration category over the payload's red, and the new configuration
 * closes it. The state stays COMPLETE.
 */
START_CASE(test_after_complete, CONFIG_TEST_START_AFTER_COMPLETE)
{
	int64_t reset;
	int64_t joined;
	int64_t end;

	disk_prepare_volume(true, image_a_red, sizeof(image_a_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_led_solid(PNP_STATUS_LED_RED, end + LED_TAIL_MS + LATE_MS);

	reset = k_uptime_get();
	host_enumerate(&desc);
	k_sleep(K_TIMEOUT_ABS_MS(reset + ENUMERATION_SHOWN_MS));
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	TC_PRINT("the end at %lld ms, reset at %lld ms, joined at %lld ms\n", end, reset, joined);

	check_led_solid(PNP_STATUS_LED_RED, joined + LATE_MS);
	check_led_blink(PNP_STATUS_LED_GREEN, reset + LATE_MS, joined - LED_REFRESH_MS, LED_2HZ_MS,
			2U);
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, 0);
	host_down();
	check_disconnects(0U, 1U);
}

/*
 * A host that enumerates the device and never configures it: two time-outs
 * present the keyboard again, and the third arms the device, which presents
 * the drive alone in the keyboard's place.
 */
START_CASE(test_never_configured, CONFIG_TEST_START_NEVER_CONFIGURED)
{
	int64_t answered;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();

	/* The time-out runs from the presentation, and again from each presentation after it. */
	check_removed_after(answered, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	(void)check_no_host(3U);
}

/*
 * The same host at a statement in mid-payload: the payload's next
 * instruction, an LED command, never runs.
 */
START_CASE(test_statement_no_host, CONFIG_TEST_START_STATEMENT_NO_HOST)
{
	disk_prepare_volume(true, image_statement_red, sizeof(image_statement_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)check_statement_no_host();
	zassert_false(start_led_commanded(), "the LED command after the statement ran");
}

/* The same when the statement is the payload's last instruction: ARMING, not COMPLETE. */
START_CASE(test_last_statement_no_host, CONFIG_TEST_START_LAST_STATEMENT_NO_HOST)
{
	disk_prepare_volume(true, image_statement_red, STATEMENT_LAST_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)check_statement_no_host();
}

/*
 * A host that suspends the bus after each presentation and never configures
 * the keyboard: the suspend does not stop the time-out.
 */
START_CASE(test_suspend_unconfigured, CONFIG_TEST_START_SUSPEND_UNCONFIGURED)
{
	int64_t answered;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();
	host_suspend();

	check_removed_after(answered, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	for (int i = 0; i < 2; i++) {
		check_reconnected(false);
		host_suspend();
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	(void)check_no_host(3U);
}

/*
 * A configuration starts the count of time-outs again: two time-outs, then a
 * host that configures the keyboard and resets the bus within the hold-off,
 * then two more time-outs that present the keyboard again. Only the third
 * after the configuration arms the device.
 */
START_CASE(test_count_restarts, CONFIG_TEST_START_COUNT_RESTARTS)
{
	int64_t answered;
	int64_t joined;
	int64_t reset;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();

	check_removed_after(answered, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(true);
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");

	/* Halfway through the hold-off: the flow has seen the configuration by then. */
	k_sleep(K_TIMEOUT_ABS_MS(joined + (HOLD_OFF_MS / 2)));
	reset = k_uptime_get();
	host_reset();
	TC_PRINT("joined at %lld ms, reset at %lld ms\n", joined, reset);

	/* The time-out runs again from the look that finds the configuration gone. */
	check_removed_after(reset, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	check_reconnected(false);
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	(void)check_no_host(5U);
}

/*
 * A host that configures the keyboard shortly before the time-out: the
 * hold-off runs past it, and the keyboard is not presented again.
 */
START_CASE(test_late_configure, CONFIG_TEST_START_LATE_CONFIGURE)
{
	int64_t answered;
	int64_t since;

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
 * wait for the host: the thread wakes once, after both, and finds the
 * keyboard not configured. The time of the join tells the look of the
 * configuration: the hold-off runs from the join, and the time-out starts
 * again from that look, not from the presentation. The configuration after
 * the time-out adds no hold-off.
 */
START_CASE(test_configure_reset, CONFIG_TEST_START_CONFIGURE_RESET)
{
	int64_t answered;
	int64_t joined;
	int64_t resumed;
	int64_t since;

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
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	zassert_true(since >= (joined + HOLD_OFF_MS), "configured again %lld ms after the join",
		     since - joined);
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_prompt(since);
	check_complete(0U, 1U);
}

/*
 * A bus reset inside the payload's delay, and a new configuration: it adds no
 * hold-off, and the rest of the payload goes out at the delay's end.
 */
START_CASE(test_reset_reconfigure, CONFIG_TEST_START_RESET_RECONFIGURE)
{
	const struct host_report *reports;
	int64_t released;
	int64_t submitted;
	int64_t first;
	int64_t since;

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_true(pnp_usb_keyboard_ready(&first), "the keyboard is not configured");
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	host_enumerate(&desc);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	TC_PRINT("configured at %lld and %lld ms, a up at %lld ms\n", first, since, released);
	zassert_true(since > first, "the keyboard did not join a new configuration");
	zassert_true(since < (released + DELAY_MS - LATE_MS), "configured again after the delay");

	/* With a hold-off from the new configuration, b would wait for it. */
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	submitted = host_first_submit_ms(since);
	TC_PRINT("b submitted at %lld ms\n", submitted);
	zassert_between_inclusive(submitted - released, DELAY_MS - HOST_LAG_MS, DELAY_MS + LATE_MS,
				  "b submitted %lld ms after a", submitted - released);
	zassert_true(submitted < (since + HOLD_OFF_MS), "b waited for a hold-off");
	check_complete(0U, 0U);
}

/*
 * A bus reset inside the payload's delay, and a host that configures the
 * keyboard again only after more than three enumeration time-outs: the device
 * stays on the bus, the payload waits, and the report arrives once after the
 * configuration.
 */
START_CASE(test_reset_late_configure, CONFIG_TEST_START_RESET_LATE_CONFIGURE)
{
	int64_t since;

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_enumerate(&desc);

	k_msleep(PAST_TIMEOUTS_MS);
	check_disconnects(0U, 0U);
	check_running();

	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(since);
	check_no_more_reports(ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * A report in flight when the host resets the bus goes again after the new
 * configuration, and arrives once. A report that the host took just before a
 * reset does not go again: the next one to arrive is the one after it.
 */
START_CASE(test_reset_in_flight, CONFIG_TEST_START_RESET_IN_FLIGHT)
{
	const struct host_report *reports;
	int64_t since;
	size_t n;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* The H, then the e's key-down, which the host leaves in flight. */
	check_typed(reports_hello, HELLO_E_DOWN);
	zassert_true(WAIT_FOR(host_submit_count() > HELLO_E_DOWN, USEC_PER_SEC, k_msleep(1)),
		     "the e's key-down was not submitted");
	host_enumerate(&desc);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	host_clear_reports();
	zassert_ok(host_poll(1U, k_uptime_get() + 1000), "the e's key-down did not arrive");
	check_prompt(since);

	/* At once after the host took the e's key-down. */
	host_enumerate(&desc);
	host_configure();

	n = ARRAY_SIZE(reports_hello) - HELLO_E_DOWN;
	zassert_ok(host_poll(n, k_uptime_get() + 5000), "the text did not arrive");
	zassert_equal(host_reports(&reports), n);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(reports[i].data, reports_hello[HELLO_E_DOWN + i], REPORT_SIZE,
				  "report %zu", HELLO_E_DOWN + i);
	}

	check_no_more_reports(n);
	check_complete(0U, 0U);
}

/*
 * A host that configures the keyboard and takes no report for longer than
 * three enumeration time-outs: the device stays connected, and the payload
 * waits. When the host asks, the reports arrive in order, each once.
 */
START_CASE(test_polled_late, CONFIG_TEST_START_POLLED_LATE)
{
	int64_t since;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");

	/* The first report goes out at the end of the hold-off, and waits there. */
	k_sleep(K_TIMEOUT_ABS_MS(since + HOLD_OFF_MS + PAST_TIMEOUTS_MS));
	check_disconnects(0U, 0U);
	check_running();
	zassert_equal(host_submit_count(), 1U, "%zu reports submitted", host_submit_count());

	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_no_more_reports(ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
}

/*
 * image_hello, whose submits the keyboard refuses with @p errs in turn, and
 * then lets through.
 */
static void hello_refused_start(const int *errs, size_t count)
{
	host_refuse_submits(errs, count);
	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();
}

/*
 * image_hello arrives whole, each report once, though the keyboard refused
 * @p count submits: the one at @p i carried report @p indexes[i], before the
 * submit of that report that the keyboard accepted. The payload then ends.
 */
static void check_hello_refused(const size_t *indexes, size_t count)
{
	struct host_report refused[HELLO_REFUSED_MAX];
	size_t n;

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_no_more_reports(ARRAY_SIZE(reports_hello));
	zassert_equal(host_submit_count(), ARRAY_SIZE(reports_hello), "%zu reports submitted",
		      host_submit_count());

	n = host_refused(refused, ARRAY_SIZE(refused));
	zassert_equal(n, count, "%zu submits refused", n);
	for (size_t i = 0U; i < MIN(n, ARRAY_SIZE(refused)); i++) {
		zassert_mem_equal(refused[i].data, reports_hello[indexes[i]], REPORT_SIZE,
				  "refused submit %zu", i);
		zassert_true(host_submit_ms(indexes[i]) >= refused[i].ms,
			     "report %zu was accepted before its refusal at %lld ms", indexes[i],
			     refused[i].ms);
	}

	check_complete(0U, 0U);
}

/*
 * Submits that the keyboard refuses. The first report is refused once as not
 * configured and the third once as suspended: the wait for the host takes
 * each, and each goes again. The fifth, the e's key-down, is refused once with
 * an error that has no state to wait for: it goes again after a pause. Every
 * report arrives once.
 */
START_CASE(test_refused_submit, CONFIG_TEST_START_REFUSED_SUBMIT)
{
	static const int refusals[] = {-EACCES, 0, 0, -EPERM, 0, 0, -EIO};
	static const size_t refused[] = {0U, 2U, HELLO_E_DOWN};

	hello_refused_start(refusals, ARRAY_SIZE(refusals));
	check_hello_refused(refused, ARRAY_SIZE(refused));
}

/*
 * The e's key-down, refused five times in a row with errors that have no
 * state to wait for: it goes again after each refusal, and arrives once.
 */
START_CASE(test_refused_row, CONFIG_TEST_START_REFUSED_ROW)
{
	static const int refusals[] = {0, 0, 0, 0, -EIO, -ENOMEM, -EIO, -ENOMEM, -EIO};
	static const size_t refused[] = {
		HELLO_E_DOWN, HELLO_E_DOWN, HELLO_E_DOWN, HELLO_E_DOWN, HELLO_E_DOWN,
	};

	hello_refused_start(refusals, ARRAY_SIZE(refusals));
	check_hello_refused(refused, ARRAY_SIZE(refused));
}

/*
 * The e's key-down, refused once as the controller refuses a transfer on an
 * endpoint that a bus reset has just disabled. The wrap returns the error
 * before the real send, so nothing is in flight and the keyboard stays
 * configured: the case runs the way back of a refusal without a state to wait
 * for, a pause and a new try, and the report arrives once. It passes as well
 * when the refusal goes back to the wait for the host without the pause:
 * nothing in it tells the two ways apart.
 */
START_CASE(test_refused_nodev, CONFIG_TEST_START_REFUSED_NODEV)
{
	static const int refusals[] = {0, 0, 0, 0, -ENODEV};
	static const size_t refused[] = {HELLO_E_DOWN};

	hello_refused_start(refusals, ARRAY_SIZE(refusals));
	check_hello_refused(refused, ARRAY_SIZE(refused));
}

/*
 * The e's key-down, refused once as busy, as the keyboard library refuses a
 * report while another is in flight. The wrap returns the error before the
 * real send, and the report before it has finished, so nothing is in flight:
 * the case runs the way back of that refusal, the wait for a completion that
 * finds none and a new try, and the report arrives once. It passes as well
 * when the refusal takes the way of one without a state to wait for, with its
 * pause: nothing in it tells the two ways apart.
 */
START_CASE(test_refused_busy, CONFIG_TEST_START_REFUSED_BUSY)
{
	static const int refusals[] = {0, 0, 0, 0, -EBUSY};
	static const size_t refused[] = {HELLO_E_DOWN};

	hello_refused_start(refusals, ARRAY_SIZE(refusals));
	check_hello_refused(refused, ARRAY_SIZE(refused));
}

/*
 * The early end's release, refused once: the cut HOLD ends the payload with
 * its key down, and the keyboard refuses the empty report that lets it go,
 * with an error that has no state to wait for. The state is COMPLETE with
 * "invalid" at once, and the release goes again after a pause and arrives
 * once: no later report would let the key go.
 */
START_CASE(test_refused_release, CONFIG_TEST_START_REFUSED_RELEASE)
{
	static const int refusals[] = {0, -EIO};
	const struct host_report *reports;
	struct host_report refused;
	int64_t end;

	host_refuse_submits(refusals, ARRAY_SIZE(refusals));
	disk_prepare_volume(true, image_holds, HOLDS_CUT_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_held, 1U);
	(void)host_reports(&reports);
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_INVALID, STATE_WAIT_MS);
	zassert_true((end - reports[0].ms) <= LATE_MS, "the early end came %lld ms after the key",
		     end - reports[0].ms);
	zassert_true(WAIT_FOR(host_refused(NULL, 0U) > 0U, USEC_PER_SEC, k_msleep(1)),
		     "the release was not refused");

	zassert_ok(host_poll(ARRAY_SIZE(reports_held), k_uptime_get() + 1000),
		   "the release did not arrive");
	(void)host_reports(&reports);
	zassert_mem_equal(reports[1].data, reports_held[1], REPORT_SIZE,
			  "the release is not empty");
	zassert_equal(host_refused(&refused, 1U), 1U, "%zu submits refused",
		      host_refused(NULL, 0U));
	zassert_mem_equal(refused.data, reports_held[1], REPORT_SIZE,
			  "the refused report is not the release");
	zassert_true(host_submit_ms(1U) >= refused.ms,
		     "the release was accepted before its refusal");
	check_no_more_reports(ARRAY_SIZE(reports_held));
	zassert_equal(host_submit_count(), ARRAY_SIZE(reports_held), "%zu reports submitted",
		      host_submit_count());
	check_early_end();
}

/*
 * Two errors of the controller while the payload types, after the H and after
 * the e's key-down: the flow only counts and logs them, so the payload goes on
 * running with nothing latched, and every report arrives once.
 */
START_CASE(test_udc_errors, CONFIG_TEST_START_UDC_ERRORS)
{
	const struct host_report *reports;
	size_t n;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, HELLO_E_DOWN);
	host_udc_error();
	check_running();
	zassert_ok(host_poll(HELLO_E_DOWN + 1U, k_uptime_get() + 5000), "the e did not arrive");
	host_udc_error();
	check_running();

	zassert_ok(host_poll(ARRAY_SIZE(reports_hello), k_uptime_get() + 5000),
		   "the text did not arrive after the errors");
	n = host_reports(&reports);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(reports[i].data, reports_hello[i], REPORT_SIZE, "report %zu", i);
	}

	check_no_more_reports(n);
	zassert_equal(host_submit_count(), ARRAY_SIZE(reports_hello), "%zu reports submitted",
		      host_submit_count());
	check_complete(0U, 0U);
}

/* A short suspend in mid-payload: the payload goes on, and no report is lost. */
START_CASE(test_suspend_short, CONFIG_TEST_START_SUSPEND_SHORT)
{
	const struct host_report *reports;
	int64_t suspended;
	size_t n;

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
	check_running();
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
 * A suspend of three seconds, which begins as soon as a key has gone down:
 * nothing stops, the payload goes on running and no terminal indication shows.
 * After the resume the host receives the key's release and the rest of the
 * payload, each report once.
 */
START_CASE(test_suspend_key_down, CONFIG_TEST_START_SUSPEND_KEY_DOWN)
{
	const struct host_report *reports;
	int64_t suspended;
	size_t n;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();

	/* The test's thread is cooperative: the bus suspends while the e is down. */
	host_clear_reports();
	zassert_ok(host_poll(HELLO_E_DOWN + 1U, k_uptime_get() + 5000), "the text did not arrive");
	suspended = k_uptime_get();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(suspended + SUSPEND_LONG_MS));
	check_running();
	check_disconnects(0U, 0U);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, suspended), -1,
		      "red lit while the bus was suspended");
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
 * A suspend inside a delay of the payload: the delay ends on time, and the LED
 * command after it takes effect then. The report after it waits, and arrives
 * after the resume.
 */
START_CASE(test_suspend_in_delay, CONFIG_TEST_START_SUSPEND_IN_DELAY)
{
	const struct host_report *reports;
	int64_t suspended;
	int64_t released;
	int64_t resumed;
	int64_t red;

	disk_prepare_volume(true, image_delay_red, sizeof(image_delay_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	suspended = k_uptime_get();
	host_suspend();

	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + SUSPEND_SHORT_MS));
	red = fake_led_first_on(PNP_STATUS_LED_RED, suspended);
	TC_PRINT("a up at %lld ms, suspended at %lld ms, red at %lld ms\n", released, suspended,
		 red);
	zassert_between_inclusive(red - released, DELAY_MS - HOST_LAG_MS, DELAY_MS + LATE_MS,
				  "red came %lld ms after a", red - released);
	zassert_equal(host_first_submit_ms(suspended), -1,
		      "a report was submitted while the bus was suspended");
	check_running();

	resumed = k_uptime_get();
	host_resume();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_true(host_first_submit_ms(suspended) >= resumed,
		     "b was submitted before the resume");
	check_end(PNP_STATUS_LED_RED, 0U, 0U);
}

/*
 * A resume whose message does not reach the flow: the report that waits while
 * the bus is suspended looks again every SUSPENDED_LOOK_MS, and is submitted
 * within that time and a margin of the resume.
 */
START_CASE(test_resume_lost, CONFIG_TEST_START_RESUME_LOST)
{
	const struct host_report *reports;
	int64_t suspended;
	int64_t submitted;
	int64_t released;
	int64_t resuming;
	int64_t resumed;
	size_t count;

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	count = host_submit_count();
	host_suspend();
	suspended = k_uptime_get();

	/* b's first wait begins at the delay's end, with the bus suspended. */
	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + RESUME_LATE_MS));
	zassert_equal(host_submit_count(), count,
		      "a report was submitted while the bus was suspended");
	host_withhold_message(USBD_MSG_RESUME);
	resuming = k_uptime_get();
	host_resume();
	resumed = k_uptime_get();

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(host_withheld(), 1U, "%u messages withheld", host_withheld());
	submitted = host_first_submit_ms(resuming);
	TC_PRINT("resumed at %lld ms, b submitted at %lld ms\n", resumed, submitted);
	zassert_true(submitted >= 0, "b was submitted before the resume");
	zassert_true((submitted - resumed) <= (SUSPENDED_LOOK_MS + LATE_MS),
		     "b submitted %lld ms after the resume", submitted - resumed);

	/* The looks themselves, while the bus was suspended. */
	check_looks(suspended, resumed, SUSPENDED_LOOK_MS);
	check_complete(0U, 0U);
}

/*
 * A suspend that a bus reset ends while a report waits for the host's return:
 * the report waits for the new configuration, which adds no hold-off, and
 * arrives once.
 */
START_CASE(test_suspend_reset, CONFIG_TEST_START_SUSPEND_RESET)
{
	int64_t first;
	int64_t since;
	int64_t suspended;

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
	check_running();

	host_enumerate(&desc);
	zassert_false(pnp_usb_keyboard_suspended(), "the reset did not end the suspend");
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	zassert_true(since > first, "the keyboard did not join a new configuration");

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(since);
	check_no_more_reports(ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, suspended), -1,
		      "red lit after the suspend");
}

/*
 * Wakes inside a delay of the payload, a suspend and a resume, then a bus reset
 * and a new configuration: the report after the delay goes out at its end.
 */
START_CASE(test_delay_wakes, CONFIG_TEST_START_DELAY_WAKES)
{
	const struct host_report *reports;
	int64_t released;

	disk_prepare_volume(true, image_red_long_delay, sizeof(image_red_long_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	host_suspend();
	k_msleep(SUSPEND_SHORT_MS);
	host_resume();
	host_enumerate(&desc);
	host_configure();
	zassert_true(k_uptime_get() < (released + DELAY_LONG_MS - LATE_MS),
		     "the wakes came after the delay");

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	(void)host_reports(&reports);
	TC_PRINT("a up at %lld ms, b at %lld ms\n", released, reports[0].ms);
	zassert_between_inclusive(reports[0].ms - released, DELAY_LONG_MS - HOST_LAG_MS,
				  DELAY_LONG_MS + LATE_MS, "b came %lld ms after a",
				  reports[0].ms - released);
	check_end(PNP_STATUS_LED_RED, 0U, 0U);
}

/* LED_OFF, then the early end: its red blinking shows through LED_OFF. */
START_CASE(test_led_off_early_end, CONFIG_TEST_START_LED_OFF_EARLY_END)
{
	int64_t since;
	int64_t end;

	disk_prepare_volume(true, image_off_cut_hold, sizeof(image_off_cut_hold));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	end = check_early_end();

	/* Dark from LED_OFF, the first step, until the early end. */
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, end - LED_REFRESH_MS);
}

/*
 * LED_OFF, then a statement whose keyboard no host configures: the device
 * that the third time-out arms is not dark. Arming opens the LED's gates
 * again, the change of persona shows from the arming's removal on, and the
 * enumeration category and the host's storage countdown after it.
 */
START_CASE(test_led_off_no_host, CONFIG_TEST_START_LED_OFF_NO_HOST)
{
	int64_t armed;
	int64_t since;
	int64_t shown;

	disk_prepare_volume(true, image_off_statement, sizeof(image_off_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	armed = check_statement_no_host();

	/* Dark from LED_OFF until the arming: the presentations and their waits show nothing. */
	shown = fake_led_first_on(PNP_STATUS_LED_RED, since + HOLD_OFF_MS + LATE_MS);
	TC_PRINT("red again at %lld ms, the arming's removal at %lld ms\n", shown, armed);
	zassert_between_inclusive(shown, armed - LATE_MS, armed + LATE_MS,
				  "red again at %lld ms, the arming's removal at %lld ms", shown,
				  armed);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, shown);
}

/*
 * A bare LED_R shows between key strokes, and injecting's green blink paints
 * over it while keys go out. The payload ends red.
 */
START_CASE(test_led_red_strokes, CONFIG_TEST_START_LED_RED_STROKES)
{
	const struct host_report *reports;
	int64_t since;
	int64_t a;
	int64_t b;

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
START_CASE(test_led_red_end, CONFIG_TEST_START_LED_RED_END)
{
	disk_prepare_volume(true, image_a_red, sizeof(image_a_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_end(PNP_STATUS_LED_RED, 0U, 0U);
}

/*
 * The enumeration category: from the presentation to the end of the hold-off,
 * and again from a bus reset inside a delay of the payload to the new
 * configuration. The payload's red shows in between.
 */
START_CASE(test_led_enumeration, CONFIG_TEST_START_LED_ENUMERATION)
{
	const struct host_report *reports;
	int64_t answered;
	int64_t released;
	int64_t joined;
	int64_t since;
	int64_t reset;
	int64_t a;
	int64_t b;

	disk_prepare_volume(true, image_red_long_delay, sizeof(image_red_long_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();
	k_sleep(K_TIMEOUT_ABS_MS(answered + ENUMERATION_SHOWN_MS));
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	a = reports[0].ms;
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_RESET_MS));
	reset = k_uptime_get();
	host_enumerate(&desc);
	k_sleep(K_TIMEOUT_ABS_MS(reset + ENUMERATION_SHOWN_MS));
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	(void)host_reports(&reports);
	b = reports[0].ms;
	TC_PRINT("answered at %lld ms, configured at %lld ms, a at %lld ms\n", answered, since, a);
	TC_PRINT("reset at %lld ms, configured at %lld ms, b at %lld ms\n", reset, joined, b);
	check_end(PNP_STATUS_LED_RED, 0U, 0U);

	/* The attack mode change shows first, for its minimum time of one 5 Hz period. */
	check_led_blink(PNP_STATUS_LED_GREEN, answered + LED_5HZ_MS + LATE_MS,
			since + HOLD_OFF_MS - LED_REFRESH_MS, LED_2HZ_MS, 3U);
	check_led_steady(PNP_STATUS_LED_RED, a + STROKE_NEXT_MS + LED_TAIL_MS + LATE_MS,
			 reset - LED_REFRESH_MS);
	check_led_blink(PNP_STATUS_LED_GREEN, reset + LATE_MS, joined - LED_REFRESH_MS, LED_2HZ_MS,
			2U);
	check_led_steady(PNP_STATUS_LED_RED, joined + LATE_MS, b - LED_REFRESH_MS);
}

/*
 * DISABLE_SYSTEM_LEDS hides the attack-mode change of a new identity and its
 * enumeration, and leaves idle green at the end. The configuration of the new
 * identity adds no hold-off.
 */
START_CASE(test_system_leds_off, CONFIG_TEST_START_SYSTEM_LEDS_OFF)
{
	int64_t since;
	int64_t connected;
	int64_t joined;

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
	check_prompt(joined);
	check_complete(0U, 1U);

	/* No red after the first step, and dark while the new identity waits for the host. */
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, since + HOLD_OFF_MS + LATE_MS), -1,
		      "red lit after DISABLE_SYSTEM_LEDS");
	check_led_steady(PNP_STATUS_LED_OFF, connected + LATE_MS, joined);
}

/*
 * FALSE on $_INJECTING_LEDS_ENABLED hides processing and injecting: the
 * payload runs and types in the dark. Idle green shows at the end.
 */
START_CASE(test_injecting_leds_off, CONFIG_TEST_START_INJECTING_LEDS_OFF)
{
	int64_t since;
	int64_t end;

	disk_prepare_volume(true, image_injecting_off, sizeof(image_injecting_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	end = check_complete(0U, 0U);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, end - LED_REFRESH_MS);
}

/* LED_OFF, then the end: the payload types in the dark, and the end shows no idle green. */
START_CASE(test_led_off_end, CONFIG_TEST_START_LED_OFF_END)
{
	int64_t since;

	disk_prepare_volume(true, image_off_a, sizeof(image_off_a));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_end(PNP_STATUS_LED_OFF, 0U, 0U);
	check_led_steady(PNP_STATUS_LED_OFF, since + HOLD_OFF_MS + LATE_MS, k_uptime_get());
}

/*
 * The reserved variables of the persona: 0 for all three before the first
 * identity and under OFF; under a set its mode and its ids in their register
 * form. A report before the first identity is dropped at once. The card worker
 * lends the card for the drive's presentation.
 */
START_CASE(test_storage_registers, CONFIG_TEST_START_STORAGE_REGISTERS)
{
	struct host_call withdraw;
	struct host_call quiet;
	struct host_call removal;

	disk_prepare_volume(true, image_storage_registers, sizeof(image_storage_registers));
	disk_set_init(0, 0, true);
	check_persona_values(0U, 0U, 0U);
	check_report_dropped();
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();

	/* OFF takes the drive off the bus, after a pause of the host and the withdraw. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);

	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_2z1a1, ARRAY_SIZE(reports_2z1a1));
	check_complete(0U, 1U);
}

/*
 * An empty serial number: the drive takes the default one, as the device
 * presents no set with the drive without it, and the keyboard keeps it empty.
 * The card worker lends the card for the drive's presentation.
 */
START_CASE(test_empty_serial, CONFIG_TEST_START_EMPTY_SERIAL)
{
	disk_prepare_volume(true, image_empty_serial, sizeof(image_empty_serial));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	host_attach(&desc);
	check_desc(CONFIG_PNP_USB_DEFAULT_VID, CONFIG_PNP_USB_DEFAULT_PID, DEFAULT_NAME,
		   DEFAULT_NAME, "");
	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_complete(0U, 1U);
}

/*
 * A statement of the persona presented changes nothing: no removal and no
 * wait. A new product id, and then a new mode with the same ids, each present
 * their set again.
 */
START_CASE(test_same_persona, CONFIG_TEST_START_SAME_PERSONA)
{
	struct host_call lend;
	int64_t joined;

	disk_prepare_volume(true, image_same_persona, sizeof(image_same_persona));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	check_disconnects(0U, 0U);
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "a set was removed");

	/* The new product id. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID + 1U, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	check_prompt(joined);

	/* The new mode, with the same ids. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID + 1U, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_complete(0U, 2U);
}

/*
 * After a leading OFF the drive alone is entered like any later set: the card
 * worker ends without a lend, and the flow lends the card once the detach time
 * has passed, before the presentation. The first command finds the medium.
 * The change of persona shows through the lend, and the enumeration category
 * through the wait for the host and the hold-off.
 */
START_CASE(test_off_storage, CONFIG_TEST_START_OFF_STORAGE)
{
	struct host_call lend;
	int64_t connected;
	int64_t removed;

	disk_prepare_volume(true, image_leading_off_storage, sizeof(image_leading_off_storage));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, SLOW_LEND_MS);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	removed = host_removed_ms();

	host_attach(&desc);
	connected = host_connect_ms();
	check_desc_default();
	lend_wait(1U, 1000, &lend);
	check_lend_first(&lend, removed);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the worker lent");
	zassert_true((lend.returned_ms - lend.called_ms) >= SLOW_LEND_MS, "the lend took %lld ms",
		     lend.returned_ms - lend.called_ms);

	k_sleep(K_TIMEOUT_ABS_MS(connected + ENUMERATION_SHOWN_MS));
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	check_complete(1U, 0U);

	TC_PRINT("removed at %lld ms, lent from %lld to %lld ms, connected at %lld ms\n", removed,
		 lend.called_ms, lend.returned_ms, connected);
	check_led_red_blink(lend.called_ms, lend.returned_ms, LED_5HZ_MS,
			    (SLOW_LEND_MS / LED_5HZ_MS) - 1);
	check_led_blink(PNP_STATUS_LED_GREEN, connected + LED_5HZ_MS + LATE_MS,
			host_config_ms() + HOLD_OFF_MS - LED_REFRESH_MS, LED_2HZ_MS, 3U);
}

/*
 * With the lend at the configuration: the card worker and the presentation
 * lend nothing, the first look of the flow that finds the drive configured
 * lends the card, and the host's first command comes while the lend takes
 * long. The host then takes the configuration back inside the hold-off: a
 * time-out from the look that found it gone presents the drive again, after a
 * pause of the host and the withdraw, and the next configuration lends the
 * card again.
 */
START_CASE(test_storage_lend_last, CONFIG_TEST_START_STORAGE_LEND_LAST)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call lend;
	int64_t configured;
	int64_t reset;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, LEND_LAST_INIT_MS);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");
	host_configure();
	configured = host_config_ms();
	host_drive_lun(&lun);
	check_no_medium();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U,
		      "the lend returned before the host's command");

	lend_wait(1U, LEND_LAST_INIT_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(lend.functions, PNP_USB_FN_DRIVE, "set 0x%x presented at the lend",
		      lend.functions);
	zassert_true(lend.called_ms >= configured, "lent %lld ms before the configuration",
		     configured - lend.called_ms);
	check_medium();

	reset = k_uptime_get();
	zassert_true(reset < (configured + HOLD_OFF_MS), "the reset came after the hold-off");
	host_reset();

	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(reset + CONFIG_PNP_START_ENUM_TIMEOUT_MS +
						      DRIVE_QUIET_MS + 1000)),
		   "the drive was not presented again");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	TC_PRINT("reset at %lld ms, the time-out at %lld ms\n", reset, quiet.called_ms);
	zassert_between_inclusive(quiet.called_ms - reset, CONFIG_PNP_START_ENUM_TIMEOUT_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "the time-out came %lld ms after the reset",
				  quiet.called_ms - reset);

	host_attach(&desc);
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "lent before the configuration");
	host_configure();
	lend_wait(2U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true(lend.called_ms >= host_config_ms(), "lent before the configuration");
	host_drive_lun(&lun);
	check_medium();
	check_complete(0U, 1U);
}

/*
 * The set of both, with the lend at the configuration. The host reset the bus
 * during a card call of the look that first found the set configured, a call
 * that returned at @p returned_ms, after the hold-off, and did not configure
 * the set again. The wait for the host did not end on what that look found:
 * no report was submitted, and a time-out from the look after the call, which
 * found the configuration gone, presented the set again after a pause of the
 * host and the withdraw. The host then configures the set, which is lent
 * again, and the text arrives.
 */
static void check_reset_presented(int64_t returned_ms)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call lend;

	zassert_true(returned_ms > (host_first_config_ms() + HOLD_OFF_MS),
		     "the card call returned %lld ms after the first configuration",
		     returned_ms - host_first_config_ms());
	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(
			   returned_ms + CONFIG_PNP_START_ENUM_TIMEOUT_MS + DRIVE_QUIET_MS + 1000)),
		   "the set was not presented again");
	zassert_equal(host_submit_count(), 0U, "a report was submitted");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	TC_PRINT("the card call returned at %lld ms, the time-out at %lld ms\n", returned_ms,
		 quiet.called_ms);
	zassert_between_inclusive(quiet.called_ms - returned_ms, CONFIG_PNP_START_ENUM_TIMEOUT_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "the time-out came %lld ms after the card call",
				  quiet.called_ms - returned_ms);

	host_attach(&desc);
	check_desc_default();
	host_configure();
	lend_wait(2U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_true(lend.called_ms >= host_config_ms(), "lent before the configuration");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
}

/*
 * With the lend at the configuration and a card slow enough that the lend
 * outlasts the hold-off: the host resets the bus while the lend runs, and
 * does not configure the set again. The set is presented again.
 */
START_CASE(test_lend_last_reset, CONFIG_TEST_START_LEND_LAST_RESET)
{
	struct host_call lend;
	int64_t reset;

	disk_prepare_volume(true, image_hid_storage_b, sizeof(image_hid_storage_b));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");
	host_configure();

	/* The lend runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= LEND_INIT, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the card was not lent");
	reset = k_uptime_get();
	host_reset();

	lend_wait(1U, PAST_HOLD_INIT_MS + 1000, &lend);
	TC_PRINT("first configuration at %lld ms, reset at %lld ms\n", host_first_config_ms(),
		 reset);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true(lend.called_ms <= reset, "lent after the reset");
	check_reset_presented(lend.returned_ms);
	check_complete(0U, 1U);
}

/*
 * The drive alone, and a host that never configures it: each of the first two
 * time-outs leaves the drive after a pause of the host and the withdraw, and
 * presents it again with the card lent first. The third arms the device, which
 * presents that persona already: it stays, lent, with no removal and no new
 * enumeration, and the host finds the medium. The armed device drops a report
 * at once, and its persona reads 0.
 */
START_CASE(test_storage_no_host, CONFIG_TEST_START_STORAGE_NO_HOST)
{
	struct host_call withdraws[2];
	struct host_call removals[2];
	struct host_call quiets[2];
	struct host_call lends[3];
	int64_t armed;
	int64_t from;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	from = k_uptime_get();
	check_desc_default();
	for (int i = 0; i < 2; i++) {
		check_removed_after(from, CONFIG_PNP_START_ENUM_TIMEOUT_MS + DRIVE_QUIET_MS);
		host_attach(&desc);
		check_desc_default();
		from = host_connect_ms();
	}

	/* The third time-out runs from the third presentation. */
	armed = check_state(PNP_START_ARMING, PNP_START_ERROR_NONE,
			    CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000);
	TC_PRINT("presented at %lld ms, armed at %lld ms\n", from, armed);
	zassert_between_inclusive(armed - from, CONFIG_PNP_START_ENUM_TIMEOUT_MS - HOST_LAG_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "armed %lld ms after the presentation", armed - from);
	zassert_equal(host_wait_removed(K_MSEC(QUIET_MS)), -EAGAIN, "the drive left the bus");
	check_disconnects(0U, 2U);

	calls_get(HOST_CALL_QUIET, quiets, 2U);
	calls_get(HOST_CALL_WITHDRAW, withdraws, 2U);
	calls_get(HOST_CALL_REMOVE, removals, 2U);
	calls_get(HOST_CALL_LEND, lends, 3U);
	for (size_t i = 0U; i < 2U; i++) {
		check_leave(&quiets[i], &withdraws[i], &removals[i]);
	}

	/* The worker lent for the presentation that took the early connect over, the flow after. */
	for (size_t i = 0U; i < 3U; i++) {
		zassert_ok(lends[i].ret, "lend %zu failed (%d)", i, lends[i].ret);
		zassert_equal(lends[i].functions, 0U, "set 0x%x presented at lend %zu",
			      lends[i].functions, i);
		zassert_equal(lends[i].caller, (i == 0U) ? HOST_CALLER_WORKER : HOST_CALLER_FLOW,
			      "lend %zu made by the other thread", i);
	}

	/* Lent as it is: arming made no lend. */
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 3U, "arming lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	check_persona_values(0U, 0U, 0U);
	check_report_dropped();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 2U, 1U);
}

/*
 * A card that is missing at the card worker's lend: the set is presented all
 * the same, the drive shows no medium, the payload goes on, and nothing is
 * latched.
 */
START_CASE(test_lend_no_card, CONFIG_TEST_START_LEND_NO_CARD)
{
	struct host_call present;
	struct host_call lend;

	disk_prepare_volume(true, image_hid_storage_b, sizeof(image_hid_storage_b));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, -ENODEV, 0);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	lend_wait(1U, 1000, &lend);
	check_worker_lend(&lend, &present);
	zassert_equal(lend.ret, -ENODEV, "the lend returned %d", lend.ret);
	zassert_false(pnp_drive_is_lent(), "the drive is lent");
	host_drive_lun(&lun);
	check_no_medium();
	check_running();

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * A host that reads the drive without a pause at a change of persona: the
 * wait for a pause ends at DRIVE_QUIET_LIMIT_MS without one, the card is
 * withdrawn all the same, and the removal of the drive follows at once. The
 * change shows through the wait. The card worker lent the card for the drive's
 * presentation.
 */
START_CASE(test_quiet_limit, CONFIG_TEST_START_QUIET_LIMIT)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	int64_t stopped;
	int64_t joined;
	uint32_t reads;

	disk_prepare_volume(true, image_storage_keyboard, sizeof(image_storage_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	/* Until the device leaves the bus: through the hold-off, the delay and the change. */
	reads = host_drive_read_on(&lun);
	stopped = k_uptime_get();
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the drive did not leave");

	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("%u reads until %lld ms; pause from %lld to %lld ms: %d; removal at %lld ms\n",
		 reads, stopped, quiet.called_ms, quiet.returned_ms, quiet.ret, removal.called_ms);
	zassert_true(reads > 0U, "no read passed");
	zassert_true(stopped >= quiet.returned_ms, "the host stopped reading before the limit");
	zassert_equal(quiet.ret, -EAGAIN, "the wait for a pause returned %d", quiet.ret);
	zassert_between_inclusive(quiet.returned_ms - quiet.called_ms, DRIVE_QUIET_LIMIT_MS,
				  DRIVE_QUIET_LIMIT_MS + LATE_MS, "the wait took %lld ms",
				  quiet.returned_ms - quiet.called_ms);
	zassert_true(withdraw.lent && (withdraw.called_ms >= quiet.returned_ms),
		     "no withdraw after the wait");
	zassert_false(removal.lent, "the drive was lent at the removal");
	zassert_ok(removal.ret, "the removal failed (%d)", removal.ret);
	zassert_true((removal.called_ms - quiet.returned_ms) <= LATE_MS,
		     "removed %lld ms after the wait", removal.called_ms - quiet.returned_ms);

	host_attach(&desc);
	check_desc_default();
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_prompt(joined);
	check_complete(0U, 1U);

	check_led_red_blink(quiet.called_ms + LATE_MS, quiet.returned_ms, LED_5HZ_MS,
			    (DRIVE_QUIET_LIMIT_MS / LED_5HZ_MS) - 2);
}

/*
 * The drive alone, and a configuration whose message the flow never gets:
 * every wait of the flow under the drive alone ends within DRIVE_LOOK_MS, in
 * the wait for the host, in the payload's delay and after the end. The
 * hold-off runs from the look that saw the configuration. The card worker
 * lent the card for the drive's presentation.
 */
START_CASE(test_storage_look_withheld, CONFIG_TEST_START_STORAGE_LOOK_WITHHELD)
{
	int64_t answered;
	int64_t configured;
	int64_t end;

	disk_prepare_volume(true, image_storage_long_delay, sizeof(image_storage_long_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	answered = k_uptime_get();
	check_desc_default();
	check_first_lend();
	host_withhold_message(USBD_MSG_CONFIGURATION);
	host_configure();
	configured = host_config_ms();

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE,
			  HOLD_OFF_MS + DELAY_LONG_MS + DRIVE_LOOK_MS + 1000);
	zassert_equal(host_withheld(), 1U, "%u messages withheld", host_withheld());
	TC_PRINT("answered at %lld ms, configured at %lld ms, the end at %lld ms\n", answered,
		 configured, end);
	zassert_between_inclusive(end - configured, HOLD_OFF_MS + DELAY_LONG_MS,
				  HOLD_OFF_MS + DELAY_LONG_MS + DRIVE_LOOK_MS + LATE_MS,
				  "the end came %lld ms after the configuration", end - configured);
	check_looks(answered, end, DRIVE_LOOK_MS);

	k_sleep(K_TIMEOUT_ABS_MS(end + (3 * DRIVE_LOOK_MS) + LATE_MS));
	check_looks(end, end + (3 * DRIVE_LOOK_MS), DRIVE_LOOK_MS);
	check_complete(0U, 0U);
}

/*
 * A later set with the drive whose presentation fails: the card, lent before
 * the presentation, goes back at once, without a wait for a pause of the
 * host, and nothing is latched. The wait for the host times out and presents
 * the set again, with the card lent first, and the payload goes on under it.
 */
START_CASE(test_present_fails, CONFIG_TEST_START_PRESENT_FAILS)
{
	struct host_call presents[3];
	struct host_call withdraw;
	struct host_call lends[2];
	int64_t joined;

	disk_prepare_volume(true, image_hid_storage_late, sizeof(image_hid_storage_late));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	/* Inside the delay: the presentation of the set of both will fail. */
	host_fail_present(-EIO);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	lend_wait(1U, 1000, &lends[0]);
	calls_get(HOST_CALL_PRESENT, presents, 2U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	TC_PRINT("lent from %lld to %lld ms; presented from %lld to %lld ms: %d; withdrawn at "
		 "%lld ms\n",
		 lends[0].called_ms, lends[0].returned_ms, presents[1].called_ms,
		 presents[1].returned_ms, presents[1].ret, withdraw.called_ms);
	zassert_ok(lends[0].ret, "the lend failed (%d)", lends[0].ret);
	zassert_equal(lends[0].functions, 0U, "set 0x%x presented at the lend", lends[0].functions);
	zassert_equal(presents[1].ret, -EIO, "the presentation returned %d", presents[1].ret);
	zassert_true(presents[1].lent && (presents[1].called_ms >= lends[0].returned_ms),
		     "the card was not lent before the presentation");
	zassert_true(withdraw.lent, "the drive was not lent at the withdraw");
	zassert_equal(withdraw.functions, 0U, "set 0x%x presented at the withdraw",
		      withdraw.functions);
	zassert_ok(withdraw.ret, "the withdraw reported %d", withdraw.ret);
	zassert_between_inclusive(withdraw.called_ms - presents[1].returned_ms, 0, LATE_MS,
				  "withdrawn %lld ms after the presentation",
				  withdraw.called_ms - presents[1].returned_ms);
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_false(pnp_drive_is_lent(), "the drive is lent");
	check_running();

	/* The wait for the host times out, and presents the set again. */
	zassert_ok(host_wait_connect(K_TIMEOUT_ABS_MS(presents[1].returned_ms +
						      CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000)),
		   "the set was not presented again");
	host_enumerate(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lends[1]);
	calls_get(HOST_CALL_PRESENT, presents, 3U);
	zassert_ok(lends[1].ret, "the lend failed (%d)", lends[1].ret);
	zassert_between_inclusive(lends[1].called_ms - presents[1].returned_ms,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "lent again %lld ms after the presentation that failed",
				  lends[1].called_ms - presents[1].returned_ms);
	zassert_ok(presents[2].ret, "the presentation failed (%d)", presents[2].ret);
	zassert_true(presents[2].lent && (presents[2].called_ms >= lends[1].returned_ms),
		     "the card was not lent before the presentation");

	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
	check_complete(0U, 1U);
}

/*
 * OFF out of the drive, under a host that reads it without a pause: the
 * change shows through the whole wait for a pause, which ends at
 * DRIVE_QUIET_LIMIT_MS, and its indication is over once the drive has left.
 * The card worker lent the card for the drive's presentation.
 */
START_CASE(test_off_quiet_limit, CONFIG_TEST_START_OFF_QUIET_LIMIT)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	int64_t stopped;
	int64_t end;
	uint32_t reads;

	disk_prepare_volume(true, image_storage_off, sizeof(image_storage_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	/* Until the device leaves the bus: through the hold-off and the change. */
	reads = host_drive_read_on(&lun);
	stopped = k_uptime_get();
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the drive did not leave");

	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("%u reads until %lld ms; pause from %lld to %lld ms: %d; removal from %lld to "
		 "%lld ms\n",
		 reads, stopped, quiet.called_ms, quiet.returned_ms, quiet.ret, removal.called_ms,
		 removal.returned_ms);
	zassert_true(reads > 0U, "no read passed");
	zassert_true(stopped >= quiet.returned_ms, "the host stopped reading before the limit");
	zassert_equal(quiet.ret, -EAGAIN, "the wait for a pause returned %d", quiet.ret);
	zassert_between_inclusive(quiet.returned_ms - quiet.called_ms, DRIVE_QUIET_LIMIT_MS,
				  DRIVE_QUIET_LIMIT_MS + LATE_MS, "the wait took %lld ms",
				  quiet.returned_ms - quiet.called_ms);
	zassert_true(withdraw.lent && (withdraw.called_ms >= quiet.returned_ms),
		     "no withdraw after the wait");
	zassert_false(removal.lent, "the drive was lent at the removal");
	zassert_ok(removal.ret, "the removal failed (%d)", removal.ret);

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_disconnects(0U, 1U);
	zassert_equal(disk_deinits(), 1U + lends_taken(), "%u DEINITs", disk_deinits());

	/* The change shows until the removal has returned, and not after it. */
	check_led_red_blink(quiet.called_ms + LATE_MS, removal.returned_ms, LED_5HZ_MS,
			    (DRIVE_QUIET_LIMIT_MS / LED_5HZ_MS) - 2);
	check_led_solid(PNP_STATUS_LED_GREEN, end + LED_TAIL_MS + LATE_MS);
	/* Read last: the record now holds the whole time since the removal. */
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_RED, removal.returned_ms + LATE_MS), -1,
		      "red after the removal");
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
 * A payload that only restarts: none of its steps waits, and nothing ends it.
 * The flow still pauses between bursts of steps, so that a thread below it
 * runs, and the payload goes on running.
 */
START_CASE(test_restart_only, CONFIG_TEST_START_RESTART_ONLY)
{
	atomic_val_t runs;
	int64_t since;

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
	zassert_true(runs > 0, "no thread below the flow ran in %d ms", RESTART_RUN_MS);
	check_running();
	zassert_true(flow_alive(), "the flow's thread ended");
}

/*
 * A saved keyboard, restored after the drive alone: the restore leaves the
 * drive as a statement would, and presents the saved keyboard again, which
 * the payload then reads.
 */
START_CASE(test_restore_keyboard, CONFIG_TEST_START_RESTORE_KEYBOARD)
{
	struct host_call removals[2];
	struct host_call withdraw;
	struct host_call quiet;
	int64_t joined;

	disk_prepare_volume(true, image_restore_keyboard, sizeof(image_restore_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);

	/* The host leaves the drive idle: the restore follows its configuration at once. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, removals, 2U);
	check_leave(&quiet, &withdraw, &removals[1]);

	check_typed(reports_1z1, ARRAY_SIZE(reports_1z1));
	check_prompt(joined);
	check_complete(0U, 2U);
}

/*
 * A saved OFF, restored after a keyboard: the restore takes the keyboard off
 * the bus, and under it the payload reads 0 for the persona's variables.
 */
START_CASE(test_restore_off, CONFIG_TEST_START_RESTORE_OFF)
{
	struct host_call removal;
	int64_t joined;

	disk_prepare_volume(true, image_restore_off, sizeof(image_restore_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	zassert_equal(removal.functions, PNP_USB_FN_KEYBOARD, "set 0x%x removed",
		      removal.functions);
	host_attach(&desc);
	check_desc_default();
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
	check_complete(1U, 1U);
}

/* A restore of an empty slot, and one of the persona presented, change nothing. */
START_CASE(test_restore_idle, CONFIG_TEST_START_RESTORE_IDLE)
{
	disk_prepare_volume(true, image_restore_idle, sizeof(image_restore_idle));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* A payload that begins with a restore has no leading statement: the default keyboard. */
	check_identity_default();
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "a set was removed");
	check_complete(0U, 0U);
}

/*
 * The slot keeps its persona across a restart of the payload: the restore
 * that found it empty in the first run presents the saved keyboard in the
 * second, at once after the leading statement's.
 */
START_CASE(test_slot_restart, CONFIG_TEST_START_SLOT_RESTART)
{
	int64_t joined;

	disk_prepare_volume(true, image_slot_restart, sizeof(image_slot_restart));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* The first run: the restore finds the slot empty. */
	check_identity(TEST_VID, TEST_PID + 1U, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();

	/* The second run: the leading statement, then the restore of the saved keyboard. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID + 1U, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	TC_PRINT("configured at %lld ms, removed at %lld ms\n", host_config_ms(),
		 host_removed_ms());
	zassert_true((host_removed_ms() - host_config_ms()) <= PROMPT_MS,
		     "removed %lld ms after the configuration",
		     host_removed_ms() - host_config_ms());
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_prompt(joined);

	/* The third run's leading statement: the host leaves it unconfigured, and the case ends. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID + 1U, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	check_running();
}

/* $_HOST_CONFIGURATION_REQUEST_COUNT, as the port answers it now. */
static uint16_t request_count_read(void)
{
	uint16_t value;

	zassert_true(start_port.reserved_get(NULL, ID_REQUEST_COUNT, &value),
		     "the port does not answer the request count");

	return value;
}

/*
 * The host's request count. The payload reads the requests for the
 * configuration descriptor since the boot: one, at the default keyboard's
 * configuration. A write of 0 and a new presentation read that presentation's
 * one request. After a write of 65534, two more requests of the host read
 * 65535, the largest value of the variable.
 */
START_CASE(test_request_count, CONFIG_TEST_START_REQUEST_COUNT)
{
	uint16_t value;

	disk_prepare_volume(true, image_request_count, sizeof(image_request_count));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a1, ARRAY_SIZE(reports_a1));

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	check_typed(reports_1b, ARRAY_SIZE(reports_1b));

	value = request_count_read();
	zassert_equal(value, 65534U, "count %u after the write", value);
	host_request_config();
	value = request_count_read();
	zassert_equal(value, UINT16_MAX, "count %u after one request", value);
	host_request_config();
	value = request_count_read();
	zassert_equal(value, UINT16_MAX, "count %u after two requests", value);
	check_complete(0U, 1U);
}

/*
 * The count goes on across restarts of the payload: each run types the count
 * that it reads, then writes the count with 2 added. Between two runs the host
 * requests the configuration descriptor, once, then twice.
 */
START_CASE(test_request_restart, CONFIG_TEST_START_REQUEST_RESTART)
{
	disk_prepare_volume(true, image_request_restart, sizeof(image_request_restart));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* The default keyboard's configuration made the first request. */
	check_identity_default();
	check_typed(reports_a1, ARRAY_SIZE(reports_a1));
	/* 1 and 2 written, and one request. */
	host_request_config();
	check_typed(reports_a4, ARRAY_SIZE(reports_a4));
	/* 4 and 2 written, and two requests. */
	host_request_config();
	host_request_config();
	check_typed(reports_a8, ARRAY_SIZE(reports_a8));
	check_running();
}

/*
 * The count goes on across the arming's presentation: a write of 7, then a
 * statement whose keyboard no host configures. The host configures the armed
 * device's drive once, and the port answers 8.
 */
START_CASE(test_request_arming, CONFIG_TEST_START_REQUEST_ARMING)
{
	uint16_t value;

	disk_prepare_volume(true, image_request_arming, sizeof(image_request_arming));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)check_statement_no_host();
	value = request_count_read();
	zassert_equal(value, 8U, "count %u after the arming's configuration", value);
}

/* Any start but a power-on arms the device, and the payload is not read. */
START_CASE(test_cause_other, CONFIG_TEST_START_CAUSE_OTHER)
{
	check_cause(PNP_START_CAUSE_OTHER);
}

START_CASE(test_cause_update, CONFIG_TEST_START_CAUSE_UPDATE)
{
	check_cause(PNP_START_CAUSE_UPDATE);
}

START_CASE(test_cause_restart, CONFIG_TEST_START_CAUSE_RESTART)
{
	check_cause(PNP_START_CAUSE_RESTART);
}

START_CASE(test_cause_debug, CONFIG_TEST_START_CAUSE_DEBUG)
{
	check_cause(PNP_START_CAUSE_DEBUG);
}

START_CASE(test_cause_watchdog, CONFIG_TEST_START_CAUSE_WATCHDOG)
{
	check_cause(PNP_START_CAUSE_WATCHDOG);
}

START_CASE(test_cause_fault, CONFIG_TEST_START_CAUSE_FAULT)
{
	check_cause(PNP_START_CAUSE_FAULT);
}

/* The rule names the power-on alone: a cause that the library does not know yet arms too. */
START_CASE(test_cause_beyond, CONFIG_TEST_START_CAUSE_BEYOND)
{
	check_cause(CAUSE_BEYOND);
}

/* A lend in arming that finds no card latches "no card". */
START_CASE(test_cause_no_card, CONFIG_TEST_START_CAUSE_NO_CARD)
{
	check_cause_lend_fails(-ENODEV);
}

/* A card that does not initialise at either of the lend's two tries counts as no card. */
START_CASE(test_cause_card_fails, CONFIG_TEST_START_CAUSE_CARD_FAILS)
{
	check_cause_lend_fails(-EIO);
}

/* The record of a card write as the start finds it: the case writes it before the flow starts. */
static void mark_plant(uint32_t word, uint32_t check)
{
	start_mark.word = word;
	start_mark.check = check;
}

static bool mark_is_valid(void)
{
	return (start_mark.word == START_MARK_WORD) && (start_mark.check == ~START_MARK_WORD);
}

/*
 * A power-on that finds the record of a card write valid follows a restart
 * during a write: the start clears the record and goes on as a start of
 * another cause does. The device arms with no error and reads nothing of the
 * card.
 */
START_CASE(test_mark_power, CONFIG_TEST_START_MARK_POWER)
{
	mark_plant(START_MARK_WORD, ~START_MARK_WORD);
	check_cause(PNP_START_CAUSE_POWER);
	zassert_false(mark_is_valid(), "the start left the record valid");
}

/* A start of another cause clears a valid record as well, and arms for its cause. */
START_CASE(test_mark_cause, CONFIG_TEST_START_MARK_CAUSE)
{
	mark_plant(START_MARK_WORD, ~START_MARK_WORD);
	check_cause(PNP_START_CAUSE_WATCHDOG);
	zassert_false(mark_is_valid(), "the start left the record valid");
}

/* A record with one word wrong is not valid: the payload runs, and the start leaves the record. */
START_CASE(test_mark_word, CONFIG_TEST_START_MARK_WORD)
{
	mark_plant(START_MARK_WORD, START_MARK_WORD);
	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
	zassert_equal(start_mark.word, START_MARK_WORD, "the first word is 0x%08x",
		      start_mark.word);
	zassert_equal(start_mark.check, START_MARK_WORD, "the check word is 0x%08x",
		      start_mark.check);
}

/*
 * With the lend at the configuration, a start that is not a power-on: the card
 * worker neither reads nor lends, so nothing delays the drive alone, which
 * takes the early connect over at once. The flow lends the card at its first
 * look that finds the drive configured.
 */
START_CASE(test_cause_lend_last, CONFIG_TEST_START_CAUSE_LEND_LAST)
{
	struct host_call present;
	struct host_call lend;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, false);
	start_cause = PNP_START_CAUSE_OTHER;
	flow_start();

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	TC_PRINT("started at %lld ms, presented at %lld ms\n", flow_start_ms, present.called_ms);
	zassert_ok(present.ret, "the presentation failed (%d)", present.ret);
	zassert_false(present.lent, "the drive was lent at the presentation");
	zassert_true((present.called_ms - flow_start_ms) <= LATE_MS,
		     "presented %lld ms after the start", present.called_ms - flow_start_ms);
	host_attach(&desc);
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));

	lend_wait(1U, DRIVE_LOOK_MS + 1000, &lend);
	TC_PRINT("configured at %lld ms\n", host_config_ms());
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(lend.functions, PNP_USB_FN_DRIVE, "set 0x%x presented at the lend",
		      lend.functions);
	zassert_between_inclusive(lend.called_ms - host_config_ms(), 0, DRIVE_LOOK_MS + LATE_MS,
				  "lent %lld ms after the configuration",
				  lend.called_ms - host_config_ms());
	host_drive_lun(&lun);
	check_medium();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "lent again");

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 0U);
}

/*
 * With the lend at the configuration, a card too slow for the start: "no card"
 * arms the device while the card worker's read still holds the card. The
 * flow's lend at its first look that finds the drive configured finds the
 * card's token held, and the lend stays owed: it is made again at each look
 * until the read has given the card back, and then succeeds. The worker lends
 * nothing.
 */
START_CASE(test_slow_lend_last, CONFIG_TEST_START_SLOW_LEND_LAST)
{
	struct host_call lends[LEND_RECORDS];
	struct host_call lend;
	size_t n;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_INIT_MS, true);
	/* Only the read is slow: the card is ready by the lend. */
	disk_set_init_at(LEND_INIT, 0, 0);
	flow_start_kept();

	check_state(PNP_START_ARMING, PNP_START_ERROR_NO_CARD, STATE_WAIT_MS);
	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_no_medium();

	zassert_true(WAIT_FOR(lend_latest(&lend) && (lend.ret == 0),
			      (SLOW_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(10)),
		     "the card was not lent");
	n = host_calls(HOST_CALL_LEND, lends, ARRAY_SIZE(lends));
	TC_PRINT("configured at %lld ms, the read from %lld ms, %zu lends\n", host_config_ms(),
		 disk_init_ms(), n);
	zassert_true((n >= 2U) && (n <= ARRAY_SIZE(lends)), "%zu lends", n);
	zassert_true(lends[0].called_ms >= host_config_ms(), "lent before the configuration");
	for (size_t i = 0U; i < n; i++) {
		TC_PRINT("lend %zu at %lld ms: %d\n", i, lends[i].called_ms, lends[i].ret);
		zassert_equal(lends[i].caller, HOST_CALLER_FLOW, "the worker lent");
		zassert_equal(lends[i].ret, (i < (n - 1U)) ? -EBUSY : 0, "lend %zu returned %d", i,
			      lends[i].ret);
		if (i > 0U) {
			zassert_true((lends[i].called_ms - lends[i - 1U].called_ms) <=
					     (DRIVE_LOOK_MS + LATE_MS),
				     "lend %zu came %lld ms after the one before", i,
				     lends[i].called_ms - lends[i - 1U].called_ms);
		}
	}

	zassert_true(lends[n - 1U].called_ms >= (disk_init_ms() + SLOW_INIT_MS),
		     "lent at %lld ms, before the read's end", lends[n - 1U].called_ms);
	check_medium();
	check_disconnects(0U, 0U);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NO_CARD, 0);
	check_led_solid(PNP_STATUS_LED_RED, k_uptime_get());
	check_drive_down(0U, 0U, 1U);
}

/*
 * A change of persona while the card worker's lend runs: the drive alone,
 * presented at the start's deadline, and a lend that still runs when the
 * payload reaches its keyboard. The leave waits for the lend's end, then for
 * a pause of the host, and withdraws the drive; the removal that follows is
 * not refused. The change shows through the wait.
 */
START_CASE(test_lend_change, CONFIG_TEST_START_LEND_CHANGE)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call present;
	struct host_call quiet;
	struct host_call lend;
	int64_t joined;
	int64_t change;
	int64_t shown;

	disk_prepare_volume(true, image_storage_keyboard, sizeof(image_storage_keyboard));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, LONG_LEND_MS);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	zassert_false(present.lent, "the drive was lent at the presentation");

	/* The keyboard follows the drive once the lend has ended. */
	zassert_ok(host_wait_removed(K_MSEC(LONG_LEND_MS + 1000)), "the drive did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));

	lend_wait(1U, 1000, &lend);
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);

	/* The payload reaches its keyboard once the hold-off and the delay have passed. */
	change = host_first_config_ms() + HOLD_OFF_MS + DELAY_MS;
	TC_PRINT("the change from %lld ms, lent from %lld to %lld ms\n", change, lend.called_ms,
		 lend.returned_ms);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_equal(lend.functions, 0U, "set 0x%x presented at the lend", lend.functions);
	zassert_true(lend.called_ms < present.called_ms, "lent after the presentation");
	zassert_true(lend.returned_ms > (change + LATE_MS), "the lend ended before the change");

	/* The leave waited for the lend's end: its wait for a pause began at once after it. */
	zassert_between_inclusive(quiet.called_ms - lend.returned_ms, 0, LATE_MS,
				  "the pause began %lld ms after the lend's end",
				  quiet.called_ms - lend.returned_ms);
	check_leave(&quiet, &withdraw, &removal);
	zassert_equal(removal.functions, PNP_USB_FN_DRIVE, "set 0x%x removed", removal.functions);

	/* The change of persona shows while the leave waits for the lend. */
	shown = lend.returned_ms - (change + LATE_MS);
	check_led_red_blink(change + LATE_MS, lend.returned_ms, LED_5HZ_MS,
			    (size_t)(shown / LED_5HZ_MS));

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_prompt(joined);
	check_complete(0U, 1U);
}

/*
 * Arming from the set of both, lent: a host that never configures the set of
 * ATTACKMODE HID STORAGE. Each time-out, the arming's at the third included,
 * leaves the set after a pause of the host, with the drive withdrawn before
 * the removal. The arming lends the card again before it presents the drive
 * alone, and the host finds the medium.
 */
START_CASE(test_arm_from_both, CONFIG_TEST_START_ARM_FROM_BOTH)
{
	struct host_call withdraws[3];
	struct host_call removals[3];
	struct host_call presents[4];
	struct host_call quiets[3];
	struct host_call lends[4];
	int64_t from;

	disk_prepare_volume(true, image_hid_storage_b, sizeof(image_hid_storage_b));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	from = k_uptime_get();
	check_desc_default();
	for (int i = 0; i < 3; i++) {
		check_removed_after(from, CONFIG_PNP_START_ENUM_TIMEOUT_MS + DRIVE_QUIET_MS);
		host_attach(&desc);
		check_desc_default();
		from = host_connect_ms();
	}

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	calls_get(HOST_CALL_QUIET, quiets, 3U);
	calls_get(HOST_CALL_WITHDRAW, withdraws, 3U);
	calls_get(HOST_CALL_REMOVE, removals, 3U);
	calls_get(HOST_CALL_LEND, lends, 4U);
	calls_get(HOST_CALL_PRESENT, presents, 4U);
	for (size_t i = 0U; i < 3U; i++) {
		check_leave(&quiets[i], &withdraws[i], &removals[i]);
		zassert_equal(removals[i].functions, PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE,
			      "set 0x%x removed", removals[i].functions);
	}

	for (size_t i = 0U; i < 4U; i++) {
		zassert_ok(lends[i].ret, "lend %zu failed (%d)", i, lends[i].ret);
		zassert_equal(lends[i].caller, (i == 0U) ? HOST_CALLER_WORKER : HOST_CALLER_FLOW,
			      "lend %zu made by the other thread", i);
		zassert_true(presents[i].lent && (presents[i].called_ms >= lends[i].returned_ms),
			     "the card was not lent before presentation %zu", i);
	}

	/* The arming's lend, once the detach time had passed since its removal. */
	check_lend_first(&lends[3], removals[2].returned_ms);
	check_drive_down(0U, 3U, 1U);
}

/*
 * Arming from the drive alone with the default identity whose lends failed: a
 * card that initialises only for the start's read, and a host that never
 * configures the drive. The third time-out arms the device, which keeps the
 * drive presented, with no removal and no new enumeration, and lends the card
 * once more. By then the card initialises, and the host finds the medium.
 */
START_CASE(test_arm_drive_unlent, CONFIG_TEST_START_ARM_DRIVE_UNLENT)
{
	struct host_call lends[4];
	int64_t armed;
	int64_t from;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(-ENODEV, 0, true);
	disk_set_init_at(1U, 0, 0);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	from = k_uptime_get();
	check_desc_default();
	for (int i = 0; i < 2; i++) {
		/* Nothing is lent: the drive leaves at the time-out, with no pause of the host. */
		check_removed_after(from, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
		host_attach(&desc);
		check_desc_default();
		from = host_connect_ms();
	}

	calls_get(HOST_CALL_LEND, lends, 3U);
	for (size_t i = 0U; i < 3U; i++) {
		zassert_equal(lends[i].ret, -ENODEV, "lend %zu returned %d", i, lends[i].ret);
	}

	/* The card initialises from now on. */
	disk_set_init(0, 0, false);
	armed = check_state(PNP_START_ARMING, PNP_START_ERROR_NONE,
			    CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000);
	lend_wait(4U, 1000, &lends[3]);
	TC_PRINT("presented at %lld ms, armed at %lld ms\n", from, armed);
	zassert_ok(lends[3].ret, "the lend failed (%d)", lends[3].ret);
	zassert_equal(lends[3].caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(lends[3].functions, PNP_USB_FN_DRIVE, "set 0x%x presented at the lend",
		      lends[3].functions);
	zassert_within(lends[3].called_ms, armed, LATE_MS, "lent at %lld ms, armed at %lld ms",
		       lends[3].called_ms, armed);
	zassert_equal(host_wait_removed(K_MSEC(QUIET_MS)), -EAGAIN, "the drive left the bus");
	check_disconnects(0U, 2U);

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 2U, 1U);
}

/*
 * A presentation that fails in arming: a start that is not a power-on, a lend
 * of the card worker that outlasts the kept request's deadline, and a
 * presentation that fails while the lend runs. The flow waits for the lend's
 * end, withdraws the drive that no set holds, and leaves the bus: the early
 * connect ends, and nothing is presented again. Nothing is latched, and the
 * LED shows nothing.
 */
START_CASE(test_arm_present_fails, CONFIG_TEST_START_ARM_PRESENT_FAILS)
{
	struct pnp_usb_early_status status;
	struct host_disconnects d;
	struct host_call withdraw;
	struct host_call present;
	struct host_call lend;
	int64_t deadline;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, SLOW_LEND_MS, true);
	host_fail_present(-EIO);
	flow_start_cause(PNP_START_CAUSE_OTHER);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	disk_open_gate();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	lend_wait(1U, 1000, &lend);

	deadline = kept_ms + REQUEST_ANSWER_MS - CONFIG_PNP_START_ANSWER_MARGIN_MS;
	TC_PRINT("deadline at %lld ms; presented at %lld ms: %d; lent from %lld to %lld ms; "
		 "withdrawn at %lld ms\n",
		 deadline, present.called_ms, present.ret, lend.called_ms, lend.returned_ms,
		 withdraw.called_ms);
	zassert_equal(present.ret, -EIO, "the presentation returned %d", present.ret);
	zassert_between_inclusive(present.called_ms, deadline, deadline + LATE_MS,
				  "presented at %lld ms, the deadline at %lld ms",
				  present.called_ms, deadline);
	zassert_false(present.lent, "the drive was lent at the presentation");
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true(lend.called_ms < present.called_ms, "lent after the presentation");
	zassert_true(lend.returned_ms > present.returned_ms,
		     "the lend ended before the presentation");
	zassert_equal(withdraw.caller, HOST_CALLER_FLOW, "the worker withdrew");
	zassert_true(withdraw.lent, "the drive was not lent at the withdraw");
	zassert_equal(withdraw.functions, 0U, "set 0x%x presented at the withdraw",
		      withdraw.functions);
	zassert_ok(withdraw.ret, "the withdraw reported %d", withdraw.ret);
	zassert_true(withdraw.called_ms >= lend.returned_ms, "withdrawn before the lend's end");
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "a set was removed");

	/* The early connect has ended after the withdraw, and the device stays off the bus. */
	check_disconnects(1U, 0U);
	host_disconnects(&d);
	zassert_true(d.called_ms >= withdraw.returned_ms, "disconnected before the withdraw");
	pnp_usb_early_status(&status);
	zassert_equal(status.state, PNP_USB_EARLY_STATE_OFF, "early state %d", status.state);
	zassert_equal(host_wait_connect(K_MSEC(CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000)), -EAGAIN,
		      "the device came back");
	zassert_equal(host_calls(HOST_CALL_PRESENT, NULL, 0U), 1U, "presented again");
	zassert_false(pnp_drive_is_lent(), "the drive is lent");
	zassert_equal(disk_deinits(), 1U, "%u DEINITs", disk_deinits());
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);

	/* No category is open while no set is presented. */
	check_led_solid(PNP_STATUS_LED_OFF, d.called_ms + LATE_MS);
}

/*
 * In arming nothing times out: after the third time-out at a statement, the
 * host enumerates the drive alone and leaves it unconfigured for longer than
 * three time-outs, and the drive stays. A configuration, a bus reset and a new
 * configuration change only what the LED shows: the state stays ARMING, no
 * report is submitted, and the payload's instruction after the statement
 * never runs.
 */
START_CASE(test_arm_no_timeout, CONFIG_TEST_START_ARM_NO_TIMEOUT)
{
	int64_t reset;
	size_t count;

	disk_prepare_volume(true, image_statement_red, sizeof(image_statement_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	count = host_submit_count();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	for (int i = 0; i < 3; i++) {
		check_presented_again(TEST_VID, TEST_PID, false);
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	host_attach(&desc);
	check_desc_default();
	zassert_equal(host_wait_removed(K_MSEC(PAST_TIMEOUTS_MS)), -EAGAIN,
		      "the drive left the bus");
	check_disconnects(0U, 4U);

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	reset = k_uptime_get();
	host_enumerate(&desc);
	check_desc_default();
	check_armed_idle(reset);
	check_medium();
	TC_PRINT("reset at %lld ms, configured again at %lld ms\n", reset, host_config_ms());

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	zassert_equal(host_submit_count(), count, "a report was submitted after the statement");
	zassert_false(start_led_commanded(), "the LED command after the statement ran");
	check_drive_down(0U, 4U, 1U);
}

/*
 * A card call of the card writer: the flow's thread made it while no host had
 * the card, and it returned @p status.
 */
static void check_card_call(const struct host_call *call, enum pnp_card_status status)
{
	TC_PRINT("card call from %lld to %lld ms: status %d, set 0x%x\n", call->called_ms,
		 call->returned_ms, call->ret, call->functions);
	zassert_equal(call->caller, HOST_CALLER_FLOW, "the card worker made the call");
	zassert_false(call->lent, "the drive was lent at the call");
	zassert_equal(call->ret, (int)status, "status %d, not %d", call->ret, (int)status);
}

/*
 * The volume holds /inject.bin with the @p len bytes of @p expected, read from
 * the disk's sectors as they are: also while the drive is lent.
 */
static void check_file(const uint8_t *expected, size_t len)
{
	uint8_t file[CONFIG_PNP_CARD_BUFFER_SIZE];
	size_t n = 0U;

	zassert_ok(disk_file_read(file, sizeof(file), &n), "the volume holds no payload file");
	zassert_equal(n, len, "a payload file of %zu bytes, not %zu", n, len);
	zassert_mem_equal(file, expected, len, "the payload file holds other bytes");
}

/* The volume holds no /inject.bin. */
static void check_no_file(void)
{
	uint8_t file[CONFIG_PNP_CARD_BUFFER_SIZE];
	size_t n;

	zassert_equal(disk_file_read(file, sizeof(file), &n), -ENOENT,
		      "the volume holds a payload file");
}

/*
 * The record of a card write was valid at every write that reached the disk,
 * and is clear once the card calls have returned. Only the writer's calls
 * write: the host only reads the drive.
 */
static void check_marked(void)
{
	TC_PRINT("%u writes of the disk, %u of them with the record valid\n", disk_writes(),
		 disk_marked_writes());
	zassert_true(disk_writes() > 0U, "no write reached the disk");
	zassert_equal(disk_marked_writes(), disk_writes(), "%u writes without the record",
		      disk_writes() - disk_marked_writes());
	zassert_false(mark_is_valid(), "the record is valid after the card calls");
}

/*
 * A copy of the @p len bytes of @p image whose register @p reg holds @p value:
 * register k is the image's word k, little-endian as every word of the pool.
 */
static void image_with_register(uint8_t *out, const uint8_t *image, size_t len, size_t reg,
				uint16_t value)
{
	memcpy(out, image, len);
	sys_put_le16(value, &out[2U * reg]);
}

/*
 * A hide under the keyboard alone removes the file at once: after the text
 * before it, and before the text after it. A second hide finds no file, which
 * is no failure, and the payload goes on to its end.
 */
START_CASE(test_write_hide_keyboard, CONFIG_TEST_START_WRITE_HIDE_KEYBOARD)
{
	const struct host_report *reports;
	struct host_call cards[2];

	disk_prepare_volume(true, image_hide_keyboard, sizeof(image_hide_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_abc, ARRAY_SIZE(reports_abc));
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_REMOVE, cards, 2U);
	check_card_call(&cards[0], PNP_CARD_OK);
	check_card_call(&cards[1], PNP_CARD_NO_FILE);
	for (size_t i = 0U; i < 2U; i++) {
		zassert_true(reports[2U * i].ms <= cards[i].called_ms,
			     "hide %zu came before the key in front of it", i);
		zassert_true(cards[i].returned_ms <= reports[(2U * i) + 2U].ms,
			     "the key after hide %zu came before the hide returned", i);
	}

	check_no_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A hide while detached: a leading OFF, the hide, then the drive alone, which
 * the flow presents without a lend. No write reaches the disk before the host
 * configures the drive; the look that finds it configured removes the file,
 * and lends the card once the removal has returned. The host finds the
 * medium, and the volume holds no payload file.
 */
static void check_hide_detached(void)
{
	struct host_call card;
	struct host_call lend;
	int64_t gap;

	disk_prepare_volume(true, image_off_hide_storage, sizeof(image_off_hide_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();

	/* The looks of the drive that is not configured write nothing and lend nothing. */
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(host_looks(host_config_ms(), card.called_ms, &gap) > 0U,
		     "no look between the configuration and the removal");
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(lend.functions, PNP_USB_FN_DRIVE, "set 0x%x presented at the lend",
		      lend.functions);
	zassert_true(lend.called_ms >= card.returned_ms, "lent before the removal returned");

	host_drive_lun(&lun);
	check_medium();
	check_no_file();
	check_marked();
	check_complete(1U, 0U);
}

START_CASE(test_write_hide_detached, CONFIG_TEST_START_WRITE_HIDE_DETACHED)
{
	check_hide_detached();
}

/* With the lend at the configuration the order is the same. */
START_CASE(test_write_hide_detached_last, CONFIG_TEST_START_WRITE_HIDE_DETACHED_LAST)
{
	check_hide_detached();
}

/*
 * A hide while the bus is suspended under the keyboard alone, as the payload's
 * last statement: the payload ends, and nothing is written while the suspend
 * lasts. A look after the resume removes the file.
 */
START_CASE(test_write_hide_suspended, CONFIG_TEST_START_WRITE_HIDE_SUSPENDED)
{
	const struct host_report *reports;
	struct host_call card;
	int64_t released;
	int64_t resumed;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_delay_hide, sizeof(image_delay_hide));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	host_suspend();

	/* The hide at the delay's end, and the end after it. */
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	TC_PRINT("a up at %lld ms, the end at %lld ms\n", released, end);
	k_sleep(K_TIMEOUT_ABS_MS(end + SUSPEND_SHORT_MS));
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U,
		      "the file was removed while the bus was suspended");
	zassert_equal(disk_writes(), 0U, "%u writes while the bus was suspended", disk_writes());

	resumed = k_uptime_get();
	host_resume();
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= resumed, "removed before the resume");
	zassert_true(host_looks(resumed, card.called_ms, &gap) > 0U,
		     "no look between the resume and the removal");

	check_no_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Work pending, and a suspend at once: a leading OFF, a hide, then the set of
 * both, which the host configures and suspends before the flow looks. The
 * flow's thread is held meanwhile, as the keyboard's join wakes it whatever
 * message the stack sends. The wait for the host returns after the hold-off,
 * and the payload goes on to its end while the suspend lasts, with no write
 * and no lend. At the resume the file is removed, and the card lent after.
 */
START_CASE(test_write_suspend_at_once, CONFIG_TEST_START_WRITE_SUSPEND_AT_ONCE)
{
	struct host_call card;
	struct host_call lend;
	int64_t resumed;
	int64_t joined;
	int64_t end;

	disk_prepare_volume(true, image_off_hide_both, sizeof(image_off_hide_both));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();

	k_thread_suspend(&flow_thread);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	host_suspend();
	k_thread_resume(&flow_thread);

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, HOLD_OFF_MS + STATE_WAIT_MS);
	TC_PRINT("joined at %lld ms, the end at %lld ms\n", joined, end);
	zassert_true(end >= (joined + HOLD_OFF_MS), "the payload ended %lld ms after the join",
		     end - joined);
	k_sleep(K_TIMEOUT_ABS_MS(end + SUSPEND_SHORT_MS));
	zassert_true(pnp_usb_device_suspended(), "the bus is not suspended");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U,
		      "the file was removed while the bus was suspended");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent while the bus was suspended");

	resumed = k_uptime_get();
	host_resume();
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= resumed, "removed before the resume");
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true(lend.called_ms >= card.returned_ms, "lent before the removal returned");

	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_no_file();
	check_marked();
	check_complete(1U, 0U);
}

/*
 * Work pending at the entry of the set of both, with the lend at the
 * configuration and a card slow enough that the write outlasts the hold-off:
 * a leading OFF, a hide, then the set. The look that first finds the set
 * configured removes the file, then lends the card. The host resets the bus
 * during the removal, and does not configure the set again. The set is
 * presented again.
 */
START_CASE(test_write_entry_reset, CONFIG_TEST_START_WRITE_ENTRY_RESET)
{
	struct host_call card;
	struct host_call lend;
	int64_t reset;

	disk_prepare_volume(true, image_off_hide_both_b, sizeof(image_off_hide_both_b));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	host_configure();

	/* The removal runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the file was not removed");
	reset = k_uptime_get();
	host_reset();

	lend_wait(1U, PAST_HOLD_INIT_MS + 1000, &lend);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	TC_PRINT("first configuration at %lld ms, reset at %lld ms\n", host_first_config_ms(),
		 reset);
	zassert_true(card.called_ms <= reset, "removed after the reset");
	zassert_true(card.returned_ms > (host_first_config_ms() + HOLD_OFF_MS),
		     "the removal returned within the hold-off");
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true(lend.called_ms >= card.returned_ms, "lent before the removal returned");
	check_reset_presented(lend.returned_ms);
	check_no_file();
	check_marked();
	check_complete(1U, 1U);
}

/*
 * Work pending at the entry of the keyboard alone, with a card slow enough
 * that the write outlasts the hold-off: a leading OFF, a hide, then the
 * keyboard. The look that first finds the keyboard configured removes the
 * file. The host resets the bus during the removal, and does not configure the
 * keyboard again. The wait for the host does not end on what that look found:
 * no report is submitted, and a time-out from the look after the removal,
 * which found the configuration gone, presents the keyboard again. The set has
 * no drive, so nothing is lent. The host then configures the keyboard, and the
 * text arrives.
 */
START_CASE(test_write_entry_reset_keyboard, CONFIG_TEST_START_WRITE_ENTRY_RESET_KEYBOARD)
{
	struct host_call removal;
	struct host_call card;
	int64_t reset;

	disk_prepare_volume(true, image_off_hide_keyboard_a, sizeof(image_off_hide_keyboard_a));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	host_configure();

	/* The removal runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the file was not removed");
	reset = k_uptime_get();
	host_reset();

	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not return");
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	TC_PRINT("first configuration at %lld ms, reset at %lld ms\n", host_first_config_ms(),
		 reset);
	zassert_true(card.called_ms <= reset, "removed after the reset");
	zassert_true(card.returned_ms > (host_first_config_ms() + HOLD_OFF_MS),
		     "the removal returned within the hold-off");

	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(card.returned_ms +
						      CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000)),
		   "the keyboard was not presented again");
	zassert_equal(host_submit_count(), 0U, "a report was submitted");
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("the removal of the file returned at %lld ms, the time-out at %lld ms\n",
		 card.returned_ms, removal.called_ms);
	zassert_between_inclusive(removal.called_ms - card.returned_ms,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "the time-out came %lld ms after the removal of the file",
				  removal.called_ms - card.returned_ms);
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U,
		      "the file was removed again");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "the card was lent");

	check_reconnected(true);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_no_file();
	check_marked();
	check_complete(1U, 1U);
}

/*
 * A restore at once under the keyboard alone, after a hide and a store: the
 * file holds the image with the register's new value, written before the
 * text after the restore.
 */
START_CASE(test_write_restore_keyboard, CONFIG_TEST_START_WRITE_RESTORE_KEYBOARD)
{
	uint8_t expected[sizeof(image_restore_now)];
	const struct host_report *reports;
	struct host_call write;
	struct host_call card;

	disk_prepare_volume(true, image_restore_now, sizeof(image_restore_now));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&write, PNP_CARD_OK);
	zassert_true(write.called_ms >= card.returned_ms, "the restore came before the hide");
	zassert_true(write.returned_ms <= reports[0].ms,
		     "the key after the restore came before the restore returned");

	image_with_register(expected, image_restore_now, sizeof(expected), 1U, 5U);
	check_file(expected, sizeof(expected));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A restore that waits: under OFF the restore after the first store is kept,
 * with its registers, while a second store follows. The look that finds the
 * keyboard configured writes the file with the first store's value; a second
 * restore after the hold-off writes it at once with the second store's.
 */
START_CASE(test_write_restore_waits, CONFIG_TEST_START_WRITE_RESTORE_WAITS)
{
	uint8_t expected[sizeof(image_restore_waits)];
	struct host_call writes[2];
	uint32_t written;
	int64_t joined;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_restore_waits, sizeof(image_restore_waits));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");

	calls_get(HOST_CALL_CARD_WRITE, writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_true(host_looks(joined, writes[0].called_ms, &gap) > 0U,
		     "no look between the join and the write");
	zassert_true(writes[0].returned_ms < (joined + HOLD_OFF_MS), "written after the hold-off");
	written = disk_writes();
	image_with_register(expected, image_restore_waits, sizeof(expected), 1U, 5U);
	check_file(expected, sizeof(expected));
	zassert_equal(disk_writes(), written, "the disk was written while the test read it");

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	check_card_call(&writes[1], PNP_CARD_OK);
	TC_PRINT("joined at %lld ms, the end at %lld ms\n", joined, end);
	zassert_true(writes[1].called_ms >= (joined + HOLD_OFF_MS),
		     "the second restore was written within the hold-off");
	image_with_register(expected, image_restore_waits, sizeof(expected), 1U, 6U);
	check_file(expected, sizeof(expected));
	check_marked();
	check_complete(1U, 0U);
}

/*
 * A hide replaces a restore that waits, and drops its registers: the look that
 * finds the keyboard configured removes the file, and a restore after the
 * hold-off writes the image as it is, with the second store's value.
 */
START_CASE(test_write_hide_drops, CONFIG_TEST_START_WRITE_HIDE_DROPS)
{
	uint8_t expected[sizeof(image_hide_drops)];
	struct host_call write;
	struct host_call card;

	disk_prepare_volume(true, image_hide_drops, sizeof(image_hide_drops));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();

	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= host_config_ms(), "removed before the configuration");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U,
		      "the restore that waited was written");

	(void)check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&write, PNP_CARD_OK);
	zassert_true(write.called_ms >= card.returned_ms, "written before the removal returned");
	image_with_register(expected, image_hide_drops, sizeof(expected), 1U, 6U);
	check_file(expected, sizeof(expected));
	check_marked();
	check_complete(1U, 0U);
}

/* The registers of the payload that no_room_code ends, and its head: the pool with its brackets. */
#define NO_ROOM_REGISTERS 254U
#define NO_ROOM_HEAD      (2U * (NO_ROOM_REGISTERS + 2U))
#define NO_ROOM_LEN       (NO_ROOM_HEAD + sizeof(no_room_code))

BUILD_ASSERT(NO_ROOM_LEN > (CONFIG_PNP_CARD_BUFFER_SIZE / 2U),
	     "the payload must be longer than half the card's buffer");
BUILD_ASSERT(NO_ROOM_HEAD > (CONFIG_PNP_CARD_BUFFER_SIZE - NO_ROOM_LEN),
	     "the payload's head must be larger than the rest of the card's buffer");

/*
 * The payload of no_room_code, NO_ROOM_LEN bytes: the pool's brackets, $A at
 * 0, the constants 5 and 6 in registers 2 and 3, the other registers at 0,
 * then the code.
 */
static void no_room_build(uint8_t *image)
{
	memset(image, 0, NO_ROOM_HEAD);
	image[0] = 0xe8;
	image[1] = 0xe8;
	sys_put_le16(5U, &image[2U * 2U]);
	sys_put_le16(6U, &image[2U * 3U]);
	image[NO_ROOM_HEAD - 2U] = 0xe8;
	image[NO_ROOM_HEAD - 1U] = 0xe8;
	memcpy(&image[NO_ROOM_HEAD], no_room_code, sizeof(no_room_code));
}

/*
 * A restore that waits, whose registers do not fit behind the payload in the
 * flow's buffer: nothing is kept, and the file holds the registers of the
 * write's moment, with the second store's value.
 */
START_CASE(test_write_restore_no_room, CONFIG_TEST_START_WRITE_RESTORE_NO_ROOM)
{
	uint8_t image[NO_ROOM_LEN];
	struct host_call write;

	no_room_build(image);
	disk_prepare_volume(true, image, sizeof(image));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	host_configure();

	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&write, PNP_CARD_OK);
	zassert_true(write.called_ms >= host_config_ms(), "written before the configuration");
	sys_put_le16(6U, &image[2U]);
	check_file(image, sizeof(image));
	check_marked();
	check_complete(1U, 0U);
}

/*
 * A statement on the file under the set of both, configured and lent: the
 * same set enters again. In the records, the wait for a pause of the host,
 * the withdraw, the card call of @p kind, the removal of the set, the detach
 * time, the lend and the presentation follow in this order. No report of the
 * payload goes out meanwhile, and after the new configuration the payload goes
 * on without a hold-off, under a drive with the medium.
 */
static void check_lent_statement(enum host_call_kind kind)
{
	struct host_call presents[2];
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	int64_t joined;

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(kind, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.functions, PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE,
		      "set 0x%x presented at the card call", card.functions);
	zassert_true(card.called_ms >= withdraw.returned_ms,
		     "the card call came before the withdraw");
	zassert_true(removal.called_ms >= card.returned_ms,
		     "removed before the card call returned");

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	calls_get(HOST_CALL_PRESENT, presents, 2U);
	zassert_true(presents[1].lent && (presents[1].called_ms >= lend.returned_ms),
		     "the card was not lent before the presentation");
	zassert_equal(host_first_submit_ms(quiet.called_ms), -1,
		      "a report went out before the new configuration");

	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
}

START_CASE(test_write_lent_hide, CONFIG_TEST_START_WRITE_LENT_HIDE)
{
	disk_prepare_volume(true, image_lent_hide, sizeof(image_lent_hide));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_lent_statement(HOST_CALL_CARD_REMOVE);
	check_no_file();
	check_marked();
	check_complete(0U, 1U);
}

START_CASE(test_write_lent_restore, CONFIG_TEST_START_WRITE_LENT_RESTORE)
{
	uint8_t expected[sizeof(image_lent_restore)];

	disk_prepare_volume(true, image_lent_restore, sizeof(image_lent_restore));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_lent_statement(HOST_CALL_CARD_WRITE);
	image_with_register(expected, image_lent_restore, sizeof(expected), 1U, 5U);
	check_file(expected, sizeof(expected));
	check_marked();
	check_complete(0U, 1U);
}

/*
 * A hide under the lent set of both while the bus is suspended: no pause, no
 * withdraw and no write follow. After the resume, the keyboard's statement
 * leaves the set, and its leave removes the file between the withdraw and the
 * removal of the set.
 */
START_CASE(test_write_lent_suspended, CONFIG_TEST_START_WRITE_LENT_SUSPENDED)
{
	const struct host_report *reports;
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	int64_t released;
	int64_t resumed;
	int64_t joined;

	disk_prepare_volume(true, image_lent_suspended, sizeof(image_lent_suspended));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	host_suspend();

	/* The hide at the first delay's end. */
	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + SUSPEND_SHORT_MS));
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_equal(host_calls(HOST_CALL_WITHDRAW, NULL, 0U), 0U, "the drive was withdrawn");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "the file was removed");
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	check_running();

	resumed = k_uptime_get();
	host_resume();

	/* The keyboard's statement at the second delay's end. */
	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(released + DELAY_MS + DELAY_LONG_MS +
						      DRIVE_QUIET_MS + 1000)),
		   "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= resumed, "removed before the resume");
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the file was not removed between the withdraw and the removal");

	check_reconnected(true);
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
	check_no_file();
	check_marked();
	check_complete(0U, 1U);
}

/*
 * Two restores under the lent set of both. The first comes while the bus is
 * suspended, and is kept with its registers: no pause, no withdraw and no
 * write follow. After the resume, a store and the second restore: the same set
 * enters again, and its leave writes the file once, between the withdraw and
 * the removal of the set, with the second store's value. A restore takes the
 * image as it is at its own statement, not the registers that an earlier one
 * kept.
 */
START_CASE(test_write_lent_restores, CONFIG_TEST_START_WRITE_LENT_RESTORES)
{
	uint8_t expected[sizeof(image_lent_restores)];
	const struct host_report *reports;
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	int64_t released;
	int64_t resumed;
	int64_t joined;

	disk_prepare_volume(true, image_lent_restores, sizeof(image_lent_restores));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	host_suspend();

	/* The first restore at the first delay's end. */
	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + SUSPEND_SHORT_MS));
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_equal(host_calls(HOST_CALL_WITHDRAW, NULL, 0U), 0U, "the drive was withdrawn");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "the file was written");
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	check_running();

	resumed = k_uptime_get();
	host_resume();

	/* The second restore at the second delay's end. */
	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(released + DELAY_MS + DELAY_LONG_MS +
						      DRIVE_QUIET_MS + 1000)),
		   "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= resumed, "written before the resume");
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the file was not written between the withdraw and the removal");

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 1U, "the file was written again");
	image_with_register(expected, image_lent_restores, sizeof(expected), 1U, 6U);
	check_file(expected, sizeof(expected));
	check_marked();
	check_complete(0U, 1U);
}

/*
 * A hide under the lent set of both, after which no host configures the set
 * again: the wait for the host times out three times, and the third arms the
 * device once the port's call has returned. The text behind the statement
 * never goes out. The file was removed at the first leave only.
 */
START_CASE(test_write_lent_no_host, CONFIG_TEST_START_WRITE_LENT_NO_HOST)
{
	struct host_call card;
	size_t count;

	disk_prepare_volume(true, image_lent_hide, sizeof(image_lent_hide));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	count = host_submit_count();

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	for (int i = 0; i < 3; i++) {
		host_attach(&desc);
		check_desc_default();
		check_removed_after(host_connect_ms(),
				    CONFIG_PNP_START_ENUM_TIMEOUT_MS + DRIVE_QUIET_MS);
	}

	/* The hide's leave, two time-outs and the arming's leave removed a set. */
	(void)check_no_host(4U);
	zassert_equal(host_submit_count(), count, "the text behind the statement went out");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U,
		      "the file was removed again");
	check_no_file();
	check_marked();
}

/*
 * A hide while the card worker's lend runs: the drive alone, presented at the
 * start's deadline, and a lend that outlasts the hold-off. The hide waits for
 * the lend's end, and the leave of the same set follows it at once.
 */
START_CASE(test_write_worker_lend, CONFIG_TEST_START_WRITE_WORKER_LEND)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call present;
	struct host_call lends[2];
	struct host_call quiet;
	struct host_call card;

	disk_prepare_volume(true, image_storage_hide, sizeof(image_storage_hide));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, LONG_LEND_MS);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	zassert_false(present.lent, "the drive was lent at the presentation");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));

	zassert_ok(host_wait_removed(K_MSEC(LONG_LEND_MS + 1000)), "the drive did not leave");
	lend_wait(1U, 1000, &lends[0]);
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("configured at %lld ms\n", host_config_ms());
	zassert_ok(lends[0].ret, "the lend failed (%d)", lends[0].ret);
	zassert_equal(lends[0].caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true(lends[0].returned_ms > (host_config_ms() + HOLD_OFF_MS + LATE_MS),
		     "the lend ended within the hold-off");
	zassert_between_inclusive(quiet.called_ms - lends[0].returned_ms, 0, LATE_MS,
				  "the pause began %lld ms after the lend's end",
				  quiet.called_ms - lends[0].returned_ms);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the file was not removed between the withdraw and the removal");

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lends[1]);
	check_lend_first(&lends[1], removal.returned_ms);
	zassert_equal(lends[1].caller, HOST_CALLER_FLOW, "the worker lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	check_no_file();
	check_marked();
	check_complete(0U, 1U);
}

/*
 * A card that does not initialise at a hide, at either of the removal's two
 * tries: the removal reports no card, the file stays, and the payload goes on.
 * The looks after it do not try again.
 */
START_CASE(test_write_card_fails, CONFIG_TEST_START_WRITE_CARD_FAILS)
{
	struct host_call card;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_hide_a, sizeof(image_hide_a));
	disk_set_init(0, 0, true);
	/* The start's read initialises the disk first, the removal's two tries second and third. */
	disk_set_init_from(2U, 2U, -EIO, 0);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_NO_CARD);

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(host_looks(card.returned_ms, end, &gap) > 0U, "no look after the removal");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U,
		      "the removal was made again");
	zassert_equal(disk_inits(), 3U, "%u initialisations", disk_inits());
	check_file(image_hide_a, sizeof(image_hide_a));
	zassert_equal(disk_writes(), 0U, "%u writes", disk_writes());
	check_complete(0U, 0U);
}

/*
 * A write of the disk that fails at a restore: the restore reports a failure,
 * and the payload goes on. The looks after it do not try again.
 */
START_CASE(test_write_disk_fails, CONFIG_TEST_START_WRITE_DISK_FAILS)
{
	struct host_call write;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_restore_a, sizeof(image_restore_a));
	disk_set_init(0, 0, true);
	/* The flow writes nothing else: the disk's first write is the restore's. */
	disk_set_write_fail(1U, -EIO);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&write, PNP_CARD_FAILED);

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(host_looks(write.returned_ms, end, &gap) > 0U, "no look after the restore");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 1U, "the restore was made again");
	check_marked();
	check_complete(0U, 0U);
}

/*
 * The armed drive alone, with a hide pending: no card call and no lend while
 * the host leaves it unconfigured, for longer than a look of the drive. The
 * look that finds it configured removes the file, then lends the card, and
 * the host finds the medium.
 */
static void check_armed_write(void)
{
	struct host_call card;
	struct host_call lend;

	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(disk_writes(), 0U, "%u writes before the configuration", disk_writes());
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "lent before the configuration");

	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true(card.called_ms >= host_config_ms(), "removed before the configuration");
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(lend.functions, PNP_USB_FN_DRIVE, "set 0x%x presented at the lend",
		      lend.functions);
	zassert_true(lend.called_ms >= card.returned_ms, "lent before the removal returned");

	host_drive_lun(&lun);
	check_medium();
	check_no_file();
	check_marked();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
}

/*
 * Arming with a hide pending, from the keyboard that a leading OFF and the
 * hide left to the payload's HID statement, which no host configures. The
 * third time-out takes the keyboard off and presents the drive alone, without
 * a lend.
 */
START_CASE(test_write_arm_persona, CONFIG_TEST_START_WRITE_ARM_PERSONA)
{
	disk_prepare_volume(true, image_off_hide_keyboard, sizeof(image_off_hide_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	for (int i = 0; i < 3; i++) {
		host_attach(&desc);
		check_desc_default();
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	host_attach(&desc);
	check_desc_default();
	check_armed_write();
	/* Two time-outs and the arming's leave removed the keyboard. */
	check_drive_down(1U, 3U, 1U);
}

/*
 * Arming with a hide pending, from the drive alone with the default identity
 * that the payload presented after a leading OFF and the hide, without a
 * lend, and that no host configures. The third time-out arms the device,
 * which keeps the drive presented, with no removal and no new enumeration.
 */
START_CASE(test_write_arm_drive, CONFIG_TEST_START_WRITE_ARM_DRIVE)
{
	int64_t armed;
	int64_t from;

	disk_prepare_volume(true, image_off_hide_storage, sizeof(image_off_hide_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	from = host_connect_ms();
	for (int i = 0; i < 2; i++) {
		/* Nothing is lent: the drive leaves at the time-out, with no pause of the host. */
		check_removed_after(from, CONFIG_PNP_START_ENUM_TIMEOUT_MS);
		host_attach(&desc);
		check_desc_default();
		from = host_connect_ms();
	}

	armed = check_state(PNP_START_ARMING, PNP_START_ERROR_NONE,
			    CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000);
	TC_PRINT("presented at %lld ms, armed at %lld ms\n", from, armed);
	zassert_between_inclusive(armed - from, CONFIG_PNP_START_ENUM_TIMEOUT_MS - HOST_LAG_MS,
				  CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
				  "armed %lld ms after the presentation", armed - from);
	zassert_equal(host_wait_removed(K_MSEC(QUIET_MS)), -EAGAIN, "the drive left the bus");
	check_armed_write();
	check_drive_down(1U, 2U, 1U);
}

/* TEST UNIT READY, a command without data. Returns its status. */
static uint8_t storage_test_unit_ready(void)
{
	uint8_t cb[BOT_CB_MAX];
	const size_t len = bot_cb_test_unit_ready(cb);

	return drive_command(cb, len, NULL, 0U);
}

/* One read of the host: READ (10) of the first block. Returns its status. */
static uint8_t storage_read(void)
{
	uint8_t block[DISK_SECTOR_SIZE];
	uint8_t cb[BOT_CB_MAX];
	const size_t len = bot_cb_read(cb, 0U, 1U);

	return drive_command(cb, len, block, sizeof(block));
}

/* $_STORAGE_ACTIVE, as the port answers the payload now. */
static bool storage_active(void)
{
	uint16_t value = UINT16_MAX;

	zassert_true(start_port.reserved_get(NULL, ID_STORAGE_ACTIVE, &value));
	zassert_true(value <= 1U, "$_STORAGE_ACTIVE %u", value);

	return value == 1U;
}

/* $_STORAGE_ACTIVITY_TIMEOUT, as the port answers the payload now: the time left. */
static uint16_t storage_left(void)
{
	uint16_t value = 0U;

	zassert_true(start_port.reserved_get(NULL, ID_STORAGE_TIMEOUT, &value));

	return value;
}

/*
 * The time left of a countdown that started from @p reload_ms at an event
 * between @p event_from_ms and @p event_to_ms, with no event since: the port
 * answers the time-out less the time since then, which the uptimes around its
 * answer bound. Returns the time left.
 */
static uint16_t check_left(int64_t reload_ms, int64_t event_from_ms, int64_t event_to_ms)
{
	const int64_t before = k_uptime_get();
	const uint16_t left = storage_left();
	const int64_t after = k_uptime_get();
	const int64_t min = CLAMP(reload_ms - (after - event_from_ms), 0, reload_ms);
	const int64_t max = CLAMP(reload_ms - (before - MIN(event_to_ms, before)), 0, reload_ms);

	TC_PRINT("%u ms left at %lld ms, of %lld ms from an event from %lld to %lld ms\n", left,
		 before, reload_ms, event_from_ms, event_to_ms);
	zassert_between_inclusive(left, min, max, "%u ms left, not %lld to %lld ms", left, min,
				  max);

	return left;
}

/*
 * Waits until the record holds two looks of the flow from @p from_ms on: the
 * first of them has then run to its end, with the call of the storage state
 * that comes after its record. Returns the uptime at which the test found the
 * second.
 */
static int64_t looks_wait(int64_t from_ms)
{
	int64_t gap;

	zassert_true(WAIT_FOR(host_looks(from_ms, k_uptime_get(), &gap) >= 2U,
			      ((2 * DRIVE_LOOK_MS) + LATE_MS) * USEC_PER_MSEC, k_msleep(1)),
		     "no two looks from %lld ms on", from_ms);

	return k_uptime_get();
}

/*
 * The transfer blink of data that moved from @p sent_ms to @p done_ms, a read
 * or a piece of a write, over a layer that is not red: red at once, and green
 * half a blink period later.
 */
static void check_transfer_blink(int64_t sent_ms, int64_t done_ms)
{
	int64_t green = -1;
	int64_t red;

	k_sleep(K_TIMEOUT_ABS_MS(done_ms + STORAGE_TAIL_MS));
	red = fake_led_first_on(PNP_STATUS_LED_RED, sent_ms);
	if (red >= 0) {
		green = fake_led_first_on(PNP_STATUS_LED_GREEN, red);
	}

	TC_PRINT("data from %lld to %lld ms: red at %lld ms, green at %lld ms\n", sent_ms, done_ms,
		 red, green);
	zassert_between_inclusive(red, sent_ms, done_ms + LATE_MS, "red at %lld ms", red);
	zassert_within(green - red, LED_5HZ_MS / 2, LED_REFRESH_MS, "green %lld ms after red",
		       green - red);
}

/*
 * The drive alone with the payload's red, and a host that sends one command
 * without data. The look that finds the set configured starts the host's
 * storage countdown from the time-out at the start, and the payload reads the
 * activity and the time left. With no event of the host the countdown runs
 * out: the payload reads no activity, and green shows over the payload's red.
 * TEST UNIT READY starts the countdown again: red without the transfer blink
 * until it has run out, then green again.
 */
START_CASE(test_storage_command, CONFIG_TEST_START_STORAGE_COMMAND)
{
	int64_t configured;
	int64_t seen;
	int64_t sent;
	int64_t done;

	disk_prepare_volume(true, image_storage_red, sizeof(image_storage_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	configured = k_uptime_get();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	seen = looks_wait(configured);
	zassert_true(storage_active(), "no storage activity after the configuration");
	(void)check_left(STORAGE_TIMEOUT_MS, host_configured_look_ms(), seen);

	/* The countdown runs out by the time-out after the look, and the hold-off with it. */
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(seen + STORAGE_TIMEOUT_MS + LATE_MS + QUIET_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	zassert_equal(storage_left(), 0U, "time left after the countdown ran out");
	check_led_steady(PNP_STATUS_LED_GREEN, seen + STORAGE_TIMEOUT_MS + LATE_MS, k_uptime_get());

	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	zassert_true(storage_active(), "no storage activity after the command");
	(void)check_left(STORAGE_TIMEOUT_MS, sent, done);
	k_sleep(K_TIMEOUT_ABS_MS(sent + STORAGE_TIMEOUT_MS));
	check_led_steady(PNP_STATUS_LED_RED, done + LATE_MS, sent + STORAGE_TIMEOUT_MS);
	check_led_solid(PNP_STATUS_LED_GREEN, done + STORAGE_TIMEOUT_MS + LATE_MS);
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	check_drive_down(0U, 0U, 1U);
}

/*
 * The drive alone, with the activity's categories hidden by their flag, under
 * the idle green. A read starts the countdown again from the time-out, and
 * the transfer blink shows over the green. Under reads that follow each other
 * the blink runs on at its period, and it ends 200 ms after the last read.
 */
START_CASE(test_storage_read, CONFIG_TEST_START_STORAGE_READ)
{
	struct fake_led_event events[32];
	int64_t last_on = -1;
	int64_t first;
	int64_t sent;
	int64_t done;
	int64_t end;
	size_t on = 0U;
	size_t n;

	disk_prepare_volume(true, image_storage_activity_off, sizeof(image_storage_activity_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + QUIET_MS));
	check_led_steady(PNP_STATUS_LED_GREEN, end + LATE_MS, k_uptime_get());

	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	(void)check_left(STORAGE_TIMEOUT_MS, sent, done);
	check_transfer_blink(sent, done);

	/* Reads one after the other for three tails of the blink, once the first blink is over. */
	k_sleep(K_TIMEOUT_ABS_MS(done + QUIET_MS));
	first = k_uptime_get();
	while (k_uptime_get() < (first + (3 * STORAGE_TAIL_MS))) {
		zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
		k_msleep(STORAGE_TAIL_MS / 4);
	}

	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	check_led_solid(PNP_STATUS_LED_GREEN, done + STORAGE_TAIL_MS + LATE_MS);
	n = fake_led_events(first, events, ARRAY_SIZE(events));
	for (size_t i = 0U; i < n; i++) {
		if ((events[i].colour != PNP_STATUS_LED_RED) || !events[i].on) {
			continue;
		}

		if (last_on >= 0) {
			zassert_within(events[i].ms - last_on, LED_5HZ_MS, LED_REFRESH_MS,
				       "red on after %lld ms", events[i].ms - last_on);
		}

		last_on = events[i].ms;
		on++;
	}

	TC_PRINT("reads from %lld to %lld ms: red on %zu times, last at %lld ms, last change at "
		 "%lld ms\n",
		 first, done, on, last_on, (n > 0U) ? events[n - 1U].ms : -1);
	zassert_true(on >= ((done - first) / LED_5HZ_MS), "red turned on %zu times", on);
	/* The last half of the blink began at least half a period after the last read. */
	zassert_true((n > 0U) && (events[n - 1U].ms >= (sent + (STORAGE_TAIL_MS / 2))),
		     "the blink ended before %lld ms", sent + (STORAGE_TAIL_MS / 2));
	check_drive_down(0U, 0U, 1U);
}

/*
 * The payload writes a storage time-out of 3000 ms once the hold-off has
 * passed: the countdown starts again from it, and the payload reads the time
 * left, which the countdown moves between two reads. Red shows until the
 * time-out has passed, with no event of the host. TEST UNIT READY starts the
 * countdown again from the time-out written.
 */
START_CASE(test_storage_timeout, CONFIG_TEST_START_STORAGE_TIMEOUT)
{
	int64_t written;
	int64_t sent;
	int64_t done;
	int64_t end;

	disk_prepare_volume(true, image_storage_timeout, sizeof(image_storage_timeout));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	/* The write comes after the hold-off, and before the end. */
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	written = host_config_ms() + HOLD_OFF_MS;
	zassert_true(storage_active(), "no storage activity after the write");
	(void)check_left(TIMEOUT_WRITTEN_MS, written, end);
	k_msleep(QUIET_MS);
	(void)check_left(TIMEOUT_WRITTEN_MS, written, end);
	k_sleep(K_TIMEOUT_ABS_MS(written + TIMEOUT_WRITTEN_MS));
	check_led_steady(PNP_STATUS_LED_RED, end + LATE_MS, written + TIMEOUT_WRITTEN_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + TIMEOUT_WRITTEN_MS + LATE_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	zassert_equal(storage_left(), 0U, "time left after the countdown ran out");

	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	(void)check_left(TIMEOUT_WRITTEN_MS, sent, done);
	k_sleep(K_TIMEOUT_ABS_MS(sent + TIMEOUT_WRITTEN_MS));
	check_led_steady(PNP_STATUS_LED_RED, done + LATE_MS, sent + TIMEOUT_WRITTEN_MS);
	check_led_solid(PNP_STATUS_LED_GREEN, done + TIMEOUT_WRITTEN_MS + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/*
 * A storage time-out of 0. Written under the keyboard alone, where nothing
 * counts down, it opens no category: the payload's red stays until the
 * stroke. The drive alone then counts down from 0, and its inactive category
 * shows from the look that finds it configured, through the delay. A time-out
 * of 2000 ms written then shows red, and 0 written while the countdown runs
 * shows green at once. The host's commands find no time left after that.
 */
START_CASE(test_storage_zero, CONFIG_TEST_START_STORAGE_ZERO)
{
	int64_t from;
	int64_t joined;
	int64_t green;
	int64_t red;

	disk_prepare_volume(true, image_storage_zero, sizeof(image_storage_zero));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_false(storage_active(), "storage activity under the keyboard alone");
	zassert_equal(storage_left(), 0U, "time left after a write of 0");
	/* LED_R at the hold-off's end, the write of 0 and its delay: red until the stroke. */
	check_led_steady(PNP_STATUS_LED_RED, joined + HOLD_OFF_MS + LATE_MS,
			 host_first_submit_ms(joined) - LED_REFRESH_MS);

	zassert_ok(host_wait_removed(K_SECONDS(1)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	zassert_true(WAIT_FOR(host_configured_look_ms() >= 0, LATE_MS * USEC_PER_MSEC, k_msleep(1)),
		     "no look after the configuration");

	/* Green once the change of persona has shown its minimum time, until the write. */
	from = MAX(host_configured_look_ms(), host_connect_ms() + LED_5HZ_MS) + LATE_MS;
	k_sleep(K_TIMEOUT_ABS_MS(from));
	zassert_false(storage_active(), "storage activity with a time-out of 0");
	zassert_true(WAIT_FOR(fake_led_first_on(PNP_STATUS_LED_RED, from) >= 0,
			      (ZERO_DELAY_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "no red after the delay");
	red = fake_led_first_on(PNP_STATUS_LED_RED, from);
	TC_PRINT("looked at %lld ms, red at %lld ms\n", host_configured_look_ms(), red);
	zassert_true(red >= (host_configured_look_ms() + ZERO_DELAY_MS), "red at %lld ms", red);
	check_led_steady(PNP_STATUS_LED_GREEN, from, red);
	zassert_true(storage_active(), "no storage activity after the write of 2000 ms");
	(void)check_left(ZERO_WRITTEN_MS, red - LED_REFRESH_MS, red);

	zassert_true(WAIT_FOR(fake_led_first_on(PNP_STATUS_LED_GREEN, red) >= 0,
			      (ZERO_DELAY_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "no green after the delay");
	green = fake_led_first_on(PNP_STATUS_LED_GREEN, red);
	TC_PRINT("green again at %lld ms\n", green);
	zassert_between_inclusive(green - red, ZERO_DELAY_MS - LED_REFRESH_MS,
				  ZERO_DELAY_MS + LATE_MS, "green %lld ms after red", green - red);
	check_led_steady(PNP_STATUS_LED_RED, red, green);

	k_sleep(K_TIMEOUT_ABS_MS(green + LATE_MS));
	for (int i = 0; i < 2; i++) {
		zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED,
			      "TEST UNIT READY failed");
		zassert_false(storage_active(), "storage activity after a command");
		zassert_equal(storage_left(), 0U, "time left after a command");
	}

	check_led_solid(PNP_STATUS_LED_GREEN, green + LATE_MS);
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
}

/*
 * The countdown across the personas. Under the drive alone the payload writes
 * a time-out of 3000 ms and lets 1000 ms pass, with the host silent, before
 * it presents the keyboard alone: the leave ends the countdown with the time
 * left then. That time stays under the keyboard alone, where the payload
 * reads no activity and no red shows, and under OFF, where only the payload's
 * processing blink shows. The set of both then counts down from the time-out
 * again, from the look that finds it configured: the payload reads the
 * activity.
 */
START_CASE(test_storage_personas, CONFIG_TEST_START_STORAGE_PERSONAS)
{
	const struct host_report *reports;
	struct host_call removals[2];
	int64_t written;
	int64_t from;
	int64_t red;
	uint16_t kept;
	uint16_t left;

	disk_prepare_volume(true, image_storage_personas, sizeof(image_storage_personas));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	written = host_config_ms() + HOLD_OFF_MS;

	/* The write is the last event: the delay passes between it and the leave. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	calls_get(HOST_CALL_REMOVE, removals, 1U);
	kept = storage_left();
	TC_PRINT("written after %lld ms, removed at %lld ms: %u ms kept\n", written,
		 removals[0].called_ms, kept);
	zassert_between_inclusive(kept, PERSONAS_TIMEOUT_MS - (removals[0].called_ms - written),
				  PERSONAS_TIMEOUT_MS - PERSONAS_DELAY_MS, "%u ms kept", kept);
	zassert_false(storage_active(), "storage activity once the drive had left");

	host_attach(&desc);
	check_desc_default();
	/* Once the change of persona has shown its minimum time from before the presentation. */
	from = host_connect_ms() + LED_5HZ_MS + LATE_MS;
	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_zz, ARRAY_SIZE(reports_zz));
	zassert_equal(storage_left(), kept, "the time left moved under the keyboard alone");
	/* Injecting and processing blink green; OFF comes only after the second stroke. */
	(void)host_reports(&reports);
	red = fake_led_first_on(PNP_STATUS_LED_RED, from);
	zassert_true((red < 0) || (red >= reports[2].ms), "red at %lld ms under the keyboard alone",
		     red);

	zassert_ok(host_wait_removed(K_SECONDS(1)), "the keyboard did not leave");
	calls_get(HOST_CALL_REMOVE, removals, 2U);
	zassert_false(storage_active(), "storage activity under OFF");
	zassert_equal(storage_left(), kept, "the time left moved under OFF");
	/* Once injecting's tail has passed, within the delay under OFF. */
	k_sleep(K_TIMEOUT_ABS_MS(removals[1].returned_ms + PERSONAS_DELAY_MS));
	check_led_blink(PNP_STATUS_LED_GREEN, removals[1].returned_ms + LED_TAIL_MS + LATE_MS,
			removals[1].returned_ms + PERSONAS_DELAY_MS, LED_4HZ_MS, 2U);

	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_typed(reports_1, ARRAY_SIZE(reports_1));
	left = check_left(PERSONAS_TIMEOUT_MS, host_configured_look_ms(), k_uptime_get());
	zassert_true(left > kept, "%u ms left, %u ms kept", left, kept);
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_drive_down(0U, 2U, 1U);
}

/*
 * A payload whose pool never closes: the device arms with the invalid
 * indication latched, and the host configures the drive. The host's commands
 * still start the countdown, and a read opens the transfer blink, but none of
 * the three storage categories shows: the LED blinks red at 2 Hz, dark in
 * between, through the countdown, the read and the countdown's end, and
 * green never lights.
 */
START_CASE(test_storage_latched, CONFIG_TEST_START_STORAGE_LATCHED)
{
	struct host_call lend;
	int64_t presented;
	size_t periods;
	int64_t sent;
	int64_t done;

	disk_prepare_volume(true, image_statement, UNCLOSED_LEN);
	disk_set_init(0, 0, true);
	flow_start_kept();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	(void)looks_wait(k_uptime_get());
	zassert_true(storage_active(), "no storage activity after the configuration");

	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	zassert_true(storage_active(), "no storage activity after the read");
	(void)check_left(STORAGE_TIMEOUT_MS, sent, done);
	k_sleep(K_TIMEOUT_ABS_MS(done + STORAGE_TIMEOUT_MS + LATE_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	k_msleep(QUIET_MS);
	periods = (size_t)((k_uptime_get() - presented) / LED_2HZ_MS);
	check_led_red_blink(presented + LATE_MS, INT64_MAX, LED_2HZ_MS, periods - 1U);
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
	check_drive_down(0U, 0U, 1U);
}

/*
 * The drive alone after LED_OFF. The payload shows the activity's categories
 * again with their flag, then hides them and shows the transfer blink with
 * its flag, then hides the blink too, each for FLAGS_PHASE_MS. A read in each
 * phase shows what the flags let through: red without the blink, and green
 * once the countdown has run out; the blink until its tail has passed since
 * the read, and dark after it; and nothing.
 */
START_CASE(test_storage_flags, CONFIG_TEST_START_STORAGE_FLAGS)
{
	struct fake_led_event events[8];
	struct fake_led_event event;
	int64_t shown;
	int64_t phase;
	int64_t sent;
	int64_t done;
	size_t n;

	disk_prepare_volume(true, image_storage_flags, sizeof(image_storage_flags));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	/* The countdown from the write of the time-out, shown by the flag after LED_OFF. */
	phase = host_config_ms() + HOLD_OFF_MS - LATE_MS;
	zassert_true(WAIT_FOR(fake_led_first_on(PNP_STATUS_LED_RED, phase) >= 0,
			      (HOLD_OFF_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "no red after the hold-off");
	shown = fake_led_first_on(PNP_STATUS_LED_RED, phase);
	k_sleep(K_TIMEOUT_ABS_MS(shown + QUIET_MS));
	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	k_sleep(K_TIMEOUT_ABS_MS(shown + FLAGS_PHASE_MS - LED_REFRESH_MS));
	TC_PRINT("red at %lld ms, read from %lld to %lld ms\n", shown, sent, done);
	check_led_steady(PNP_STATUS_LED_RED, shown, sent + STORAGE_TIMEOUT_MS);
	check_led_steady(PNP_STATUS_LED_GREEN, done + STORAGE_TIMEOUT_MS + LATE_MS,
			 shown + FLAGS_PHASE_MS - LED_REFRESH_MS);

	/* The activity hidden: the green goes dark, and only the blink of a read shows. */
	k_sleep(K_TIMEOUT_ABS_MS(shown + FLAGS_PHASE_MS + LATE_MS));
	zassert_equal(fake_led_events(shown + FLAGS_PHASE_MS - LED_REFRESH_MS, &event, 1U), 1U,
		      "no change at the second phase");
	zassert_true((event.colour == PNP_STATUS_LED_GREEN) && !event.on,
		     "the %s half turned %s at %lld ms",
		     (event.colour == PNP_STATUS_LED_RED) ? "red" : "green",
		     event.on ? "on" : "off", event.ms);
	phase = event.ms;
	k_sleep(K_TIMEOUT_ABS_MS(phase + QUIET_MS));
	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	check_led_steady(PNP_STATUS_LED_OFF, phase, sent);
	check_transfer_blink(sent, done);
	k_sleep(K_TIMEOUT_ABS_MS(phase + FLAGS_PHASE_MS - LED_REFRESH_MS));
	check_led_steady(PNP_STATUS_LED_OFF, done + STORAGE_TAIL_MS + LATE_MS,
			 phase + FLAGS_PHASE_MS - LED_REFRESH_MS);
	/* The blink's last change, to dark, comes once the tail has passed since the read. */
	n = fake_led_events(sent, events, ARRAY_SIZE(events));
	TC_PRINT("read from %lld to %lld ms: %zu changes, the last at %lld ms\n", sent, done, n,
		 (n > 0U) ? events[n - 1U].ms : -1);
	zassert_true((n > 0U) && (n < ARRAY_SIZE(events)), "%zu changes after the read", n);
	zassert_true(events[n - 1U].ms >= (sent + STORAGE_TAIL_MS),
		     "the blink ended at %lld ms, before %lld ms", events[n - 1U].ms,
		     sent + STORAGE_TAIL_MS);

	/* The blink hidden too: a read shows nothing, nor does the end of its countdown. */
	k_sleep(K_TIMEOUT_ABS_MS(phase + FLAGS_PHASE_MS + LATE_MS + LED_5HZ_MS));
	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	k_sleep(K_TIMEOUT_ABS_MS(host_drive_done_ms() + STORAGE_TIMEOUT_MS + LATE_MS));
	check_led_steady(PNP_STATUS_LED_OFF, done + STORAGE_TAIL_MS + LATE_MS, k_uptime_get());
	check_drive_down(0U, 0U, 1U);
}

/*
 * The bus suspended after a command. The set stays configured, so the
 * countdown runs on and runs out while the bus is suspended: green shows over
 * the payload's red. The first command after the resume shows red again.
 */
START_CASE(test_storage_suspend, CONFIG_TEST_START_STORAGE_SUSPEND)
{
	int64_t sent;
	int64_t done;

	disk_prepare_volume(true, image_storage_red, sizeof(image_storage_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	host_suspend();
	TC_PRINT("command from %lld to %lld ms, suspended at %lld ms\n", sent, done,
		 k_uptime_get());
	k_sleep(K_TIMEOUT_ABS_MS(done + STORAGE_TIMEOUT_MS + LATE_MS));
	zassert_true(pnp_usb_device_configured(), "the drive left the configuration");
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	zassert_equal(storage_left(), 0U, "time left after the countdown ran out");
	k_msleep(QUIET_MS);
	check_led_steady(PNP_STATUS_LED_RED, done + LATE_MS, sent + STORAGE_TIMEOUT_MS);
	check_led_steady(PNP_STATUS_LED_GREEN, done + STORAGE_TIMEOUT_MS + LATE_MS, k_uptime_get());

	host_resume();
	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	zassert_true(storage_active(), "no storage activity after the command");
	k_sleep(K_TIMEOUT_ABS_MS(sent + STORAGE_TIMEOUT_MS));
	check_led_steady(PNP_STATUS_LED_RED, done + LATE_MS, sent + STORAGE_TIMEOUT_MS);
	check_led_solid(PNP_STATUS_LED_GREEN, done + STORAGE_TIMEOUT_MS + LATE_MS);
	check_drive_down(0U, 0U, 1U);
}

/*
 * The flow's own card calls are no activity of the host. After the start's
 * read and before the configuration nothing counts down, and the time-out at
 * the start is left. The look that finds the drive configured starts the
 * countdown before it lends the card, and the countdown runs on through the
 * lend, which takes long. The payload writes a long time-out; a hide then
 * withdraws the drive after a pause of the host and removes the file, and the
 * leave after them ends the countdown with the time left since the write.
 * Once the drive is configured again, without the hold-off, the lend at the
 * look that starts the countdown leaves the red of its time left steady.
 */
START_CASE(test_storage_own_calls, CONFIG_TEST_START_STORAGE_OWN_CALLS)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call lend;
	struct host_call card;
	int64_t written;
	uint16_t kept;

	disk_prepare_volume(true, image_storage_own_calls, sizeof(image_storage_own_calls));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, SLOW_LEND_MS);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	zassert_false(storage_active(), "storage activity before the configuration");
	zassert_equal(storage_left(), STORAGE_TIMEOUT_MS, "%u ms left before the configuration",
		      storage_left());
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));

	lend_wait(1U, SLOW_LEND_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true((lend.returned_ms - lend.called_ms) >= SLOW_LEND_MS, "the lend took %lld ms",
		     lend.returned_ms - lend.called_ms);
	(void)check_left(STORAGE_TIMEOUT_MS, host_configured_look_ms(), lend.called_ms);

	/* The write after the hold-off is the last event before the leave. */
	written = host_config_ms() + HOLD_OFF_MS;
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the file was not removed between the withdraw and the removal");
	kept = storage_left();
	TC_PRINT("written after %lld ms, pause from %lld ms, file removed at %lld ms, removal at "
		 "%lld ms: %u ms kept\n",
		 written, quiet.called_ms, card.returned_ms, removal.called_ms, kept);
	zassert_between_inclusive(kept, OWN_CALLS_TIMEOUT_MS - (removal.called_ms - written),
				  OWN_CALLS_TIMEOUT_MS - (card.returned_ms - quiet.called_ms),
				  "%u ms kept", kept);
	zassert_false(storage_active(), "storage activity once the drive had left");
	k_msleep(QUIET_MS);
	zassert_equal(storage_left(), kept, "the time left moved once the drive had left");

	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	lend_wait(2U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	(void)check_left(OWN_CALLS_TIMEOUT_MS, host_configured_look_ms(), lend.called_ms);
	k_sleep(K_TIMEOUT_ABS_MS(lend.returned_ms + QUIET_MS));
	check_led_steady(PNP_STATUS_LED_RED, host_configured_look_ms() + LATE_MS, k_uptime_get());
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_drive_down(0U, 1U, 1U);
}

/*
 * OFF out of the drive alone, after a host that read and then fell silent:
 * the leave ends the countdown before the removal, with the time left then,
 * which the host's last command and the removal bound, and which stays. From
 * the removal on the payload's red shows, without the green of a countdown
 * run out.
 */
START_CASE(test_storage_leave, CONFIG_TEST_START_STORAGE_LEAVE)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	int64_t from;
	int64_t sent;
	int64_t done;
	uint16_t kept;

	disk_prepare_volume(true, image_storage_leave, sizeof(image_storage_leave));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	/* Reads for two thirds of the delay, which starts once the hold-off has passed. */
	from = host_config_ms() + HOLD_OFF_MS;
	k_sleep(K_TIMEOUT_ABS_MS(from));
	while (k_uptime_get() < (from + ((2 * LEAVE_DELAY_MS) / 3))) {
		zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
		k_msleep(STORAGE_TAIL_MS / 4);
	}

	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	zassert_ok(host_wait_removed(K_SECONDS(2)), "the drive did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	kept = storage_left();
	TC_PRINT("last command from %lld to %lld ms, withdrawn at %lld ms, removal at %lld ms: %u "
		 "ms kept\n",
		 sent, done, withdraw.returned_ms, removal.called_ms, kept);
	zassert_false(removal.active, "storage activity at the removal");
	zassert_true(kept > 0U, "the countdown ran out before the leave");
	zassert_between_inclusive(kept, STORAGE_TIMEOUT_MS - (removal.called_ms - sent),
				  STORAGE_TIMEOUT_MS - (withdraw.returned_ms - done), "%u ms kept",
				  kept);
	zassert_false(storage_active(), "storage activity once the drive had left");

	/* Once the change of persona, open from the pause on, has shown its minimum time. */
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_led_solid(PNP_STATUS_LED_RED,
			MAX(removal.returned_ms, quiet.called_ms + LED_5HZ_MS) + LATE_MS);
	zassert_equal(storage_left(), kept, "the time left moved once the drive had left");
	check_disconnects(0U, 1U);
	zassert_equal(disk_deinits(), 1U + lends_taken(), "%u DEINITs", disk_deinits());
}

/*
 * OFF out of the drive alone, under a host that reads it up to the removal:
 * the leave ends the countdown and closes the storage categories before the
 * removal, though the host's commands run on until then. From the removal's
 * call on the green half stays dark, so neither the transfer blink nor the
 * green of a countdown run out shows: the change of persona, which ranks
 * above them, blinks red until the leave's end, and then the payload's red
 * holds. The time left stays.
 */
START_CASE(test_storage_leave_reading, CONFIG_TEST_START_STORAGE_LEAVE_READING)
{
	struct host_call removal;
	uint32_t reads;
	uint16_t kept;
	int64_t lit;
	bool red;
	bool green;

	disk_prepare_volume(true, image_storage_red_off, sizeof(image_storage_red_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);

	reads = host_drive_read_on(&lun);
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the drive did not leave");
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	kept = storage_left();
	TC_PRINT("%u reads until %lld ms, removal from %lld to %lld ms: %u ms kept\n", reads,
		 host_drive_done_ms(), removal.called_ms, removal.returned_ms, kept);
	zassert_true(reads > 0U, "no read passed");
	zassert_false(removal.active, "storage activity at the removal");
	zassert_true(kept > 0U, "the countdown ran out under the reads");
	zassert_false(storage_active(), "storage activity once the drive had left");

	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_led_solid(PNP_STATUS_LED_RED, removal.returned_ms + LATE_MS);
	/* Read last: the record now holds the whole time since the removal's call. */
	fake_led_state_at(removal.called_ms + LED_REFRESH_MS, &red, &green);
	zassert_false(green, "green at %lld ms", removal.called_ms + LED_REFRESH_MS);
	lit = fake_led_first_on(PNP_STATUS_LED_GREEN, removal.called_ms + LED_REFRESH_MS);
	zassert_equal(lit, -1, "green at %lld ms, the removal called at %lld ms", lit,
		      removal.called_ms);
	zassert_equal(storage_left(), kept, "the time left moved once the drive had left");
	check_disconnects(0U, 1U);
	zassert_equal(disk_deinits(), 1U + lends_taken(), "%u DEINITs", disk_deinits());
}

/*
 * LED_OFF and both storage flags cleared, then a statement whose keyboard no
 * host configures: the third time-out arms the device, and arming opens the
 * gates again. The enumeration blink shows until the host configures the
 * armed drive, then the host's storage countdown, without idle green, and the
 * transfer blink at a read.
 */
START_CASE(test_storage_armed, CONFIG_TEST_START_STORAGE_ARMED)
{
	struct host_call lend;
	int64_t sent;
	int64_t done;

	disk_prepare_volume(true, image_storage_armed, sizeof(image_storage_armed));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	for (int i = 0; i < 3; i++) {
		check_presented_again(TEST_VID, TEST_PID, false);
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	host_attach(&desc);
	check_desc_default();
	zassert_true(lend_latest(&lend), "no lend");
	check_lend_first(&lend, host_removed_ms());
	check_armed_idle(host_connect_ms());

	zassert_equal(storage_read(), BOT_STATUS_PASSED, "the read failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	check_transfer_blink(sent, done);
	k_sleep(K_TIMEOUT_ABS_MS(sent + STORAGE_TIMEOUT_MS));
	check_led_steady(PNP_STATUS_LED_RED, done + STORAGE_TAIL_MS + LATE_MS,
			 sent + STORAGE_TIMEOUT_MS);
	check_led_solid(PNP_STATUS_LED_GREEN, done + STORAGE_TIMEOUT_MS + LATE_MS);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 4U, 1U);
}

/*
 * The pieces of a read or a write of the host: the mass storage class moves
 * the data one buffer at a time, through one buffer, so it reads the first
 * piece of a read at the command and each next one once the host has taken
 * the one before, and hands on each piece of a write once the host has sent
 * all of it. The host pauses between two pieces for less than the storage
 * time-out, and two pauses outlast it.
 */
#define PIECE_SIZE     CONFIG_USBD_MSC_SCSI_BUFFER_SIZE
#define PIECE_BLOCKS   (PIECE_SIZE / DISK_SECTOR_SIZE)
#define PIECE_PAUSE_MS 700

BUILD_ASSERT(!IS_ENABLED(CONFIG_USBD_MSC_DOUBLE_BUFFERING), "the cases count on one buffer");
BUILD_ASSERT(((PIECE_PAUSE_MS + LATE_MS) < STORAGE_TIMEOUT_MS) &&
		     ((2 * PIECE_PAUSE_MS) > (STORAGE_TIMEOUT_MS + LATE_MS)),
	     "one pause within the time-out, two beyond it");

/* The last two pieces of the disk, which the write of the host covers. */
#define PIECE_WRITE_LBA (DISK_SECTOR_COUNT - (2U * PIECE_BLOCKS))

/* Sends the command block of a read, or with @p read false of a write, of @p pieces from @p lba. */
static void piece_command(bool read, uint32_t lba, size_t pieces)
{
	const uint16_t blocks = (uint16_t)(pieces * PIECE_BLOCKS);
	uint8_t cb[BOT_CB_MAX];
	size_t len;

	len = read ? bot_cb_read(cb, lba, blocks) : bot_cb_write(cb, lba, blocks);
	zassert_ok(bot_send_cbw(&lun, cb, len, read ? BOT_DIR_IN : BOT_DIR_OUT,
				(uint32_t)(pieces * PIECE_SIZE)),
		   "the command block was not sent");
}

/* Takes the next piece of a read, in transfers of the host's largest; with @p zeros, all zeros. */
static void piece_in(bool zeros)
{
	uint8_t data[HOST_XFER_MAX];
	size_t moved;

	for (size_t done = 0U; done < PIECE_SIZE; done += sizeof(data)) {
		zassert_ok(bot_data_in(&lun, data, sizeof(data), &moved),
			   "the piece was not taken");
		zassert_equal(moved, sizeof(data), "%zu bytes of the piece came", moved);
		for (size_t i = 0U; zeros && (i < sizeof(data)); i++) {
			zassert_equal(data[i], 0U, "byte %zu of the piece is 0x%02x", done + i,
				      data[i]);
		}
	}
}

/* Sends the next piece of a write, of zeros, in transfers of the host's largest. */
static void piece_out(void)
{
	const uint8_t data[HOST_XFER_MAX] = {0};
	size_t moved;

	for (size_t done = 0U; done < PIECE_SIZE; done += sizeof(data)) {
		zassert_ok(bot_data_out(&lun, data, sizeof(data), &moved),
			   "the piece was not sent");
	}
}

/* The status that ends a read or a write of pieces: it passed, and moved every byte. */
static void piece_status(void)
{
	struct bot_result res;

	zassert_ok(bot_receive_csw(&lun, &res), "no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "status %u", res.status);
	zassert_equal(res.residue, 0U, "residue %u", (unsigned int)res.residue);
}

/*
 * The LED from the command of a read until its countdown has run out, with
 * the activity's categories shown and no time left at the command. The class
 * read piece i of @p reads between the uptimes read_from[i] and read_to[i],
 * more than the blink's tail after the piece before. Each piece opens the
 * transfer blink for its tail, whose first half is red like the activity
 * under it: green shows once for each piece, as the blink's second half, half
 * a period after the piece and for half a period. Red holds between the
 * blinks and after the last one, and green comes back at the countdown's end,
 * one time-out after the last piece, and stays.
 */
static void check_pieces_led(const int64_t *read_from, const int64_t *read_to, size_t reads)
{
	const int64_t end_from = read_from[reads - 1U] + STORAGE_TIMEOUT_MS;
	const int64_t end_to = read_to[reads - 1U] + STORAGE_TIMEOUT_MS + LATE_MS;
	int64_t green;
	int64_t red;

	k_sleep(K_TIMEOUT_ABS_MS(end_to + LATE_MS));

	/* The command ends the green of the countdown before it: red, as the blink begins. */
	red = fake_led_first_on(PNP_STATUS_LED_RED, read_from[0]);
	zassert_between_inclusive(red, read_from[0], read_to[0] + LED_REFRESH_MS,
				  "red at %lld ms, the command from %lld ms", red, read_from[0]);
	for (size_t i = 0U; i < reads; i++) {
		green = fake_led_first_on(PNP_STATUS_LED_GREEN, red);
		zassert_between_inclusive(green, read_from[i] + (LED_5HZ_MS / 2),
					  read_to[i] + (LED_5HZ_MS / 2) + LED_REFRESH_MS,
					  "green at %lld ms, the piece from %lld to %lld ms", green,
					  read_from[i], read_to[i]);
		check_led_steady(PNP_STATUS_LED_RED, red, green);
		red = fake_led_first_on(PNP_STATUS_LED_RED, green);
		TC_PRINT("piece read from %lld to %lld ms: green from %lld to %lld ms\n",
			 read_from[i], read_to[i], green, red);
		zassert_within(red - green, LED_5HZ_MS / 2, LED_REFRESH_MS, "green for %lld ms",
			       red - green);
		check_led_steady(PNP_STATUS_LED_GREEN, green, red);
	}

	green = fake_led_first_on(PNP_STATUS_LED_GREEN, red);
	TC_PRINT("the countdown's green at %lld ms\n", green);
	zassert_between_inclusive(green, end_from, end_to, "the countdown's green at %lld ms",
				  green);
	check_led_steady(PNP_STATUS_LED_RED, red, green);
	check_led_steady(PNP_STATUS_LED_GREEN, green, k_uptime_get());
	zassert_equal(fake_led_violations(), 0U, "both halves were lit");
	zassert_equal(fake_led_overflows(), 0U, "the record of the LED is full");
}

/*
 * The drive alone, with the activity's categories shown, and a read of three
 * pieces that the host takes after a pause each, once the countdown of the
 * configuration has run out. The countdown and the transfer blink start again
 * at the command and at each piece that the class reads: the host stays
 * active through pauses that together outlast the time-out, and the LED shows
 * the activity's red, with the blink's green half after each piece. The class
 * has read the last piece when the host takes it, which starts nothing, and
 * the countdown runs out, with green, one time-out after the take of the
 * piece before.
 */
START_CASE(test_storage_data_read, CONFIG_TEST_START_STORAGE_DATA_READ)
{
	int64_t read_from[3];
	int64_t read_to[3];
	int64_t from;
	int64_t idle;
	int64_t to;
	int64_t end;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	idle = check_storage_red(end + LATE_MS);
	k_sleep(K_TIMEOUT_ABS_MS(idle + QUIET_MS));
	check_led_steady(PNP_STATUS_LED_GREEN, idle, k_uptime_get());

	piece_command(true, 0U, 3U);
	from = host_drive_sent_ms();
	to = k_uptime_get() + LATE_MS;
	read_from[0] = from;
	read_to[0] = to;
	for (size_t piece = 1U; piece < 3U; piece++) {
		k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
		zassert_true(storage_active(), "no storage activity before piece %zu", piece + 1U);
		(void)check_left(STORAGE_TIMEOUT_MS, from, to);
		from = k_uptime_get();
		piece_in(false);
		/* The class reads the next piece once its thread runs. */
		to = k_uptime_get() + LATE_MS;
		k_sleep(K_TIMEOUT_ABS_MS(to));
		(void)check_left(STORAGE_TIMEOUT_MS, from, to);
		read_from[piece] = from;
		read_to[piece] = to;
	}

	k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
	zassert_true(storage_active(), "no storage activity before the last piece");
	end = k_uptime_get();
	piece_in(false);
	piece_status();
	(void)check_left(STORAGE_TIMEOUT_MS, from, to);
	TC_PRINT("the piece before the last taken from %lld ms, the last from %lld ms\n", from,
		 end);

	k_sleep(K_TIMEOUT_ABS_MS(to + STORAGE_TIMEOUT_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	zassert_equal(storage_left(), 0U, "time left after the countdown ran out");
	check_pieces_led(read_from, read_to, ARRAY_SIZE(read_from));
	check_drive_down(0U, 0U, 1U);
}

/*
 * The read of test_storage_data_blink: enough pieces that the class reads the
 * last one later than the blink's tail and the lateness that the cases allow
 * after the command, which the case asserts.
 */
#define BLINK_PIECES 8U

/*
 * The drive alone, with the activity's categories hidden by their flag, under
 * the idle green, and a read of eight pieces that the host takes back to
 * back. The class reads each piece once the host has taken the one before, so
 * the blink that the command opens runs on at its period, as under commands
 * that follow each other, until 200 ms after the class read the last piece:
 * after the end of the blink of the command alone.
 */
START_CASE(test_storage_data_blink, CONFIG_TEST_START_STORAGE_DATA_BLINK)
{
	struct fake_led_event events[32];
	int64_t from[BLINK_PIECES];
	int64_t to[BLINK_PIECES];
	int64_t last_on = -1;
	int64_t command_to;
	int64_t read_from;
	int64_t read_to;
	int64_t sent;
	int64_t end;
	size_t on = 0U;
	size_t n;

	disk_prepare_volume(true, image_storage_activity_off, sizeof(image_storage_activity_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + QUIET_MS));
	check_led_steady(PNP_STATUS_LED_GREEN, end + LATE_MS, k_uptime_get());

	piece_command(true, 0U, BLINK_PIECES);
	sent = host_drive_sent_ms();
	command_to = k_uptime_get() + LATE_MS;
	for (size_t piece = 0U; piece < BLINK_PIECES; piece++) {
		from[piece] = k_uptime_get();
		piece_in(false);
		to[piece] = k_uptime_get();
		TC_PRINT("piece %zu taken from %lld to %lld ms\n", piece + 1U, from[piece],
			 to[piece]);
	}

	piece_status();

	/* The class read the last piece once the host had taken the one before it. */
	read_from = from[BLINK_PIECES - 2U];
	read_to = to[BLINK_PIECES - 2U] + LATE_MS;
	zassert_true(read_from >= (sent + STORAGE_TAIL_MS + LATE_MS),
		     "the last piece read from %lld ms, the command at %lld ms", read_from, sent);
	check_led_solid(PNP_STATUS_LED_GREEN, read_to + STORAGE_TAIL_MS + LATE_MS);
	n = fake_led_events(sent, events, ARRAY_SIZE(events));
	for (size_t i = 0U; i < n; i++) {
		if ((events[i].colour != PNP_STATUS_LED_RED) || !events[i].on) {
			continue;
		}

		if (last_on >= 0) {
			zassert_within(events[i].ms - last_on, LED_5HZ_MS, LED_REFRESH_MS,
				       "red on after %lld ms", events[i].ms - last_on);
		} else {
			zassert_between_inclusive(events[i].ms, sent, command_to + LED_REFRESH_MS,
						  "the blink began at %lld ms", events[i].ms);
		}

		last_on = events[i].ms;
		on++;
	}

	TC_PRINT("command at %lld ms, the last piece read from %lld to %lld ms: red on %zu times, "
		 "last at %lld ms, last change at %lld ms\n",
		 sent, read_from, read_to, on, last_on, (n > 0U) ? events[n - 1U].ms : -1);
	zassert_true(on >= ((read_from - sent) / LED_5HZ_MS), "red turned on %zu times", on);
	/* The last half of the blink began at least half a period after the last piece. */
	zassert_true((n > 0U) && (events[n - 1U].ms >= (read_from + (STORAGE_TAIL_MS / 2))),
		     "the blink ended before %lld ms", read_from + (STORAGE_TAIL_MS / 2));
	check_drive_down(0U, 0U, 1U);
}

/*
 * The drive alone, as in test_storage_data_read, and a write of two pieces of
 * zeros over blocks that hold zeros, which the host sends after a pause each.
 * The countdown and the transfer blink start again at the command and at each
 * piece that the class hands on: the last piece as well, whose write ends the
 * command.
 */
START_CASE(test_storage_data_write, CONFIG_TEST_START_STORAGE_DATA_WRITE)
{
	int64_t from;
	int64_t to;

	disk_prepare_volume(true, image_storage_activity_off, sizeof(image_storage_activity_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	/* The blocks hold zeros, so the write leaves the volume as it was. */
	piece_command(true, PIECE_WRITE_LBA, 2U);
	piece_in(true);
	piece_in(true);
	piece_status();

	piece_command(false, PIECE_WRITE_LBA, 2U);
	from = host_drive_sent_ms();
	to = k_uptime_get() + LATE_MS;
	for (size_t piece = 0U; piece < 2U; piece++) {
		k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
		zassert_true(storage_active(), "no storage activity before piece %zu", piece + 1U);
		(void)check_left(STORAGE_TIMEOUT_MS, from, to);
		from = k_uptime_get();
		piece_out();
		/* The class hands on the piece once its thread runs. */
		to = k_uptime_get() + LATE_MS;
		k_sleep(K_TIMEOUT_ABS_MS(to));
		(void)check_left(STORAGE_TIMEOUT_MS, from, to);
		check_transfer_blink(from, to - LATE_MS);
	}

	piece_status();
	zassert_equal(disk_writes(), 2U, "%u writes of the disk", disk_writes());
	k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
	zassert_true(storage_active(), "no storage activity after the last piece");
	(void)check_left(STORAGE_TIMEOUT_MS, from, to);

	k_sleep(K_TIMEOUT_ABS_MS(to + STORAGE_TIMEOUT_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	zassert_equal(storage_left(), 0U, "time left after the countdown ran out");
	check_drive_down(0U, 0U, 1U);
}

/*
 * A read of three pieces that the host starts while the key before the wait
 * for the end of its activity waits for the host, and takes after a pause
 * each. The wait lasts through the read, and ends one time-out after the take
 * of the piece before the last, when the class read the last piece.
 */
START_CASE(test_storage_data_wait, CONFIG_TEST_START_STORAGE_DATA_WAIT)
{
	const struct host_report *reports;
	int64_t released;
	int64_t submitted;
	int64_t from;
	int64_t to;

	disk_prepare_volume(true, image_wait_idle, sizeof(image_wait_idle));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	zassert_true(WAIT_FOR(host_submit_count() >= 1U, 3 * USEC_PER_SEC, k_msleep(1)),
		     "a was not submitted");
	piece_command(true, 0U, 3U);
	from = host_drive_sent_ms();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
	from = k_uptime_get();
	piece_in(false);
	k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
	from = k_uptime_get();
	piece_in(false);
	to = k_uptime_get();
	k_sleep(K_TIMEOUT_ABS_MS(from + PIECE_PAUSE_MS));
	piece_in(false);
	piece_status();

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	submitted = host_first_submit_ms(released + 1);
	TC_PRINT("a up at %lld ms, the piece before the last taken from %lld to %lld ms, b "
		 "submitted at %lld ms\n",
		 released, from, to, submitted);
	zassert_between_inclusive(submitted, from + STORAGE_TIMEOUT_MS - HOST_LAG_MS,
				  to + STORAGE_TIMEOUT_MS + LATE_MS,
				  "b submitted %lld ms after the take", submitted - from);
	check_complete(0U, 0U);
}

/*
 * The set of both after the payload's end, where only the host wakes the
 * runner, and a read of two pieces that the host takes once the countdown of
 * its command has run out. The take of the first makes the class read the
 * second, which raises the activity again with no command: the runner looks
 * at once, and again when that countdown runs out. The take of the last piece
 * reads nothing, and wakes no one.
 */
START_CASE(test_storage_data_raise, CONFIG_TEST_START_STORAGE_DATA_RAISE)
{
	int64_t sent;
	int64_t from;
	int64_t to;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_hid_storage_b, sizeof(image_hid_storage_b));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + STORAGE_TIMEOUT_MS + LATE_MS));
	zassert_false(storage_active(), "storage activity before the read");

	piece_command(true, 0U, 2U);
	sent = host_drive_sent_ms();
	k_sleep(K_TIMEOUT_ABS_MS(sent + STORAGE_TIMEOUT_MS + QUIET_MS));
	zassert_false(storage_active(), "storage activity after the countdown ran out");
	from = k_uptime_get();
	zassert_equal(host_looks(sent + STORAGE_TIMEOUT_MS + LATE_MS, from, &gap), 0U,
		      "a look once the countdown had run out");
	piece_in(false);
	/* The class reads the next piece once its thread runs, and the runner looks then. */
	to = k_uptime_get() + LATE_MS;
	k_sleep(K_TIMEOUT_ABS_MS(to));
	zassert_true(storage_active(), "no storage activity after the first piece");
	(void)check_left(STORAGE_TIMEOUT_MS, from, to);
	zassert_true(host_looks(from, to, &gap) > 0U, "no look at the piece that raised it");

	k_sleep(K_TIMEOUT_ABS_MS(to + STORAGE_TIMEOUT_MS));
	zassert_false(storage_active(), "storage activity after the second countdown");
	zassert_true(host_looks(from + STORAGE_TIMEOUT_MS, to + STORAGE_TIMEOUT_MS, &gap) > 0U,
		     "no look when the second countdown ran out");
	TC_PRINT("command at %lld ms, the first piece taken from %lld ms\n", sent, from);

	from = k_uptime_get();
	piece_in(false);
	piece_status();
	k_sleep(K_TIMEOUT_ABS_MS(k_uptime_get() + QUIET_MS));
	zassert_equal(host_looks(from, k_uptime_get(), &gap), 0U, "a look at the last piece");
	zassert_false(storage_active(), "storage activity after the last piece");
	check_complete(0U, 0U);
}

/*
 * As test_storage_data_raise, with a storage time-out of 0: the command still
 * wakes the runner for its event, but the pieces start no activity, and wake
 * no one.
 */
START_CASE(test_storage_data_zero, CONFIG_TEST_START_STORAGE_DATA_ZERO)
{
	int64_t sent;
	int64_t from;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_storage_data_zero, sizeof(image_storage_data_zero));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + QUIET_MS));

	piece_command(true, 0U, 2U);
	sent = host_drive_sent_ms();
	k_sleep(K_TIMEOUT_ABS_MS(sent + STORAGE_TIMEOUT_MS + QUIET_MS));
	zassert_true(host_looks(sent, sent + LATE_MS, &gap) > 0U, "no look at the command");
	zassert_false(storage_active(), "storage activity under a time-out of 0");
	from = k_uptime_get();
	piece_in(false);
	piece_in(false);
	piece_status();
	k_sleep(K_TIMEOUT_ABS_MS(k_uptime_get() + QUIET_MS));
	zassert_equal(host_looks(from, k_uptime_get(), &gap), 0U, "a look at a piece");
	zassert_false(storage_active(), "storage activity under a time-out of 0");
	zassert_equal(storage_left(), 0U, "time left under a time-out of 0");
	check_complete(0U, 0U);
}

/*
 * The button. The test presses it by reporting a key event of its button
 * with the value 1, and releases it with the value 0; the flow's callback
 * records a press, with its uptime, in the test's thread.
 */

/* The button's cooldown at the start, and the one that image_button_cooldown writes first. */
#define COOLDOWN_MS       1000
#define COOLDOWN_SHORT_MS 300

/* The delay of image_button_delay around its handler. */
#define AROUND_DELAY_MS 1000

/* How long the test watches the waits of an armed device. */
#define SLEEP_WATCH_MS 2000

/* The presses that the flow's record keeps until the runner takes them. */
#define PRESS_RECORD 4U

/* $_BUTTON_PUSH_RECEIVED, as the port answers it now. */
static uint16_t push_read(void)
{
	uint16_t value = UINT16_MAX;

	zassert_true(start_port.reserved_get(NULL, ID_BUTTON_PUSH, &value),
		     "the port does not answer the press variable");

	return value;
}

/* A press of the button and its release. Returns the uptime of the press. */
static int64_t press(void)
{
	const int64_t at = k_uptime_get();

	fake_button_press();
	fake_button_release();

	return at;
}

/* A press at @p at_ms, or at once when that has passed. Returns the uptime of the press. */
static int64_t press_at(int64_t at_ms)
{
	k_sleep(K_TIMEOUT_ABS_MS(at_ms));

	return press();
}

/* The flow's callback runs on the stack of the test's thread, which reports the presses. */
static void reporter_stack_print(void)
{
	stack_print(k_current_get(), NULL);
}

/*
 * The handler typed b after the press at @p from_ms, or after the flow's
 * thread was let go then: the machine entered the handler at its next step,
 * so its first report was submitted within LATE_MS.
 */
static void check_handler_typed(int64_t from_ms)
{
	int64_t submitted;

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	submitted = host_first_submit_ms(from_ms);
	TC_PRINT("the handler's first report submitted at %lld ms, from %lld ms\n", submitted,
		 from_ms);
	zassert_between_inclusive(submitted - from_ms, 0, LATE_MS,
				  "the handler's first report submitted %lld ms after %lld ms",
				  submitted - from_ms, from_ms);
}

/* Arming followed the press at @p pressed_ms at once: the set left the bus at @p removed_ms. */
static void check_armed_at_once(int64_t pressed_ms, int64_t removed_ms)
{
	TC_PRINT("pressed at %lld ms, the set removed at %lld ms\n", pressed_ms, removed_ms);
	zassert_between_inclusive(removed_ms - pressed_ms, 0, LATE_MS,
				  "the set left the bus %lld ms after the press",
				  removed_ms - pressed_ms);
}

/*
 * The button's default action armed the device, with @p error latched
 * before, if any, which can only be the early end's "invalid": arming took
 * the set presented off the bus, and presents the drive alone with the
 * default identity once the detach time has passed, with the card lent first.
 * The host configures the drive and finds the medium, and the test then takes
 * the drive off. The flow disabled the stack @p disables times, at the
 * arming's removal included. Returns the uptime of the arming's removal.
 */
static int64_t check_button_armed(enum pnp_start_error error, uint32_t disables)
{
	struct host_disconnects d;
	struct host_call lend;

	check_state(PNP_START_ARMING, error, STATE_WAIT_MS);
	host_attach(&desc);
	check_desc_default();
	host_disconnects(&d);
	check_disconnects(0U, disables);
	zassert_true(lend_latest(&lend), "no lend");
	check_lend_first(&lend, host_removed_ms());
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");

	if (error == PNP_START_ERROR_NONE) {
		check_armed_idle(host_connect_ms());
	} else {
		host_configure();
		check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
		host_drive_lun(&lun);
		check_led_invalid(host_connect_ms());
	}

	check_medium();
	check_state(PNP_START_ARMING, error, 0);
	check_drive_down(0U, disables, 1U);

	return d.called_ms;
}

/*
 * The waits of the drive alone slept from @p from_ms to @p to_ms, in which
 * the test pressed @p presses times and the host sent @p commands commands to
 * the drive: a look at least once in each period of the drive's look, and
 * only a few more, one at each press and at each command.
 */
static void check_looks_sleep(int64_t from_ms, int64_t to_ms, size_t presses, size_t commands)
{
	const size_t most = (size_t)((to_ms - from_ms) / DRIVE_LOOK_MS) + 2U + presses + commands;
	int64_t gap;
	const size_t n = host_looks(from_ms, to_ms, &gap);

	TC_PRINT("%zu looks from %lld to %lld ms, at most %lld ms without one\n", n, from_ms, to_ms,
		 gap);
	zassert_true(n <= most, "%zu looks in %lld ms", n, to_ms - from_ms);
	zassert_true(gap <= (DRIVE_LOOK_MS + LATE_MS), "%lld ms without a look", gap);
}

/* The green half went dark at least once from @p from_ms to @p to_ms. */
static void check_green_dark(int64_t from_ms, int64_t to_ms)
{
	struct fake_led_event events[16];
	const size_t n = fake_led_events(from_ms, events, ARRAY_SIZE(events));
	bool dark = false;

	for (size_t i = 0U; (i < n) && (events[i].ms < to_ms); i++) {
		if ((events[i].colour == PNP_STATUS_LED_GREEN) && !events[i].on) {
			dark = true;
		}
	}

	zassert_true(dark, "the green half stayed lit from %lld to %lld ms", from_ms, to_ms);
}

/*
 * A press during the card read of the start waits in the record: the first
 * look, once the payload has passed its checks, counts it and arms the
 * device. The payload does not run and no keyboard reaches the bus: the drive
 * alone with the default identity answers the kept request, as at an error of
 * the start, with nothing latched.
 */
START_CASE(test_button_card_read, CONFIG_TEST_START_BUTTON_CARD_READ)
{
	struct host_call lend;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	zassert_equal(push_read(), 0U, "the press variable is not 0 at the start");
	flow_start();
	host_keep_request();
	kept_note();
	zassert_equal(pnp_start_state(), PNP_START_BOOT, "state %d while the card is read",
		      pnp_start_state());
	(void)press();
	disk_open_gate();

	(void)check_error(PNP_START_ERROR_NONE, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(host_calls(HOST_CALL_PRESENT, NULL, 0U), 1U, "%zu presentations",
		      host_calls(HOST_CALL_PRESENT, NULL, 0U));
	zassert_equal(host_submit_count(), 0U, "a report was submitted");
	zassert_equal(push_read(), 1U, "the press did not count");
	check_medium();
	check_drive_down(0U, 0U, 1U);
	reporter_stack_print();
}

/*
 * A press during the card read of a payload that the start refuses: the
 * device arms with the error before any look, and its first look drops the
 * press unread. The armed device's waits sleep.
 */
START_CASE(test_button_refused, CONFIG_TEST_START_BUTTON_REFUSED)
{
	struct host_call lend;
	int64_t presented;
	int64_t quiet;

	disk_prepare_volume(true, image_statement, UNCLOSED_LEN);
	disk_set_init(0, 0, true);
	flow_start();
	host_keep_request();
	kept_note();
	(void)press();
	disk_open_gate();

	presented = check_error(PNP_START_ERROR_INVALID, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	check_medium();
	quiet = k_uptime_get();
	k_sleep(K_TIMEOUT_ABS_MS(quiet + SLEEP_WATCH_MS));
	check_looks_sleep(quiet, k_uptime_get(), 0U, 0U);
	zassert_equal(push_read(), 0U, "the press counted");
	check_state(PNP_START_ARMING, PNP_START_ERROR_INVALID, 0);
	check_led_invalid(presented + LATE_MS);
	check_drive_down(0U, 0U, 1U);
	reporter_stack_print();
}

/*
 * A press inside the wait for the host of the first presentation: the wait
 * returns, and the run loop arms the device before the payload's first step.
 */
START_CASE(test_button_first_wait, CONFIG_TEST_START_BUTTON_FIRST_WAIT)
{
	int64_t pressed;
	int64_t removed;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	check_running();
	pressed = press();
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	zassert_equal(host_submit_count(), 0U, "a report was submitted");
	reporter_stack_print();
}

/*
 * The cooldown, with the handler's text to tell each press that counted. A
 * second press inside the cooldown has no effect at all, and the cooldown
 * runs from the press that counted, not from the one dropped. The cooldown
 * that the payload writes holds from the next look, and a cooldown of 0
 * counts every press.
 */
START_CASE(test_button_cooldown, CONFIG_TEST_START_BUTTON_COOLDOWN)
{
	const struct host_report *reports;
	int64_t pressed[6];
	int64_t released;

	disk_prepare_volume(true, image_button_cooldown, sizeof(image_button_cooldown));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	/* Inside the first delay, with the cooldown of the start. */
	pressed[0] = press_at(released + 100);
	check_handler_typed(pressed[0]);
	pressed[1] = press_at(pressed[0] + 400);
	host_clear_reports();
	check_no_more_reports(0U);
	/* Inside the cooldown of the press dropped, past that of the one that counted. */
	pressed[2] = press_at(pressed[0] + COOLDOWN_MS + 100);
	zassert_true(pressed[2] < (pressed[1] + COOLDOWN_MS), "pressed %lld ms after the second",
		     pressed[2] - pressed[1]);
	check_handler_typed(pressed[2]);

	/* The first delay's end: the shorter cooldown is written before c. */
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_c) - 1U].ms;
	pressed[3] = press_at(MAX(released, pressed[2] + COOLDOWN_SHORT_MS) + 200);
	zassert_true(pressed[3] < (pressed[2] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the press before", pressed[3] - pressed[2]);
	check_handler_typed(pressed[3]);

	/* The second delay's end: a cooldown of 0 is written before a. */
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	pressed[4] = press_at(released + 100);
	check_handler_typed(pressed[4]);
	pressed[5] = press_at(pressed[4] + (COOLDOWN_SHORT_MS / 3));
	check_handler_typed(pressed[5]);

	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * The press variable, with the button disabled: 0 at the start, and 1 after a
 * press that counts, whatever the button does with it. The payload's write
 * clears it, and a press dropped inside the cooldown does not set it. A
 * release is no press: it neither sets it nor starts a cooldown. The variable
 * keeps its value across a change of persona and across a restart of the
 * payload.
 */
START_CASE(test_button_push, CONFIG_TEST_START_BUTTON_PUSH)
{
	const struct host_report *reports;
	int64_t released;
	int64_t pressed;

	disk_prepare_volume(true, image_button_push, sizeof(image_button_push));
	disk_set_init(0, 0, true);
	zassert_equal(push_read(), 0U, "the press variable is not 0 at the start");
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	zassert_equal(push_read(), 0U, "the press variable is not 0 at the payload's start");

	/* Inside the first delay. */
	pressed = press_at(released + 100);
	k_msleep(LATE_MS);
	zassert_equal(push_read(), 1U, "the press did not set the press variable");

	/* The payload's write before b clears it; a press inside the cooldown leaves it. */
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(push_read(), 0U, "the payload's write did not clear the press variable");
	(void)press_at(pressed + 600);
	k_msleep(LATE_MS);
	zassert_equal(push_read(), 0U, "a press inside the cooldown set the press variable");

	/*
	 * A release past the cooldown, then a press that counts only if the
	 * release was no press, and if the cooldown ran from the press that
	 * counted.
	 */
	k_sleep(K_TIMEOUT_ABS_MS(pressed + COOLDOWN_MS + 100));
	fake_button_release();
	k_msleep(LATE_MS);
	zassert_equal(push_read(), 0U, "the release set the press variable");
	(void)press_at(pressed + COOLDOWN_MS + 400);
	k_msleep(LATE_MS);
	zassert_equal(push_read(), 1U, "the press after the release did not count");

	/* The statement after the second delay. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	zassert_equal(push_read(), 1U, "the change of persona changed the press variable");

	/* The restart presents the default keyboard again. */
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_equal(push_read(), 1U, "the restart changed the press variable");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(push_read(), 0U, "the payload's write did not clear the press variable");
	check_running();
	reporter_stack_print();
}

/*
 * The button disabled by the payload: a press that counts sets the press
 * variable and does nothing more, while the payload runs and after its end.
 */
START_CASE(test_button_disabled, CONFIG_TEST_START_BUTTON_DISABLED)
{
	const struct host_report *reports;
	int64_t released;
	int64_t pressed;
	int64_t end;

	disk_prepare_volume(true, image_button_disabled, sizeof(image_button_disabled));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	/* Inside the delay, which runs on to its end. */
	pressed = press_at(released + 100);
	k_msleep(LATE_MS);
	zassert_equal(push_read(), 1U, "the press did not count");
	check_running();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	(void)host_reports(&reports);
	zassert_between_inclusive(reports[0].ms - released, DELAY_MS - HOST_LAG_MS,
				  DELAY_MS + LATE_MS, "b came %lld ms after a",
				  reports[0].ms - released);
	zassert_equal(push_read(), 0U, "the payload's write did not clear the press variable");

	/* After the end, past the cooldown. */
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	pressed = press_at(MAX(end, pressed + COOLDOWN_MS) + 100);
	k_sleep(K_TIMEOUT_ABS_MS(pressed + QUIET_MS));
	zassert_equal(push_read(), 1U, "the press after the end did not count");
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, 0);
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "a set was removed");
	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * The handler out of a delay: a press inside the payload's delay runs the
 * handler at once, and the delay goes on after the handler for the time that
 * it had left. A second press, past the cooldown while the handler runs, is
 * dropped: the handler does not run again.
 */
START_CASE(test_button_handler_delay, CONFIG_TEST_START_BUTTON_HANDLER_DELAY)
{
	const struct host_report *reports;
	int64_t released;
	int64_t pressed;
	int64_t closed;
	int64_t left;

	disk_prepare_volume(true, image_button_delay, sizeof(image_button_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	pressed = press_at(released + 300);
	left = released + AROUND_DELAY_MS - pressed;
	check_handler_typed(pressed);

	/* Inside the handler's own delay. */
	(void)press_at(pressed + COOLDOWN_MS + 100);
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	(void)host_reports(&reports);
	closed = reports[ARRAY_SIZE(reports_c) - 1U].ms;

	/* The rest of the payload's delay, then a, and no b before it. */
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	TC_PRINT("pressed at %lld ms, %lld ms left, closed at %lld ms, a at %lld ms\n", pressed,
		 left, closed, reports[0].ms);
	zassert_between_inclusive(reports[0].ms - closed, left - HOST_LAG_MS, left + LATE_MS,
				  "a came %lld ms after the close", reports[0].ms - closed);
	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * The handler inside a run of instructions without a wait: a press runs it at
 * the next step, and the payload's loop goes on after it, where a later press
 * runs it again.
 */
START_CASE(test_button_handler_loop, CONFIG_TEST_START_BUTTON_HANDLER_LOOP)
{
	const struct host_report *reports;
	int64_t pressed;

	disk_prepare_volume(true, image_button_loop, sizeof(image_button_loop));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);

	pressed = press_at(reports[ARRAY_SIZE(reports_a) - 1U].ms + 200);
	check_handler_typed(pressed);
	pressed = press_at(pressed + COOLDOWN_MS + 100);
	check_handler_typed(pressed);
	check_running();
	reporter_stack_print();
}

/*
 * The handler after a statement of the port during which the press came: a
 * press while the statement's keyboard waits for the host runs the handler
 * once the statement has returned, before the payload's next instruction.
 */
START_CASE(test_button_handler_statement, CONFIG_TEST_START_BUTTON_HANDLER_STATEMENT)
{
	int64_t joined;

	disk_prepare_volume(true, image_button_statement, sizeof(image_button_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);

	(void)press();
	k_msleep(QUIET_MS);
	check_running();
	zassert_false(start_led_commanded(), "the handler ran inside the statement");
	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_typed(reports_bc, ARRAY_SIZE(reports_bc));
	check_prompt(joined);
	zassert_true(start_led_commanded(), "the handler's LED command did not run");
	(void)check_end(PNP_STATUS_LED_RED, 0U, 1U);
	reporter_stack_print();
}

/*
 * A press after the payload cleared the flag of its handler: the default
 * action arms the device, and the handler does not run.
 */
START_CASE(test_button_handler_cleared, CONFIG_TEST_START_BUTTON_HANDLER_CLEARED)
{
	const struct host_report *reports;
	int64_t pressed;
	int64_t removed;
	size_t count;

	disk_prepare_volume(true, image_button_cleared, sizeof(image_button_cleared));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	count = host_submit_count();

	pressed = press_at(reports[ARRAY_SIZE(reports_a) - 1U].ms + 100);
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	zassert_equal(host_submit_count(), count, "a report was submitted after the press");
	reporter_stack_print();
}

/*
 * The handler after the payload's end: a press in COMPLETE runs it. The
 * state reads RUNNING while the runner steps the machine, and the LED leaves
 * the idle green for a running payload's; both come back once the handler
 * has ended.
 */
START_CASE(test_button_handler_end, CONFIG_TEST_START_BUTTON_HANDLER_END)
{
	int64_t pressed;
	int64_t end;

	disk_prepare_volume(true, image_button_end, sizeof(image_button_end));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_led_solid(PNP_STATUS_LED_GREEN, end + LED_TAIL_MS + LATE_MS);

	/* The handler's first report waits for the host meanwhile. */
	pressed = press();
	check_state(PNP_START_RUNNING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(pressed + UNTAKEN_MS));
	check_running();
	check_green_dark(pressed, k_uptime_get());
	check_handler_typed(pressed);
	(void)check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * A restart in the handler after the payload's end: the payload runs again
 * from its start, and ends again.
 */
START_CASE(test_button_handler_restart, CONFIG_TEST_START_BUTTON_HANDLER_RESTART)
{
	int64_t end;

	disk_prepare_volume(true, image_button_restart, sizeof(image_button_restart));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	(void)press_at(end + 100);
	check_state(PNP_START_RUNNING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "a set was removed");
	(void)check_complete(0U, 0U);
	reporter_stack_print();
}

/* A fault in the handler after the payload's end: the early end, as for a fault in the payload. */
START_CASE(test_button_handler_fault, CONFIG_TEST_START_BUTTON_HANDLER_FAULT)
{
	int64_t end;

	disk_prepare_volume(true, image_button_fault_inside, sizeof(image_button_fault_inside));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	(void)press_at(end + 100);
	zassert_true(WAIT_FOR(pnp_start_error() == PNP_START_ERROR_INVALID,
			      STATE_WAIT_MS * USEC_PER_MSEC, k_msleep(1)),
		     "the fault in the handler latched no error");
	host_clear_reports();
	check_no_more_reports(0U);
	(void)check_early_end();
	reporter_stack_print();
}

/*
 * A press that the handler takes inside the wait for the host of a statement,
 * then arming by the third time-out of that wait: the armed device never
 * steps the machine, so the handler's LED command never runs and its text
 * never goes out.
 */
START_CASE(test_button_handler_armed, CONFIG_TEST_START_BUTTON_HANDLER_ARMED)
{
	size_t count;

	disk_prepare_volume(true, image_button_statement, sizeof(image_button_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	count = host_submit_count();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	check_presented_again(TEST_VID, TEST_PID, false);
	(void)press();
	check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	for (int i = 0; i < 2; i++) {
		check_presented_again(TEST_VID, TEST_PID, false);
		check_removed_after(host_connect_ms(), CONFIG_PNP_START_ENUM_TIMEOUT_MS);
	}

	/* The default keyboard's removal, two presentations again, and the arming's removal. */
	(void)check_no_host(4U);
	zassert_equal(push_read(), 1U, "the press did not count");
	zassert_false(start_led_commanded(), "the handler ran");
	zassert_equal(host_submit_count(), count, "a report was submitted after the statement");
	reporter_stack_print();
}

/*
 * The default action between two steps of a run of instructions without a
 * wait: the look before the next step requests it, and the run loop arms the
 * device at once.
 */
START_CASE(test_button_arm_steps, CONFIG_TEST_START_BUTTON_ARM_STEPS)
{
	const struct host_report *reports;
	int64_t pressed;
	int64_t removed;

	disk_prepare_volume(true, image_button_steps, sizeof(image_button_steps));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	k_sleep(K_TIMEOUT_ABS_MS(reports[ARRAY_SIZE(reports_a) - 1U].ms + 200));
	check_running();

	pressed = press();
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	reporter_stack_print();
}

/* The default action inside a delay: the rest of the payload never runs. */
START_CASE(test_button_arm_delay, CONFIG_TEST_START_BUTTON_ARM_DELAY)
{
	const struct host_report *reports;
	int64_t pressed;
	int64_t removed;
	size_t count;

	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	count = host_submit_count();

	pressed = press_at(reports[ARRAY_SIZE(reports_a) - 1U].ms + 100);
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	zassert_equal(host_submit_count(), count, "b was submitted");
	reporter_stack_print();
}

/*
 * The default action inside the wait for the host of a statement: the wait
 * is abandoned, and the payload's next instruction, an LED command, never
 * runs.
 */
START_CASE(test_button_arm_statement, CONFIG_TEST_START_BUTTON_ARM_STATEMENT)
{
	int64_t pressed;
	int64_t removed;

	disk_prepare_volume(true, image_statement_red, sizeof(image_statement_red));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the default keyboard did not leave");
	check_presented_again(TEST_VID, TEST_PID, false);

	pressed = press();
	/* The default keyboard's removal and the arming's. */
	removed = check_button_armed(PNP_START_ERROR_NONE, 2U);
	check_armed_at_once(pressed, removed);
	zassert_false(start_led_commanded(), "the LED command after the statement ran");
	reporter_stack_print();
}

/* The default action after the payload's end. */
START_CASE(test_button_arm_complete, CONFIG_TEST_START_BUTTON_ARM_COMPLETE)
{
	int64_t pressed;
	int64_t removed;
	int64_t end;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	pressed = press_at(end + 100);
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	reporter_stack_print();
}

/*
 * The default action after a fault ended the payload, with a handler defined:
 * the handler is passed over, and the device arms with the fault's error.
 */
START_CASE(test_button_arm_fault, CONFIG_TEST_START_BUTTON_ARM_FAULT)
{
	int64_t pressed;
	int64_t removed;
	int64_t end;
	size_t count;

	disk_prepare_volume(true, image_button_fault, sizeof(image_button_fault));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_INVALID, STATE_WAIT_MS);
	count = host_submit_count();

	pressed = press_at(end + 100);
	removed = check_button_armed(PNP_START_ERROR_INVALID, 1U);
	check_armed_at_once(pressed, removed);
	zassert_equal(host_submit_count(), count, "the handler submitted a report");
	reporter_stack_print();
}

/*
 * The default action under ATTACKMODE OFF: with no set presented, arming
 * lends the card at once, the detach time having passed since the keyboard
 * left, and then presents the drive alone.
 */
START_CASE(test_button_arm_off, CONFIG_TEST_START_BUTTON_ARM_OFF)
{
	struct host_call lend;
	int64_t removed;
	int64_t pressed;

	disk_prepare_volume(true, image_button_off, sizeof(image_button_off));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	removed = host_removed_ms();

	/* Inside the delay under OFF. */
	pressed = press_at(removed + 500);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	host_attach(&desc);
	check_desc_default();
	/* The keyboard's removal at OFF; arming removed nothing. */
	check_disconnects(0U, 1U);
	zassert_true(lend_latest(&lend), "no lend");
	check_lend_first(&lend, removed);
	TC_PRINT("the keyboard left at %lld ms, pressed at %lld ms, lent at %lld ms\n", removed,
		 pressed, lend.called_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_between_inclusive(lend.called_ms - pressed, 0, LATE_MS,
				  "lent %lld ms after the press", lend.called_ms - pressed);
	check_armed_idle(host_connect_ms());
	check_medium();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
	reporter_stack_print();
}

/*
 * The default action while the card worker's lend runs: the device presents
 * the drive alone with the default identity already, so arming keeps it on
 * the bus with no new enumeration, and takes the lend's result up when the
 * lend ends. No lend follows it.
 */
START_CASE(test_button_arm_lend, CONFIG_TEST_START_BUTTON_ARM_LEND)
{
	struct host_call present;
	struct host_call lend;
	int64_t pressed;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, LONG_LEND_MS);
	flow_start_kept();

	check_identity_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	zassert_false(present.lent, "the drive was lent at the presentation");
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);

	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 0U, "the lend returned too early");
	pressed = press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	lend_wait(1U, LONG_LEND_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true(lend.returned_ms > pressed, "the lend returned before the press");
	check_medium();
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the card was lent again");
	zassert_equal(host_calls(HOST_CALL_PRESENT, NULL, 0U), 1U, "the drive was presented again");
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "the drive left the bus");
	check_disconnects(0U, 0U);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 1U);
	reporter_stack_print();
}

/*
 * Presses of an armed device: each wakes the runner once, whose look drops it
 * unread, and nothing changes. The waits sleep as without a press.
 */
START_CASE(test_button_arming, CONFIG_TEST_START_BUTTON_ARMING)
{
	struct host_call lend;
	int64_t quiet;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_cause(PNP_START_CAUSE_OTHER);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	disk_open_gate();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	quiet = k_uptime_get();
	(void)press_at(quiet + 300);
	(void)press_at(quiet + 300 + COOLDOWN_MS + 100);
	k_sleep(K_TIMEOUT_ABS_MS(quiet + SLEEP_WATCH_MS));
	check_looks_sleep(quiet, k_uptime_get(), 2U, 0U);
	zassert_equal(push_read(), 0U, "a press counted");
	zassert_equal(host_calls(HOST_CALL_PRESENT, NULL, 0U), 1U, "the drive was presented again");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the card was lent again");
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 0U);
	reporter_stack_print();
}

/*
 * A press during the report that resets the keyboard at a fault, with a host
 * that does not take that report: the look inside the report requests the
 * default action, the report is dropped, and the early end is decided first,
 * so the device arms with the fault's error latched, as it does for the same
 * press after the early end.
 */
START_CASE(test_button_reset_report, CONFIG_TEST_START_BUTTON_RESET_REPORT)
{
	int64_t pressed;
	int64_t removed;

	disk_prepare_volume(true, image_unsupported, sizeof(image_unsupported));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_unsupported, ARRAY_SIZE(reports_unsupported) - 1U);
	zassert_true(WAIT_FOR(host_submit_count() == ARRAY_SIZE(reports_unsupported), USEC_PER_SEC,
			      k_msleep(1)),
		     "the machine's report was not submitted");
	check_running();

	pressed = press();
	removed = check_button_armed(PNP_START_ERROR_INVALID, 1U);
	check_armed_at_once(pressed, removed);
	reporter_stack_print();
}

/*
 * A refusal without end, on the keyboard alone: no drive and no lock keys of
 * the host, so that no event of another kind ends a pause. The keyboard
 * refuses b's key-down, which follows the delay, and every submit after it,
 * for longer than three enumeration time-outs, until the button's default
 * action requests an end. Nothing arrives. Every refused call carries b's
 * key-down: the flow went on to no later report. The tries come at most once
 * a tick over the standstill, and a few more where an event ended a pause
 * early. At the press the payload still runs with nothing latched, and the
 * last try lies within one pause and LATE_MS before it: the flow had not given
 * up. The press arms the device at once, and no call comes after the set left
 * the bus.
 */
START_CASE(test_refused_forever, CONFIG_TEST_START_REFUSED_FOREVER)
{
	static const int refusals[] = {0, 0, -EIO};
	static struct host_report tries[HOST_REFUSED_MAX];
	const int64_t pause = MAX(REFUSED_PAUSE_MS, (int64_t)k_ticks_to_ms_ceil32(1U));
	uint64_t ticks;
	int64_t pressed;
	int64_t removed;
	int64_t last;
	size_t count;
	size_t n;

	host_refuse_submits(refusals, ARRAY_SIZE(refusals));
	host_refuse_repeat();
	disk_prepare_volume(true, image_delay, sizeof(image_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	count = host_submit_count();
	zassert_true(WAIT_FOR(host_refused(NULL, 0U) > 0U, (DELAY_MS + 1000) * USEC_PER_MSEC,
			      k_msleep(1)),
		     "b's key-down was not refused");

	/* The host polls through the standstill. */
	zassert_equal(host_poll(ARRAY_SIZE(reports_a) + 1U, k_uptime_get() + PAST_TIMEOUTS_MS),
		      -ETIMEDOUT, "a report arrived");
	check_running();
	pressed = press();
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);

	n = host_refused(tries, ARRAY_SIZE(tries));
	zassert_true(n <= ARRAY_SIZE(tries), "%zu tries: the record does not hold them all", n);
	for (size_t i = 0U; i < n; i++) {
		zassert_mem_equal(tries[i].data, reports_b[0], REPORT_SIZE,
				  "try %zu carries another report", i);
	}

	last = tries[n - 1U].ms;
	ticks = k_ms_to_ticks_ceil64(last - tries[0].ms);
	TC_PRINT("%zu tries from %lld ms to %lld ms, %llu ticks, pressed at %lld ms\n", n,
		 tries[0].ms, last, ticks, pressed);
	zassert_true(n <= (ticks + 1U + REFUSED_EARLY_MAX), "%zu tries in %llu ticks", n, ticks);
	zassert_true((pressed - last) < (pause + LATE_MS),
		     "the last try came %lld ms before the press", pressed - last);
	zassert_true(last <= removed, "a try came %lld ms after the set left the bus",
		     last - removed);
	zassert_equal(host_submit_count(), count, "%zu reports submitted", host_submit_count());
}

/*
 * The drive alone with the default identity, which the card worker lent
 * before its presentation, and a hide that the payload makes while the host
 * has the bus suspended: the hide waits, and the payload ends with it pending
 * under the lent drive. Returns the uptime at which the test found the end.
 */
static int64_t button_lent_hide_start(void)
{
	int64_t end;

	disk_prepare_volume(true, image_button_lent_hide, sizeof(image_button_lent_hide));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_suspend();

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "the file was removed");
	check_file(image_button_lent_hide, sizeof(image_button_lent_hide));

	return end;
}

/*
 * Arming by a press with that hide pending, once the host has resumed the
 * bus: the same drive enters again, and its leave removes the file between
 * the withdraw and the removal. The drive comes back, lent again.
 */
START_CASE(test_button_write_lent, CONFIG_TEST_START_BUTTON_WRITE_LENT)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	int64_t resumed;
	int64_t pressed;

	(void)button_lent_hide_start();
	resumed = k_uptime_get();
	host_resume();
	/* No look writes under the lent drive. */
	k_sleep(K_TIMEOUT_ABS_MS(resumed + DRIVE_LOOK_MS + LATE_MS));
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "a look removed the file");

	pressed = press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("pressed at %lld ms\n", pressed);
	zassert_between_inclusive(quiet.called_ms - pressed, 0, LATE_MS,
				  "the pause began %lld ms late", quiet.called_ms - pressed);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the file was not removed between the withdraw and the removal");

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	check_no_file();
	check_marked();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
	reporter_stack_print();
}

/*
 * The same with the bus suspended at the press: arming drops the hide, and
 * the host keeps the drive, lent, with the file in place, also after the
 * resume.
 */
START_CASE(test_button_write_suspended, CONFIG_TEST_START_BUTTON_WRITE_SUSPENDED)
{
	int64_t resumed;
	int64_t pressed;
	int64_t end;

	end = button_lent_hide_start();
	pressed = press_at(end + 100);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_equal(host_wait_removed(K_TIMEOUT_ABS_MS(pressed + QUIET_MS)), -EAGAIN,
		      "the drive left the bus");
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_equal(host_calls(HOST_CALL_WITHDRAW, NULL, 0U), 0U, "the drive was withdrawn");
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");

	resumed = k_uptime_get();
	host_resume();
	k_sleep(K_TIMEOUT_ABS_MS(resumed + DRIVE_LOOK_MS + LATE_MS));
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "the file was removed");
	zassert_equal(disk_writes(), 0U, "%u writes", disk_writes());
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the card was lent again");
	check_file(image_button_lent_hide, sizeof(image_button_lent_hide));
	host_drive_lun(&lun);
	check_medium();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 1U);
	reporter_stack_print();
}

/*
 * Four presses recorded before one look, while the flow's thread is held, all
 * kept by the record: the look takes them in order, each against the cooldown
 * of the last press that counted. The first counts. The second comes inside
 * its cooldown and does not count. The third comes past it, inside the
 * cooldown that the second would start, and counts: the cooldown runs from the
 * press that counted. The fourth comes inside the cooldown of the third and
 * does not count. The handler runs once, as the machine drops a request while
 * one waits. A press right after the handler's run, inside the cooldown of the
 * third, has no effect. A later press, past the cooldown of the third and
 * inside the one that the fourth would start, runs the handler again: it does
 * so only if the look dropped the fourth.
 */
START_CASE(test_button_presses, CONFIG_TEST_START_BUTTON_PRESSES)
{
	const struct host_report *reports;
	int64_t pressed[4];
	int64_t released;
	int64_t resumed;
	int64_t later;

	disk_prepare_volume(true, image_button_presses, sizeof(image_button_presses));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	/* Inside the delay. */
	k_sleep(K_TIMEOUT_ABS_MS(released + 100));
	k_thread_suspend(&flow_thread);
	pressed[0] = press_at(released + 200);
	pressed[1] = press_at(pressed[0] + 600);
	zassert_true(pressed[1] < (pressed[0] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the first press", pressed[1] - pressed[0]);
	pressed[2] = press_at(pressed[0] + COOLDOWN_MS + 100);
	zassert_true(pressed[2] < (pressed[1] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the second press", pressed[2] - pressed[1]);
	pressed[3] = press_at(pressed[2] + (COOLDOWN_MS / 2));
	zassert_true(pressed[3] < (pressed[2] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the third press", pressed[3] - pressed[2]);
	zassert_equal(start_button_dropped(), 0U, "%u presses dropped", start_button_dropped());
	k_sleep(K_TIMEOUT_ABS_MS(pressed[3] + 50));
	resumed = k_uptime_get();
	k_thread_resume(&flow_thread);
	check_handler_typed(resumed);

	later = press();
	TC_PRINT("pressed at %lld, %lld, %lld, %lld and %lld ms, the flow held until %lld ms\n",
		 pressed[0], pressed[1], pressed[2], pressed[3], later, resumed);
	zassert_true(later < (pressed[2] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the third press", later - pressed[2]);
	host_clear_reports();
	check_no_more_reports(0U);

	/* Halfway between the end of the third press's cooldown and the end of the fourth's. */
	later = press_at(((pressed[2] + pressed[3]) / 2) + COOLDOWN_MS);
	zassert_true(later < (pressed[3] + COOLDOWN_MS - LATE_MS),
		     "pressed %lld ms after the fourth press", later - pressed[3]);
	check_handler_typed(later);

	check_typed(reports_c, ARRAY_SIZE(reports_c));
	(void)check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * A press that finds the record of the presses full, while the flow's thread
 * is held: it is dropped and counted, and the count holds after the look. The
 * four presses recorded are taken in order, and the first counts.
 */
START_CASE(test_button_full, CONFIG_TEST_START_BUTTON_FULL)
{
	const struct host_report *reports;

	disk_prepare_volume(true, image_button_full, sizeof(image_button_full));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);

	/* Inside the delay. */
	k_sleep(K_TIMEOUT_ABS_MS(reports[ARRAY_SIZE(reports_a) - 1U].ms + 100));
	k_thread_suspend(&flow_thread);
	for (size_t i = 0U; i < PRESS_RECORD; i++) {
		(void)press();
	}

	zassert_equal(start_button_dropped(), 0U, "%u presses dropped", start_button_dropped());
	(void)press();
	zassert_equal(start_button_dropped(), 1U, "%u presses dropped", start_button_dropped());
	zassert_equal(push_read(), 0U, "a press counted while the flow's thread was held");
	k_thread_resume(&flow_thread);
	k_msleep(LATE_MS);
	zassert_equal(start_button_dropped(), 1U, "%u presses dropped", start_button_dropped());
	zassert_equal(push_read(), 1U, "no press counted");
	check_running();

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	(void)check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * The host's lock keys and the payload's waits. The host reports its lock
 * keys with SET_REPORT, whose listener has run when the request ends, or
 * with an output report. The key that the payload types after a wait tells
 * that the wait ended, and when: within LATE_MS of the event. A wait that
 * does not end leaves the payload silent for QUIET_MS. An event meant to end
 * a wait comes after that silence, in the wait: a wait takes no event that
 * came before it began.
 */

/* The variables of the lock keys: their state, their saved state, and the reply. */
#define ID_LOCKS 0x4290U
#define ID_REPLY 0x4296U

/* The usage of a letter key. */
#define KEY(c) ((uint8_t)(0x04 + ((c) - 'a')))

/* The lock keys in a report, in the order of their variables. */
static const uint8_t lock_bits[] = {
	HID_KBD_LED_CAPS_LOCK,
	HID_KBD_LED_NUM_LOCK,
	HID_KBD_LED_SCROLL_LOCK,
};

#define LOCKS_ALL (HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK | HID_KBD_LED_SCROLL_LOCK)

/* The seven variables as the port answers them now: bit n is the variable ID_LOCKS + n. */
static uint8_t locks_now(void)
{
	uint8_t bits = 0U;

	for (uint16_t id = ID_LOCKS; id <= ID_REPLY; id++) {
		uint16_t value = UINT16_MAX;

		zassert_true(start_port.reserved_get(NULL, id, &value),
			     "the port does not answer 0x%04x", id);
		zassert_true(value <= 1U, "0x%04x reads %u", id, value);
		bits |= (uint8_t)(value << (id - ID_LOCKS));
	}

	return bits;
}

/*
 * The variables read @p present and @p saved, each given as the lock keys of
 * a report, and @p replied, within LATE_MS: the listener of an output report
 * runs once the host's transfer has ended.
 */
static void check_locks(uint8_t present, uint8_t saved, bool replied)
{
	uint8_t expected = replied ? (uint8_t)BIT(ID_REPLY - ID_LOCKS) : 0U;

	for (size_t i = 0U; i < ARRAY_SIZE(lock_bits); i++) {
		if ((present & lock_bits[i]) != 0U) {
			expected |= (uint8_t)BIT(i);
		}

		if ((saved & lock_bits[i]) != 0U) {
			expected |= (uint8_t)BIT(i + ARRAY_SIZE(lock_bits));
		}
	}

	(void)WAIT_FOR(locks_now() == expected, LATE_MS * USEC_PER_MSEC, k_msleep(1));
	zassert_equal(locks_now(), expected, "the lock variables read 0x%02x, not 0x%02x",
		      locks_now(), expected);
}

/* No wait ends: the payload types nothing for QUIET_MS. */
static void check_still_waits(void)
{
	host_clear_reports();
	check_no_more_reports(0U);
}

/*
 * The wait ended at the event at @p event_ms: the payload typed @p expected
 * next, and submitted its first report within LATE_MS of the event.
 */
static void check_went_on(const uint8_t (*expected)[REPORT_SIZE], size_t count, int64_t event_ms)
{
	int64_t submitted;

	check_typed(expected, count);
	submitted = host_first_submit_ms(event_ms);
	TC_PRINT("the event at %lld ms, the next report submitted at %lld ms\n", event_ms,
		 submitted);
	zassert_between_inclusive(submitted - event_ms, 0, LATE_MS,
				  "the next report submitted %lld ms after the event",
				  submitted - event_ms);
}

/* As check_went_on(), for the one key of @p usage. */
static void check_went_on_key(uint8_t usage, int64_t event_ms)
{
	const uint8_t expected[][REPORT_SIZE] = {{0x00, 0x00, usage}, {0x00}};

	check_went_on(expected, ARRAY_SIZE(expected), event_ms);
}

/* The payload typed the one key of @p usage. */
static void check_key(uint8_t usage)
{
	const uint8_t expected[][REPORT_SIZE] = {{0x00, 0x00, usage}, {0x00}};

	check_typed(expected, ARRAY_SIZE(expected));
}

/* The keyboard with the ids of the test, presented once the set before has left the bus. */
static void check_test_keyboard(void)
{
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	host_attach(&desc);
	check_desc(TEST_VID, TEST_PID, DEFAULT_NAME, DEFAULT_NAME, DEFAULT_SERIAL);
	host_configure();
}

/*
 * Three presentations: the default keyboard, the keyboard with the ids of the
 * test, and the default keyboard again. The host's first report to each set
 * has one lock key on, and is no change: the payload's wait for a change of
 * that key goes on. The variables read three locks off from each presentation
 * until that report, and that key on after it; only the first report since
 * the start fills the saved state, and the reply stays 1. The key going off
 * ends the wait.
 */
START_CASE(test_lock_first, CONFIG_TEST_START_LOCK_FIRST)
{
	static const uint8_t firsts[] = {
		HID_KBD_LED_NUM_LOCK,
		HID_KBD_LED_CAPS_LOCK,
		HID_KBD_LED_SCROLL_LOCK,
	};
	int64_t at;

	disk_prepare_volume(true, image_lock_first, sizeof(image_lock_first));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	for (size_t i = 0U; i < ARRAY_SIZE(firsts); i++) {
		if (i == 1U) {
			check_test_keyboard();
		} else if (i == 2U) {
			zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
			host_attach(&desc);
			check_desc_default();
			host_configure();
		} else {
			/* The default keyboard of the start. */
		}

		check_typed(reports_a, ARRAY_SIZE(reports_a));
		check_locks(0U, (i == 0U) ? 0U : HID_KBD_LED_NUM_LOCK, i > 0U);
		host_set_leds(firsts[i]);
		check_locks(firsts[i], HID_KBD_LED_NUM_LOCK, true);
		check_still_waits();
		at = k_uptime_get();
		host_set_leds(0U);
		check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
		check_locks(0U, HID_KBD_LED_NUM_LOCK, true);
	}

	check_complete(0U, 2U);
}

/*
 * The nine waits for a lock key, in turn, from a first report with all three
 * on. Before the report that ends each wait, changes of the other lock keys,
 * and for a wait for Caps or Scroll Lock "on" the key going off, end nothing.
 */
START_CASE(test_lock_waits, CONFIG_TEST_START_LOCK_WAITS)
{
	static const struct {
		/* The reports that end nothing, then the one that ends the wait. */
		uint8_t before[3];
		size_t count;
		uint8_t ending;
	} steps[] = {
		/* Caps Lock on, off, either way. */
		{{0x05, 0x04, 0x00}, 3U, 0x02},
		{{0x03, 0x07}, 2U, 0x05},
		{{0x04, 0x00}, 2U, 0x02},
		/* Num Lock. */
		{{0x00, 0x04}, 2U, 0x05},
		{{0x07, 0x03}, 2U, 0x02},
		{{0x06, 0x04}, 2U, 0x05},
		/* Scroll Lock. */
		{{0x01, 0x03, 0x02}, 3U, 0x06},
		{{0x07, 0x05}, 2U, 0x01},
		{{0x03, 0x02}, 2U, 0x06},
	};
	int64_t at;

	disk_prepare_volume(true, image_lock_waits, sizeof(image_lock_waits));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(LOCKS_ALL);
	for (size_t i = 0U; i < ARRAY_SIZE(steps); i++) {
		for (size_t j = 0U; j < steps[i].count; j++) {
			host_set_leds(steps[i].before[j]);
		}

		check_still_waits();
		at = k_uptime_get();
		host_set_leds(steps[i].ending);
		check_went_on_key((uint8_t)(KEY('c') + i), at);
	}

	check_complete(0U, 0U);
}

/*
 * The first report as an output report on the interrupt OUT endpoint, then a
 * change by SET_REPORT and a change by an output report: each change ends a
 * wait, and the first report does not.
 */
START_CASE(test_lock_ways, CONFIG_TEST_START_LOCK_WAYS)
{
	int64_t at;

	disk_prepare_volume(true, image_lock_ways, sizeof(image_lock_ways));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_send_leds(HID_KBD_LED_CAPS_LOCK);
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	check_still_waits();

	at = k_uptime_get();
	host_set_leds(0U);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	check_locks(0U, HID_KBD_LED_CAPS_LOCK, true);
	check_still_waits();

	at = k_uptime_get();
	host_send_leds(HID_KBD_LED_CAPS_LOCK);
	check_went_on(reports_c, ARRAY_SIZE(reports_c), at);
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	check_complete(0U, 0U);
}

/*
 * Reports that change no lock key: the same report again, and a report whose
 * bits 3 to 7 alone differ. Neither ends a wait, and the variables read the
 * three lock keys alone.
 */
START_CASE(test_lock_no_change, CONFIG_TEST_START_LOCK_NO_CHANGE)
{
	const uint8_t others = 0xf8;
	int64_t at;

	disk_prepare_volume(true, image_lock_no_change, sizeof(image_lock_no_change));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(others | HID_KBD_LED_CAPS_LOCK);
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	host_set_leds(others | HID_KBD_LED_CAPS_LOCK);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	check_still_waits();

	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	host_set_leds(others | HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	check_locks(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	check_still_waits();

	at = k_uptime_get();
	host_set_leds(LOCKS_ALL);
	check_went_on(reports_c, ARRAY_SIZE(reports_c), at);
	check_complete(0U, 0U);
}

/*
 * Caps Lock on and off again while the flow's thread is held: the look after
 * the thread is let go delivers both changes, and the one into "on" ends the
 * wait, although the key is off by then.
 */
START_CASE(test_lock_two_changes, CONFIG_TEST_START_LOCK_TWO_CHANGES)
{
	int64_t resumed;

	disk_prepare_volume(true, image_lock_caps_on, sizeof(image_lock_caps_on));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	check_locks(0U, 0U, true);
	check_still_waits();

	k_thread_suspend(&flow_thread);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	host_set_leds(0U);
	check_locks(0U, 0U, true);
	k_msleep(LATE_MS);
	zassert_equal(host_submit_count(), ARRAY_SIZE(reports_a),
		      "a report while the thread was held");
	resumed = k_uptime_get();
	k_thread_resume(&flow_thread);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), resumed);
	check_complete(0U, 0U);
}

/* One report turns Caps Lock and Num Lock on: the wait of @p image for either ends. */
static void check_both_on(const uint8_t *image, size_t size)
{
	int64_t at;

	disk_prepare_volume(true, image, size);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	check_complete(0U, 0U);
}

/* The report that turns two lock keys on ends a wait for Caps Lock on. */
START_CASE(test_lock_both_caps, CONFIG_TEST_START_LOCK_BOTH_CAPS)
{
	check_both_on(image_lock_caps_on, sizeof(image_lock_caps_on));
}

/* The same report ends a wait for Num Lock on. */
START_CASE(test_lock_both_num, CONFIG_TEST_START_LOCK_BOTH_NUM)
{
	check_both_on(image_lock_num_on, sizeof(image_lock_num_on));
}

/*
 * Caps Lock turns on inside the delay before the wait for it: the change is
 * dropped, and the wait goes on. Caps Lock going off does not end it either;
 * going on again does.
 */
START_CASE(test_lock_before_wait, CONFIG_TEST_START_LOCK_BEFORE_WAIT)
{
	const struct host_report *reports;
	int64_t released;
	int64_t at;

	disk_prepare_volume(true, image_lock_before_wait, sizeof(image_lock_before_wait));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	zassert_true(k_uptime_get() < (released + DELAY_MS - HOST_LAG_MS),
		     "the change came after the delay");

	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + LATE_MS));
	check_still_waits();
	host_set_leds(0U);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	check_complete(0U, 0U);
}

/*
 * A bus reset and a new configuration while the payload waits: the set stays
 * presented, so the variables keep the lock keys, and the same state reported
 * again is no change. Caps Lock going off ends the wait.
 */
START_CASE(test_lock_bus_reset, CONFIG_TEST_START_LOCK_BUS_RESET)
{
	int64_t at;

	disk_prepare_volume(true, image_lock_caps_change, sizeof(image_lock_caps_change));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);

	host_enumerate(&desc);
	host_configure();
	check_locks(HID_KBD_LED_CAPS_LOCK, HID_KBD_LED_CAPS_LOCK, true);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(0U);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	check_complete(0U, 0U);
}

/*
 * A press runs the handler out of the wait for Caps Lock on, and Caps Lock
 * turns on inside the handler's delay: the wait is over, so the payload goes
 * on with its next key at once after the handler's last one.
 */
START_CASE(test_lock_handler, CONFIG_TEST_START_LOCK_HANDLER)
{
	const struct host_report *reports;
	int64_t released;
	int64_t closed;
	int64_t pressed;

	disk_prepare_volume(true, image_lock_handler, sizeof(image_lock_handler));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	check_still_waits();
	pressed = press();
	check_handler_typed(pressed);
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_b) - 1U].ms;
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	zassert_true(k_uptime_get() < (released + DELAY_MS - HOST_LAG_MS),
		     "the change came after the handler's delay");

	check_typed(reports_c, ARRAY_SIZE(reports_c));
	(void)host_reports(&reports);
	closed = reports[ARRAY_SIZE(reports_c) - 1U].ms;
	check_went_on(reports_a, ARRAY_SIZE(reports_a), closed);
	check_complete(0U, 0U);
}

/*
 * The saved state. The first report since the start fills it, a later report
 * does not; the payload's save copies the state; a new presentation and the
 * first report to it leave it as it is.
 */
START_CASE(test_lock_saved, CONFIG_TEST_START_LOCK_SAVED)
{
	const uint8_t num_scroll = HID_KBD_LED_NUM_LOCK | HID_KBD_LED_SCROLL_LOCK;
	int64_t at;

	disk_prepare_volume(true, image_lock_saved, sizeof(image_lock_saved));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(HID_KBD_LED_NUM_LOCK);
	check_locks(HID_KBD_LED_NUM_LOCK, HID_KBD_LED_NUM_LOCK, true);
	host_set_leds(num_scroll);
	check_locks(num_scroll, HID_KBD_LED_NUM_LOCK, true);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(LOCKS_ALL);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	check_locks(LOCKS_ALL, LOCKS_ALL, true);

	check_test_keyboard();
	check_key(KEY('d'));
	check_locks(0U, LOCKS_ALL, true);
	host_set_leds(HID_KBD_LED_SCROLL_LOCK);
	check_locks(HID_KBD_LED_SCROLL_LOCK, LOCKS_ALL, true);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(0U);
	check_went_on_key(KEY('e'), at);
	check_complete(0U, 1U);
}

/*
 * A save before the host's first report saves three locks off, and that
 * report then leaves the saved state as it is. The restore strikes the key
 * of each lock key that is on, then b.
 */
START_CASE(test_lock_save_zeros, CONFIG_TEST_START_LOCK_SAVE_ZEROS)
{
	int64_t at;

	disk_prepare_volume(true, image_lock_save_zeros, sizeof(image_lock_save_zeros));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_locks(0U, 0U, false);
	host_set_leds(LOCKS_ALL);
	check_locks(LOCKS_ALL, 0U, true);
	check_still_waits();
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_NUM_LOCK | HID_KBD_LED_SCROLL_LOCK);
	check_went_on(reports_num_scroll_b, ARRAY_SIZE(reports_num_scroll_b), at);
	check_complete(0U, 0U);
}

/*
 * The save copies Caps Lock and Num Lock on; inside the delay after it Num
 * Lock goes off and Scroll Lock on. The restore strikes the keys of Num Lock
 * and of Scroll Lock, which differ from the saved state, and not that of Caps
 * Lock, which does not.
 */
START_CASE(test_lock_restore, CONFIG_TEST_START_LOCK_RESTORE)
{
	const uint8_t caps_num = HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK;
	int64_t at;

	disk_prepare_volume(true, image_lock_restore, sizeof(image_lock_restore));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(HID_KBD_LED_NUM_LOCK);
	check_locks(HID_KBD_LED_NUM_LOCK, HID_KBD_LED_NUM_LOCK, true);
	at = k_uptime_get();
	host_set_leds(caps_num);
	check_locks(caps_num, caps_num, true);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_SCROLL_LOCK);
	zassert_true(k_uptime_get() < (at + DELAY_MS - HOST_LAG_MS),
		     "the change came after the delay");
	check_typed(reports_num_scroll_b, ARRAY_SIZE(reports_num_scroll_b));
	check_complete(0U, 0U);
}

/*
 * A wait for Caps Lock under the drive alone, where no report of the host can
 * come: the payload stays RUNNING. A press arms the device, and the drive,
 * which arming presents as well, stays on the bus.
 */
START_CASE(test_lock_no_keyboard, CONFIG_TEST_START_LOCK_NO_KEYBOARD)
{
	int64_t configured;

	disk_prepare_volume(true, image_lock_no_keyboard, sizeof(image_lock_no_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	configured = k_uptime_get();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_drive_lun(&lun);
	check_medium();

	k_sleep(K_TIMEOUT_ABS_MS(configured + SLEEP_WATCH_MS));
	check_running();
	(void)press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 0U, "the drive left the bus");
	zassert_equal(host_calls(HOST_CALL_PRESENT, NULL, 0U), 1U, "the drive was presented again");
	check_medium();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 1U);
	reporter_stack_print();
}

/*
 * A press inside the delay before the wait for the button runs the handler,
 * and the wait does not take it. The next press that counts ends the wait,
 * and the handler does not run for it.
 */
START_CASE(test_wait_button_before, CONFIG_TEST_START_WAIT_BUTTON_BEFORE)
{
	const struct host_report *reports;
	int64_t pressed[2];
	int64_t released;

	disk_prepare_volume(true, image_wait_button_before, sizeof(image_wait_button_before));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	pressed[0] = press_at(released + 100);
	check_handler_typed(pressed[0]);

	/* The rest of the delay, which the handler interrupted, then the wait. */
	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + (2 * LATE_MS)));
	check_still_waits();
	pressed[1] = press_at(pressed[0] + COOLDOWN_MS + 100);
	check_went_on(reports_c, ARRAY_SIZE(reports_c), pressed[1]);
	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * Two waits for the button, with no handler defined: a press that counts ends
 * the first and arms nothing; a press inside the cooldown does not end the
 * second, and the next press past the cooldown does.
 */
START_CASE(test_wait_button_cooldown, CONFIG_TEST_START_WAIT_BUTTON_COOLDOWN)
{
	int64_t pressed[3];

	disk_prepare_volume(true, image_wait_button_twice, sizeof(image_wait_button_twice));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_still_waits();
	pressed[0] = press();
	check_went_on(reports_b, ARRAY_SIZE(reports_b), pressed[0]);
	check_running();

	pressed[1] = press_at(pressed[0] + 400);
	check_still_waits();
	pressed[2] = press_at(pressed[0] + COOLDOWN_MS + 100);
	zassert_true(pressed[2] < (pressed[1] + COOLDOWN_MS), "pressed %lld ms after the second",
		     pressed[2] - pressed[1]);
	check_went_on(reports_c, ARRAY_SIZE(reports_c), pressed[2]);
	check_complete(0U, 0U);
	reporter_stack_print();
}

/* The button disabled by the payload: a press that counts still ends the wait for it. */
START_CASE(test_wait_button_disabled, CONFIG_TEST_START_WAIT_BUTTON_DISABLED)
{
	int64_t pressed;

	disk_prepare_volume(true, image_wait_button_disabled, sizeof(image_wait_button_disabled));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_still_waits();
	pressed = press();
	check_went_on(reports_b, ARRAY_SIZE(reports_b), pressed);
	zassert_equal(push_read(), 1U, "the press did not set the press variable");
	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * A handler that waits for the button, after the payload's end: a press runs
 * the handler, which types b and waits, RUNNING; the next press that counts
 * ends that wait, so the handler types c and ends.
 */
START_CASE(test_wait_button_handler, CONFIG_TEST_START_WAIT_BUTTON_HANDLER)
{
	int64_t pressed[2];

	disk_prepare_volume(true, image_wait_button_handler, sizeof(image_wait_button_handler));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	pressed[0] = press();
	check_handler_typed(pressed[0]);
	check_running();
	check_still_waits();
	pressed[1] = press_at(pressed[0] + COOLDOWN_MS + 100);
	check_went_on(reports_c, ARRAY_SIZE(reports_c), pressed[1]);
	check_complete(0U, 0U);
	reporter_stack_print();
}

/*
 * A command of the host inside the delay before the wait for the host's
 * activity does not end the wait; the next command does.
 */
START_CASE(test_wait_storage_active, CONFIG_TEST_START_WAIT_STORAGE_ACTIVE)
{
	const struct host_report *reports;
	int64_t released;

	disk_prepare_volume(true, image_wait_active, sizeof(image_wait_active));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;
	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	zassert_true(host_drive_done_ms() < (released + DELAY_MS - HOST_LAG_MS),
		     "the command came after the delay");

	k_sleep(K_TIMEOUT_ABS_MS(released + DELAY_MS + LATE_MS));
	check_still_waits();
	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	check_went_on(reports_b, ARRAY_SIZE(reports_b), host_drive_sent_ms());
	check_complete(0U, 0U);
}

/*
 * A command of the host while the key before the wait for the end of its
 * activity waits for the host: the countdown starts again, and the wait ends
 * when it runs out, one time-out after the command.
 */
START_CASE(test_wait_storage_idle, CONFIG_TEST_START_WAIT_STORAGE_IDLE)
{
	const struct host_report *reports;
	int64_t released;
	int64_t submitted;
	int64_t sent;
	int64_t done;

	disk_prepare_volume(true, image_wait_idle, sizeof(image_wait_idle));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	zassert_true(WAIT_FOR(host_submit_count() >= 1U, 3 * USEC_PER_SEC, k_msleep(1)),
		     "a was not submitted");
	zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED, "TEST UNIT READY failed");
	sent = host_drive_sent_ms();
	done = host_drive_done_ms();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_a) - 1U].ms;

	check_typed(reports_b, ARRAY_SIZE(reports_b));
	submitted = host_first_submit_ms(released + 1);
	TC_PRINT("command from %lld to %lld ms, a up at %lld ms, b submitted at %lld ms\n", sent,
		 done, released, submitted);
	zassert_between_inclusive(submitted, sent + STORAGE_TIMEOUT_MS - HOST_LAG_MS,
				  done + STORAGE_TIMEOUT_MS + LATE_MS,
				  "b submitted %lld ms after the command", submitted - sent);
	check_complete(0U, 0U);
}

/*
 * A wait for the end of the host's activity where it is over: under the
 * keyboard alone, with no drive, and under the set of both once the countdown
 * has run out inside a delay. Each passes at once.
 */
START_CASE(test_wait_storage_at_once, CONFIG_TEST_START_WAIT_STORAGE_AT_ONCE)
{
	const struct host_report *reports;
	const int64_t delay_ms = 1500;
	int64_t released;
	int64_t submitted;

	disk_prepare_volume(true, image_wait_idle_over, sizeof(image_wait_idle_over));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_ab, ARRAY_SIZE(reports_ab));
	/* The release of a and the press of b: the flow's second report and its third. */
	released = host_submit_ms(1U);
	submitted = host_submit_ms(2U);
	TC_PRINT("a up submitted at %lld ms, b submitted at %lld ms\n", released, submitted);
	zassert_between_inclusive(submitted - released, 0, STROKE_NEXT_MS,
				  "b submitted %lld ms after a", submitted - released);

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_typed(reports_c, ARRAY_SIZE(reports_c));
	(void)host_reports(&reports);
	released = reports[ARRAY_SIZE(reports_c) - 1U].ms;
	zassert_true((host_configured_look_ms() + STORAGE_TIMEOUT_MS + LATE_MS) <
			     (released + delay_ms),
		     "the countdown runs out after the delay");

	check_key(KEY('d'));
	submitted = host_first_submit_ms(released + 1);
	TC_PRINT("c up at %lld ms, d submitted at %lld ms\n", released, submitted);
	zassert_between_inclusive(submitted - released, delay_ms - HOST_LAG_MS, delay_ms + LATE_MS,
				  "d submitted %lld ms after c", submitted - released);
	check_complete(0U, 1U);
}

/*
 * Commands of the host to an armed device: each wakes the runner at most
 * once, and the waits still sleep between them.
 */
START_CASE(test_wait_armed, CONFIG_TEST_START_WAIT_ARMED)
{
	struct host_call lend;
	size_t commands = 0U;
	int64_t quiet;

	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_cause(PNP_START_CAUSE_OTHER);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	disk_open_gate();

	zassert_ok(host_kept_result(&desc, K_SECONDS(1)), "the kept request was not answered");
	check_desc_default();
	lend_wait(1U, 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	quiet = k_uptime_get();
	while (k_uptime_get() < (quiet + SLEEP_WATCH_MS)) {
		zassert_equal(storage_test_unit_ready(), BOT_STATUS_PASSED,
			      "TEST UNIT READY failed");
		commands++;
		k_msleep(100);
	}

	check_looks_sleep(quiet, k_uptime_get(), 0U, commands);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 0U);
}

/* The letters a to z, among which a random key's draw picks. */
#define LETTERS 26U

/* The longest seed file of a case. */
#define SEED_FILE_MAX 128U

/* A seed file of 16 bytes, 0 to 15. */
static const uint8_t seed_counting[] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};

/* $_RANDOM_SEED, as the port answers it now: only after the payload's first use. */
static uint16_t seed_value_read(void)
{
	uint16_t value = 0U;

	zassert_true(start_port.reserved_get(NULL, ID_RANDOM_SEED, &value),
		     "the port does not answer the seed");

	return value;
}

/* $_RANDOM_SEED reads the first two bytes of the @p len bytes of @p seed, or its one byte. */
static void check_seed_value(const uint8_t *seed, size_t len)
{
	const uint16_t expected = (len == 1U) ? seed[0] : sys_get_le16(seed);
	const uint16_t value = seed_value_read();

	zassert_equal(value, expected, "$_RANDOM_SEED 0x%04x, not 0x%04x", value, expected);
}

/*
 * The reports of @p keys random keys: each the press of the key of a to z
 * that a draw of @p prng below 26 picks, then the empty report.
 */
static void draw_reports(struct pnp_prng *prng, uint8_t (*reports)[REPORT_SIZE], size_t keys)
{
	memset(reports, 0, keys * 2U * REPORT_SIZE);
	for (size_t i = 0U; i < keys; i++) {
		reports[2U * i][2] = (uint8_t)(HID_KEY_A + pnp_prng_below(prng, LETTERS));
	}
}

/*
 * The payload typed @p keys random keys, those that a generator of the case,
 * seeded with the @p len bytes of @p seed, picks: its draws came from that
 * seed.
 */
static void check_draws(const uint8_t *seed, size_t len, size_t keys)
{
	uint8_t expected[2U * DRAW_KEYS][REPORT_SIZE];
	struct pnp_prng prng;

	zassert_true(keys <= DRAW_KEYS, "%zu keys", keys);
	pnp_prng_seed(&prng, seed, len);
	draw_reports(&prng, expected, keys);
	check_typed(expected, 2U * keys);
}

/* The entropy source was asked @p calls times. */
static void check_source_calls(atomic_val_t calls)
{
	const atomic_val_t n = atomic_get(&source_calls);

	zassert_equal(n, calls, "the entropy source was asked %ld times", (long)n);
}

/* The volume holds /seed.bin with the @p len bytes of @p expected, read from the sectors. */
static void check_seed_file(const uint8_t *expected, size_t len)
{
	uint8_t file[SEED_FILE_MAX];
	size_t n = 0U;

	zassert_ok(disk_seed_read(file, sizeof(file), &n), "the volume holds no seed file");
	zassert_equal(n, len, "a seed file of %zu bytes, not %zu", n, len);
	if (len > 0U) {
		zassert_mem_equal(file, expected, len, "the seed file holds other bytes");
	}
}

/* The volume holds no /seed.bin. */
static void check_no_seed_file(void)
{
	uint8_t file[SEED_FILE_MAX];
	size_t n;

	zassert_equal(disk_seed_read(file, sizeof(file), &n), -ENOENT,
		      "the volume holds a seed file");
}

/* The start's one session: the card initialised and released once, for both files. */
static void check_one_session(void)
{
	zassert_equal(disk_inits(), 1U, "%u initialisations", disk_inits());
	zassert_equal(disk_deinits(), 1U, "%u releases", disk_deinits());
}

/* No write reached the disk. */
static void check_no_write(void)
{
	zassert_equal(disk_writes(), 0U, "%u writes", disk_writes());
}

/*
 * The read of the seed file's first byte before a first seed's write: the
 * flow's thread made it while no host had the card and the record of a card
 * write was clear, as the read writes nothing, and it returned @p status.
 */
static void check_seed_read(const struct host_call *read, enum pnp_card_status status)
{
	check_card_call(read, status);
	zassert_equal(read->file, HOST_FILE_SEED, "the read took the payload's file");
	zassert_false(read->marked, "the record of a card write was valid at the read");
}

/* The first seed's write, after the read @p read that found no seed in the file. */
static void check_seed_write(const struct host_call *read, const struct host_call *write)
{
	check_card_call(write, PNP_CARD_OK);
	zassert_equal(write->file, HOST_FILE_SEED, "the write took the payload's file");
	zassert_true(write->called_ms >= read->returned_ms, "written before the read returned");
}

/*
 * The two card calls of a hide or a restore whose seed is the file's: the
 * payload's file first, then the seed file, each returning PNP_CARD_OK.
 */
static void check_both_files(const struct host_call calls[2])
{
	check_card_call(&calls[0], PNP_CARD_OK);
	check_card_call(&calls[1], PNP_CARD_OK);
	zassert_equal(calls[0].file, HOST_FILE_PAYLOAD, "the first call took the seed file");
	zassert_equal(calls[1].file, HOST_FILE_SEED, "the second call took the payload's file");
	zassert_true(calls[1].called_ms >= calls[0].returned_ms,
		     "the seed file's call came before the payload's returned");
}

/*
 * A seed file beside the payload: the start reads both in one session, so
 * the card worker's lend for the leading ATTACKMODE STORAGE is the card's
 * second initialisation, as without a seed file, and the one that the case
 * slows. The start's session released the card once before the lend.
 */
START_CASE(test_seed_session, CONFIG_TEST_START_SEED_SESSION)
{
	struct host_call present;
	struct host_call lend;

	disk_prepare_volume(true, image_storage, sizeof(image_storage));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	disk_set_init_at(LEND_INIT, 0, SLOW_LEND_MS);
	flow_start_kept();

	check_identity_default();
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	zassert_equal(disk_inits(), 2U, "%u initialisations at the presentation", disk_inits());
	zassert_equal(disk_deinits(), 1U, "%u releases at the presentation", disk_deinits());
	host_drive_lun(&lun);

	lend_wait(1U, SLOW_LEND_MS + 1000, &lend);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_WORKER, "the flow's thread lent");
	zassert_true((lend.returned_ms - lend.called_ms) >= SLOW_LEND_MS, "the lend took %lld ms",
		     lend.returned_ms - lend.called_ms);
	check_medium();
	check_complete(0U, 0U);
	check_no_write();
	check_seed_file(seed_counting, sizeof(seed_counting));
}

/*
 * A seed file of 16 bytes: the start reads it in its one session, and the
 * payload's draws come from it, without the entropy source. They are the
 * draws that the generator's own test, tests/lib/prng, holds for this seed,
 * and $_RANDOM_SEED reads its first two bytes. Nothing is written.
 */
START_CASE(test_seed_file, CONFIG_TEST_START_SEED_FILE)
{
	/* The first eight draws below 26 from this seed. */
	static const uint8_t draws[DRAW_KEYS] = {6, 22, 17, 0, 1, 9, 9, 24};
	uint8_t expected[2U * DRAW_KEYS][REPORT_SIZE] = {0};

	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_one_session();
	for (size_t i = 0U; i < DRAW_KEYS; i++) {
		expected[2U * i][2] = (uint8_t)(HID_KEY_A + draws[i]);
	}

	check_typed(expected, ARRAY_SIZE(expected));
	check_seed_value(seed_counting, sizeof(seed_counting));
	check_source_calls(0);
	check_complete(0U, 0U);
	check_no_write();
	check_seed_file(seed_counting, sizeof(seed_counting));
}

/* A seed file longer than the 64 bytes that the start reads: those 64 are the seed. */
START_CASE(test_seed_file_long, CONFIG_TEST_START_SEED_FILE_LONG)
{
	uint8_t seed[100];

	for (size_t i = 0U; i < sizeof(seed); i++) {
		seed[i] = (uint8_t)(0xa5U + (3U * i));
	}

	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_seed_put(seed, sizeof(seed));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_one_session();
	check_draws(seed, SEED_MAX, DRAW_KEYS);
	check_seed_value(seed, sizeof(seed));
	check_source_calls(0);
	check_complete(0U, 0U);
	check_no_write();
	check_seed_file(seed, sizeof(seed));
}

/* A seed file of one byte: the seed, which $_RANDOM_SEED reads as it is. */
START_CASE(test_seed_file_byte, CONFIG_TEST_START_SEED_FILE_BYTE)
{
	static const uint8_t seed[] = {0xc3};

	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_seed_put(seed, sizeof(seed));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_one_session();
	check_draws(seed, sizeof(seed), DRAW_KEYS);
	check_seed_value(seed, sizeof(seed));
	check_source_calls(0);
	check_complete(0U, 0U);
	check_no_write();
	check_seed_file(seed, sizeof(seed));
}

/*
 * The first seed that the payload's first draw makes: the read of the seed
 * file's first byte returned @p found, so the entropy source's 16 bytes are
 * the seed, and the look before the drawn key's press writes them to the seed
 * file, with no key down. The write returns before the press reaches the
 * host.
 */
static void check_seed_made(enum pnp_card_status found)
{
	const struct host_report *reports;
	struct host_call write;
	struct host_call read;

	check_identity_default();
	check_one_session();
	check_draws(source_bytes, sizeof(source_bytes), DRAW_KEYS);
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_seed_read(&read, found);
	check_seed_write(&read, &write);
	zassert_true(write.returned_ms <= reports[0].ms,
		     "the first key reached the host before the seed's write returned");
	check_seed_value(source_bytes, sizeof(source_bytes));
	check_source_calls(1);
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/* No seed file: the payload's first draw asks the entropy source, once, and the seed is kept. */
START_CASE(test_seed_made, CONFIG_TEST_START_SEED_MADE)
{
	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_seed_made(PNP_CARD_NO_FILE);
}

/* A seed file of no byte holds no seed: the first draw makes one, which replaces the file. */
START_CASE(test_seed_file_empty, CONFIG_TEST_START_SEED_FILE_EMPTY)
{
	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_seed_put(NULL, 0U);
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_seed_made(PNP_CARD_OK);
}

/*
 * The entropy source fails at the first draw, and leaves its own bytes
 * behind: the seed comes from the clocks instead, and the look before the
 * drawn key's press writes it to the seed file. Its 16 bytes are not the
 * source's, its bytes 4 to 11 hold the uptime in ticks at the draw,
 * $_RANDOM_SEED reads its first two, and the payload's keys come from it. A
 * warning, not asserted, tells of the failure.
 */
START_CASE(test_seed_source_fails, CONFIG_TEST_START_SEED_SOURCE_FAILS)
{
	uint8_t seed[SEED_FILE_MAX];
	struct host_call write;
	struct host_call read;
	int64_t before;
	int64_t after;
	int64_t ticks;
	size_t n = 0U;

	source_fails = true;
	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_set_init(0, 0, true);
	before = k_uptime_ticks();
	flow_start_kept();

	check_identity_default();
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U) >= 1U,
			      (HOLD_OFF_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the seed was not written");
	after = k_uptime_ticks();
	zassert_ok(disk_seed_read(seed, sizeof(seed), &n), "the volume holds no seed file");
	zassert_equal(n, SEED_MADE, "a seed file of %zu bytes", n);
	zassert_true(memcmp(seed, source_bytes, SEED_MADE) != 0,
		     "the seed file holds the bytes of the failed source");
	ticks = (int64_t)sys_get_le64(&seed[4]);
	TC_PRINT("%lld ticks before the flow, %lld in the seed, %lld after its write\n", before,
		 ticks, after);
	zassert_between_inclusive(ticks, before, after, "the seed holds %lld ticks", ticks);

	check_draws(seed, SEED_MADE, DRAW_KEYS);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &write);
	check_seed_value(seed, SEED_MADE);
	check_source_calls(1);
	check_marked();
	check_complete(0U, 0U);
}

/* A payload that never draws: the entropy source is never asked. */
START_CASE(test_seed_never, CONFIG_TEST_START_SEED_NEVER)
{
	disk_prepare_volume(true, image_hello, sizeof(image_hello));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_hello, ARRAY_SIZE(reports_hello));
	check_complete(0U, 0U);
	check_source_calls(0);
	check_no_write();
	check_no_seed_file();
}

/* The draws go on across the payload's restarts: each run types the next key. */
START_CASE(test_seed_restart, CONFIG_TEST_START_SEED_RESTART)
{
	disk_prepare_volume(true, image_draw_restart, sizeof(image_draw_restart));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_draws(seed_counting, sizeof(seed_counting), 4U);
	check_running();
}

/*
 * Jitter draws each gap from the same generator as the random keys: the case
 * replays one draw from 0 to the jitter maximum for each release, in the order
 * of the payload's steps, and the payload's next keys are the generator's
 * next draws below 26.
 */
START_CASE(test_seed_jitter, CONFIG_TEST_START_SEED_JITTER)
{
	uint8_t expected[8][REPORT_SIZE] = {{0x00, 0x00, 0x04}, {0x00}, {0x00, 0x00, 0x05}, {0x00}};
	struct pnp_prng prng;

	disk_prepare_volume(true, image_jitter_draws, sizeof(image_jitter_draws));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, seed_counting, sizeof(seed_counting));
	/* The gaps after a and after b; each key waits for the gap before it, then draws. */
	(void)pnp_prng_below(&prng, JITTER_MAX_MS + 1U);
	(void)pnp_prng_below(&prng, JITTER_MAX_MS + 1U);
	draw_reports(&prng, &expected[4], 1U);
	(void)pnp_prng_below(&prng, JITTER_MAX_MS + 1U);
	draw_reports(&prng, &expected[6], 1U);

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	check_complete(0U, 0U);
	check_no_write();
}

/*
 * A leading attack mode statement whose ids and strings are drawn, with a seed
 * file: the start takes the seed before the statement's step, and the device
 * answers the kept request by the start's deadline with the identity that the
 * seed gives. The ids go to the host with their bytes swapped, as a
 * variable's value does. No card call came between the start's read and the
 * presentation.
 */
START_CASE(test_seed_identifiers, CONFIG_TEST_START_SEED_IDENTIFIERS)
{
	struct host_call present;
	struct pnp_prng prng;
	char manufacturer[3] = {0};
	char serial[2] = {0};
	uint16_t vid;
	uint16_t pid;

	disk_prepare_volume(true, image_identifiers, sizeof(image_identifiers));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, seed_counting, sizeof(seed_counting));
	vid = (uint16_t)pnp_prng_below(&prng, 65536U);
	pid = (uint16_t)pnp_prng_below(&prng, 65536U);
	manufacturer[0] = (char)('A' + pnp_prng_below(&prng, LETTERS));
	manufacturer[1] = (char)('A' + pnp_prng_below(&prng, LETTERS));
	serial[0] = (char)('0' + pnp_prng_below(&prng, 10U));

	check_identity(BSWAP_16(vid), BSWAP_16(pid), manufacturer, DEFAULT_NAME, serial);
	calls_get(HOST_CALL_PRESENT, &present, 1U);
	check_kept_answered(&present);
	check_one_session();
	check_source_calls(0);
	check_complete(0U, 0U);
	check_no_write();
}

/*
 * A seed file that the card cannot read: the start leaves it as it is until
 * the power goes. The first draw asks the entropy source, and the seed file is
 * neither read nor written then; the hide removes the payload file only, and
 * the restore writes it only. Then the case takes the seed file off and lets
 * its sectors read again: after the next draw the flow reads and writes no
 * seed file either.
 */
START_CASE(test_seed_unreadable, CONFIG_TEST_START_SEED_UNREADABLE)
{
	static const uint8_t seed[] = {0x5e, 0xed, 0xf1, 0x1e};
	uint8_t expected[2U * 2U][REPORT_SIZE];
	struct host_call removal;
	struct host_call write;
	struct pnp_prng prng;

	disk_prepare_volume(true, image_draw_hide_restore, sizeof(image_draw_hide_restore));
	disk_seed_put(seed, sizeof(seed));
	disk_seed_unreadable(true);
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	draw_reports(&prng, expected, 2U);

	check_identity_default();
	check_typed(expected, 2U);
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&write, PNP_CARD_OK);
	zassert_equal(write.file, HOST_FILE_PAYLOAD, "the restore took the seed file");
	zassert_true(write.called_ms >= removal.returned_ms, "written before the removal");
	check_seed_file(seed, sizeof(seed));

	/* Inside the delay, with the restore's write returned. */
	disk_seed_remove();
	disk_seed_unreadable(false);
	check_typed(&expected[2], 2U);
	check_source_calls(1);
	check_complete(0U, 0U);
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U, "a second removal");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 1U, "a second write");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	check_file(image_draw_hide_restore, sizeof(image_draw_hide_restore));
	check_no_seed_file();
}

/*
 * A key held down at the first draw: the random key goes out on top of the
 * held a, and the seed waits while a is down, through the delay, for the look
 * after the report that lets every key go. The seed's write comes after that
 * report, and before the next key reaches the host.
 */
START_CASE(test_seed_held, CONFIG_TEST_START_SEED_HELD)
{
	uint8_t expected[6][REPORT_SIZE] = {
		{0x00, 0x00, 0x04}, {0x00, 0x00, 0x04},
		{0x00, 0x00, 0x04}, {0x00},
		{0x00, 0x00, 0x05}, {0x00},
	};
	const struct host_report *reports;
	struct host_call write;
	struct host_call read;
	struct pnp_prng prng;
	int64_t released;

	disk_prepare_volume(true, image_seed_held, sizeof(image_seed_held));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	expected[1][3] = (uint8_t)(HID_KEY_A + pnp_prng_below(&prng, LETTERS));
	zassert_not_equal(expected[1][3], HID_KEY_A, "the random key is the held one");

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	(void)host_reports(&reports);
	/* The release of a: the flow's fourth report, expected[3]. */
	released = host_submit_ms(3U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	TC_PRINT("a released at %lld ms, the seed file read at %lld ms\n", released,
		 read.called_ms);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &write);
	zassert_true(read.called_ms >= released, "the seed file was read while a was down");
	zassert_true(write.returned_ms <= reports[4].ms,
		     "b reached the host before the seed's write returned");
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A key held down at the first draw, then the drive alone: the leave of the
 * keyboard's set may write, but a is down, so it reads no seed file. The drive
 * is lent before its presentation, and no look writes the seed while the host
 * has the card.
 */
START_CASE(test_seed_held_storage, CONFIG_TEST_START_SEED_HELD_STORAGE)
{
	uint8_t expected[3][REPORT_SIZE] = {
		{0x00, 0x00, 0x04},
		{0x00, 0x00, 0x04},
		{0x00, 0x00, 0x04},
	};
	struct host_call removal;
	struct host_call lend;
	struct pnp_prng prng;
	int64_t end;

	disk_prepare_volume(true, image_seed_held_storage, sizeof(image_seed_held_storage));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	expected[1][3] = (uint8_t)(HID_KEY_A + pnp_prng_below(&prng, LETTERS));
	zassert_not_equal(expected[1][3], HID_KEY_A, "the random key is the held one");

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the keyboard did not leave");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the leave read the seed file while a was down");
	host_attach(&desc);
	check_desc_default();
	lend_wait(1U, 1000, &lend);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + DRIVE_LOOK_MS + LATE_MS));
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	check_source_calls(1);
	check_no_seed_file();
	check_no_write();
	check_complete(0U, 1U);
}

/*
 * A leading ATTACKMODE HID STORAGE whose vendor id is drawn, with no seed
 * file: the statement's draw is the first use, and the device answers the
 * kept request with the id that the entropy source's seed gives, swapped as
 * in test_seed_identifiers.
 */
static void seed_both_start(void)
{
	struct pnp_prng prng;
	uint16_t vid;

	disk_prepare_volume(true, image_seed_both, sizeof(image_seed_both));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	vid = (uint16_t)pnp_prng_below(&prng, 65536U);
	check_identity(BSWAP_16(vid), CONFIG_PNP_USB_DEFAULT_PID, DEFAULT_NAME, DEFAULT_NAME,
		       DEFAULT_SERIAL);
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_source_calls(1);
}

/*
 * No lend waits for a first seed: with CONFIG_PNP_START_DRIVE_LEND_FIRST the
 * card worker lends the card for the presentation, and no look writes the
 * seed while the host has the card.
 */
START_CASE(test_seed_lend_first, CONFIG_TEST_START_SEED_LEND_FIRST)
{
	int64_t end;

	seed_both_start();
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	k_sleep(K_TIMEOUT_ABS_MS(end + DRIVE_LOOK_MS + LATE_MS));
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the seed file was read under the lent drive");
	check_no_seed_file();
	check_complete(0U, 0U);
}

/*
 * Without CONFIG_PNP_START_DRIVE_LEND_FIRST, the look that finds the set
 * configured writes the first seed, then lends the card.
 */
START_CASE(test_seed_lend_last, CONFIG_TEST_START_SEED_LEND_LAST)
{
	struct host_call write;
	struct host_call read;
	struct host_call lend;

	seed_both_start();
	lend_wait(1U, 1000, &lend);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &write);
	zassert_ok(lend.ret, "the lend failed (%d)", lend.ret);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_true(lend.called_ms >= write.returned_ms, "lent before the seed's write returned");
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A first seed that the leave of the default keyboard cannot write, as the
 * bus is suspended, then the set of both with
 * CONFIG_PNP_START_DRIVE_LEND_FIRST: the flow lends the card before the
 * presentation, as with nothing pending, and no look writes the seed while
 * the host has the card. The keyboard's statement after the delay leaves the
 * set, and its leave writes the seed between the withdraw and the removal of
 * the set.
 */
START_CASE(test_seed_lend_later, CONFIG_TEST_START_SEED_LEND_LATER)
{
	struct host_call presents[2];
	struct host_call removals[2];
	struct host_call withdraw;
	struct host_call quiet;
	struct host_call write;
	struct host_call read;
	struct host_call lend;
	int64_t configured;

	disk_prepare_volume(true, image_seed_lend_later, sizeof(image_seed_lend_later));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	/* Inside the hold-off: the draw and the leave come while the bus is suspended. */
	host_suspend();
	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(host_first_config_ms() + HOLD_OFF_MS + 1000)),
		   "the keyboard did not leave");
	check_source_calls(1);
	host_attach(&desc);
	check_desc_default();
	lend_wait(1U, 1000, &lend);
	calls_get(HOST_CALL_REMOVE, removals, 1U);
	check_lend_first(&lend, removals[0].returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	calls_get(HOST_CALL_PRESENT, presents, 2U);
	zassert_true(presents[1].lent && (presents[1].called_ms >= lend.returned_ms),
		     "the card was not lent before the presentation");

	host_configure();
	configured = k_uptime_get();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	k_sleep(K_TIMEOUT_ABS_MS(configured + DRIVE_LOOK_MS + LATE_MS));
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the seed file was read under the lent drive");
	check_no_seed_file();

	/* The keyboard's statement at the delay's end. */
	zassert_ok(host_wait_removed(
			   K_TIMEOUT_ABS_MS(configured + DELAY_LONG_MS + DRIVE_QUIET_MS + 1000)),
		   "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	calls_get(HOST_CALL_REMOVE, removals, 2U);
	check_leave(&quiet, &withdraw, &removals[1]);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &write);
	zassert_true((read.called_ms >= withdraw.returned_ms) &&
			     (removals[1].called_ms >= write.returned_ms),
		     "the seed was not written between the withdraw and the removal");

	check_reconnected(true);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 2U);
}

/*
 * Arming by a press while a first seed waits under the lent set of both: the
 * leave of the set, which may write, writes the seed between the withdraw and
 * the removal of the set. The drive alone comes back with the card lent.
 */
START_CASE(test_seed_arm_write, CONFIG_TEST_START_SEED_ARM_WRITE)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call write;
	struct host_call read;
	struct host_call lend;
	int64_t pressed;

	disk_prepare_volume(true, image_seed_arm, sizeof(image_seed_arm));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	/* The draw after the hold-off, under the lent drive, then the looks inside the delay. */
	zassert_true(WAIT_FOR(atomic_get(&source_calls) == 1, (HOLD_OFF_MS + 1000) * USEC_PER_MSEC,
			      k_msleep(1)),
		     "no draw");
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the seed file was read under the lent drive");

	pressed = press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("pressed at %lld ms\n", pressed);
	check_leave(&quiet, &withdraw, &removal);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &write);
	zassert_true((read.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= write.returned_ms),
		     "the seed was not written between the withdraw and the removal");

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
}

/*
 * Arming by a press while a first seed waits under the lent set of both and
 * the bus is suspended: the leave of the set may not write, and arming gives
 * the seed up. Without CONFIG_PNP_START_DRIVE_LEND_FIRST the drive alone is
 * presented without the card, and the look that finds it configured, whose
 * flush comes before its lend, reads and writes no seed file.
 */
START_CASE(test_seed_arm_drop, CONFIG_TEST_START_SEED_ARM_DROP)
{
	struct host_call lends[2];

	disk_prepare_volume(true, image_seed_arm, sizeof(image_seed_arm));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	lend_wait(1U, 1000, &lends[0]);
	zassert_ok(lends[0].ret, "the lend failed (%d)", lends[0].ret);
	zassert_true(WAIT_FOR(atomic_get(&source_calls) == 1, (HOLD_OFF_MS + 1000) * USEC_PER_MSEC,
			      k_msleep(1)),
		     "no draw");
	host_suspend();
	(void)press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the leave read the seed file while the bus was suspended");

	host_attach(&desc);
	check_desc_default();
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "lent before the configuration");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	lend_wait(2U, 1000, &lends[1]);
	zassert_ok(lends[1].ret, "the lend failed (%d)", lends[1].ret);
	zassert_equal(lends[1].caller, HOST_CALLER_FLOW, "the worker lent");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	host_drive_lun(&lun);
	check_medium();
	check_no_seed_file();
	check_no_write();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
}

/*
 * A seed file that a host puts on the card after the first draw, while the
 * bus is suspended holds the first seed back: the read after the resume finds
 * it and gives the first seed up, so the seed is not the file's. $_RANDOM_SEED
 * still reads the source's first two bytes, as the read takes a byte of the
 * writer's own, and the hide removes the payload file only.
 */
START_CASE(test_seed_file_appears, CONFIG_TEST_START_SEED_FILE_APPEARS)
{
	static const uint8_t seed[] = {0x11, 0x22, 0x33};
	struct host_call removal;
	struct host_call read;
	int64_t resumed;

	zassert_not_equal(seed[0], source_bytes[0], "the case's file starts as the seed");
	disk_prepare_volume(true, image_seed_appears, sizeof(image_seed_appears));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	/* Inside the hold-off: the draw comes while the bus is suspended. */
	host_suspend();
	zassert_true(WAIT_FOR(atomic_get(&source_calls) == 1, (HOLD_OFF_MS + 1000) * USEC_PER_MSEC,
			      k_msleep(1)),
		     "no draw");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U,
		      "the seed file was read while the bus was suspended");
	/* No card call runs while the bus is suspended. */
	disk_seed_put(seed, sizeof(seed));
	resumed = k_uptime_get();
	host_resume();

	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	check_seed_read(&read, PNP_CARD_OK);
	zassert_true(read.called_ms >= resumed, "read before the resume");
	check_seed_value(source_bytes, sizeof(source_bytes));

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "a write");
	check_seed_file(seed, sizeof(seed));
	check_no_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A seed from a seed file longer than 64 bytes: the hide removes the payload
 * file, then the seed file, and the restore writes both back, the seed file
 * with the 64 bytes of the seed.
 */
START_CASE(test_seed_hide_file, CONFIG_TEST_START_SEED_HIDE_FILE)
{
	const struct host_report *reports;
	struct host_call removals[2];
	struct host_call writes[2];
	uint8_t seed[100];

	for (size_t i = 0U; i < sizeof(seed); i++) {
		seed[i] = (uint8_t)(0x5aU + (7U * i));
	}

	disk_prepare_volume(true, image_draw_hide_restore, sizeof(image_draw_hide_restore));
	disk_seed_put(seed, sizeof(seed));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_draws(seed, SEED_MAX, 2U);
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_REMOVE, removals, 2U);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	check_both_files(removals);
	check_both_files(writes);
	zassert_true(removals[0].called_ms >= reports[0].ms, "hidden before the first key");
	zassert_true(writes[0].called_ms >= removals[1].returned_ms,
		     "restored before the hide returned");
	zassert_true(writes[1].returned_ms <= reports[2].ms,
		     "the second key came before the restore returned");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	check_source_calls(0);
	check_file(image_draw_hide_restore, sizeof(image_draw_hide_restore));
	check_seed_file(seed, SEED_MAX);
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A seed from a first seed written: the look before the first key's press
 * writes it, and from then on it is the file's. The hide removes both files,
 * and the restore writes both back, the seed file with the source's seed.
 */
START_CASE(test_seed_hide_first, CONFIG_TEST_START_SEED_HIDE_FIRST)
{
	const struct host_report *reports;
	struct host_call removals[2];
	struct host_call writes[3];
	struct host_call read;

	disk_prepare_volume(true, image_draw_hide_restore, sizeof(image_draw_hide_restore));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_draws(source_bytes, sizeof(source_bytes), 2U);
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, removals, 2U);
	calls_get(HOST_CALL_CARD_WRITE, writes, 3U);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_seed_write(&read, &writes[0]);
	zassert_true(writes[0].returned_ms <= reports[0].ms,
		     "the first key reached the host before the seed's write returned");
	check_both_files(removals);
	zassert_true(removals[0].called_ms >= reports[0].ms, "hidden before the first key");
	check_both_files(&writes[1]);
	zassert_true(writes[1].called_ms >= removals[1].returned_ms,
		     "restored before the hide returned");
	zassert_true(writes[2].returned_ms <= reports[2].ms,
		     "the second key came before the restore returned");
	check_file(image_draw_hide_restore, sizeof(image_draw_hide_restore));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * No seed and no seed file: the hide makes one removal, the payload file's,
 * and the restore writes the payload file only.
 */
START_CASE(test_seed_hide_none, CONFIG_TEST_START_SEED_HIDE_NONE)
{
	struct host_call removal;
	struct host_call write;

	disk_prepare_volume(true, image_hide_restore_a, sizeof(image_hide_restore_a));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	check_card_call(&write, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");
	zassert_equal(write.file, HOST_FILE_PAYLOAD, "the restore took the seed file");
	zassert_true(write.called_ms >= removal.returned_ms, "restored before the hide returned");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	check_source_calls(0);
	check_file(image_hide_restore_a, sizeof(image_hide_restore_a));
	check_no_seed_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A hide before the first draw: the hide removes the payload file only and
 * holds, so the draw's seed goes to no writer, and the looks around the drawn
 * key write nothing. The restore writes the payload file, then the first
 * seed, with its read before it.
 */
START_CASE(test_seed_hide_before, CONFIG_TEST_START_SEED_HIDE_BEFORE)
{
	uint8_t expected[4][REPORT_SIZE] = {{0x00}, {0x00}, {0x00, 0x00, 0x04}, {0x00}};
	const struct host_report *reports;
	struct host_call writes[2];
	struct host_call removal;
	struct host_call read;
	struct pnp_prng prng;

	disk_prepare_volume(true, image_seed_hide_draw, sizeof(image_seed_hide_draw));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	draw_reports(&prng, expected, 1U);

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");
	zassert_true(removal.returned_ms <= reports[0].ms,
		     "the drawn key came before the hide returned");
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_PAYLOAD, "the restore took the seed file first");
	zassert_true(writes[0].called_ms >= reports[0].ms, "restored before the drawn key");
	check_seed_read(&read, PNP_CARD_NO_FILE);
	zassert_true(read.called_ms >= writes[0].returned_ms,
		     "the seed file was read before the restore");
	check_seed_write(&read, &writes[1]);
	zassert_true(writes[1].returned_ms <= reports[2].ms,
		     "a came before the seed's write returned");
	check_source_calls(1);
	check_file(image_seed_hide_draw, sizeof(image_seed_hide_draw));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A restore without a hide, with a seed from the seed file: the restore
 * writes the payload file, then the seed file with the seed that the start
 * read, in place of other bytes that a host wrote there since.
 */
START_CASE(test_seed_restore_file, CONFIG_TEST_START_SEED_RESTORE_FILE)
{
	static const uint8_t other[] = {0xaa, 0xbb, 0xcc};
	const struct host_report *reports;
	struct host_call writes[2];

	disk_prepare_volume(true, image_restore_a, sizeof(image_restore_a));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	/* Inside the hold-off, before the restore: no card call runs. */
	disk_seed_remove();
	disk_seed_put(other, sizeof(other));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	check_both_files(writes);
	zassert_true(writes[1].returned_ms <= reports[0].ms, "a came before the restore returned");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "a removal");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	check_file(image_restore_a, sizeof(image_restore_a));
	check_seed_file(seed_counting, sizeof(seed_counting));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A hide whose removal of the payload file finds no card, at either of its two
 * tries, with a seed from the seed file: the seed file's removal is given up
 * without a card call, and both files stay.
 */
START_CASE(test_seed_no_card, CONFIG_TEST_START_SEED_NO_CARD)
{
	struct host_call card;

	disk_prepare_volume(true, image_hide_a, sizeof(image_hide_a));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	/*
	 * The start's read of both files initialises the disk first, the removal's two tries
	 * second and third.
	 */
	disk_set_init_from(2U, 2U, -EIO, 0);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	calls_get(HOST_CALL_CARD_REMOVE, &card, 1U);
	check_card_call(&card, PNP_CARD_NO_CARD);
	zassert_equal(card.file, HOST_FILE_PAYLOAD, "the hide took the seed file first");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	zassert_equal(disk_inits(), 3U, "%u initialisations", disk_inits());
	check_file(image_hide_a, sizeof(image_hide_a));
	check_seed_file(seed_counting, sizeof(seed_counting));
	check_no_write();
	check_complete(0U, 0U);
}

/*
 * A restore under the lent set of both while a first seed waits: the same set
 * enters again, and its leave writes the payload file, then the first seed
 * with its read before it, all between the withdraw and the removal of the
 * set. The payload file holds the image with the drawn register.
 */
START_CASE(test_seed_lent_restore, CONFIG_TEST_START_SEED_LENT_RESTORE)
{
	uint8_t expected[sizeof(image_seed_lent_restore)];
	struct host_call writes[2];
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call read;
	struct pnp_prng prng;

	disk_prepare_volume(true, image_seed_lent_restore, sizeof(image_seed_lent_restore));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_source_calls(1);

	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_PAYLOAD, "the seed came before the payload file");
	zassert_true(writes[0].called_ms >= withdraw.returned_ms, "restored before the withdraw");
	check_seed_read(&read, PNP_CARD_NO_FILE);
	zassert_true(read.called_ms >= writes[0].returned_ms,
		     "the seed file was read before the restore returned");
	check_seed_write(&read, &writes[1]);
	zassert_true(removal.called_ms >= writes[1].returned_ms,
		     "removed before the seed's write returned");

	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	image_with_register(expected, image_seed_lent_restore, sizeof(expected), 1U,
			    (uint16_t)pnp_prng_below(&prng, 10U));
	check_file(expected, sizeof(expected));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 1U);
}

/*
 * A first seed pending at the entry of the keyboard alone, after a leading
 * OFF and a draw, and a seed file that a host put on the card meanwhile: the
 * look that first finds the keyboard configured reads the seed file's first
 * byte, its only card call, which finds the file and gives the first seed up.
 * The read's initialisation is slow, and the host resets the bus during it,
 * as in test_write_entry_reset_keyboard: the look counts the read as a card
 * call, so the wait for the host does not end on what it found, and a
 * time-out from the look after the read presents the keyboard again.
 */
START_CASE(test_seed_look_counts, CONFIG_TEST_START_SEED_LOOK_COUNTS)
{
	static const uint8_t seed[] = {0x42};
	struct host_call removal;
	struct host_call read;
	int64_t reset;

	disk_prepare_volume(true, image_seed_off_keyboard, sizeof(image_seed_off_keyboard));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the seed file's read its second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	check_source_calls(1);
	/* No card call runs before the configuration. */
	disk_seed_put(seed, sizeof(seed));
	host_configure();

	/* The read runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the seed file was not read");
	reset = k_uptime_get();
	host_reset();

	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the read did not return");
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	check_seed_read(&read, PNP_CARD_OK);
	TC_PRINT("first configuration at %lld ms, reset at %lld ms\n", host_first_config_ms(),
		 reset);
	zassert_true(read.called_ms <= reset, "read after the reset");
	zassert_true(read.returned_ms > (host_first_config_ms() + HOLD_OFF_MS),
		     "the read returned within the hold-off");

	zassert_ok(host_wait_removed(K_TIMEOUT_ABS_MS(read.returned_ms +
						      CONFIG_PNP_START_ENUM_TIMEOUT_MS + 1000)),
		   "the keyboard was not presented again");
	zassert_equal(host_submit_count(), 0U, "a report was submitted");
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	TC_PRINT("the read returned at %lld ms, the time-out at %lld ms\n", read.returned_ms,
		 removal.called_ms);
	zassert_between_inclusive(
		removal.called_ms - read.returned_ms, CONFIG_PNP_START_ENUM_TIMEOUT_MS,
		CONFIG_PNP_START_ENUM_TIMEOUT_MS + LATE_MS,
		"the time-out came %lld ms after the read", removal.called_ms - read.returned_ms);
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 1U,
		      "the seed file was read again");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "the seed was written");

	check_reconnected(true);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_seed_file(seed, sizeof(seed));
	check_no_write();
	check_complete(1U, 1U);
}

/*
 * A hide while a first seed waits for a key held down: the hide removes the
 * payload file and gives the first seed up, and that holds through the release
 * of a and the delay after it, whose looks find no key down. The restore
 * writes the payload file, then the first seed with its read before it, all
 * before b reaches the host.
 */
START_CASE(test_seed_held_hide, CONFIG_TEST_START_SEED_HELD_HIDE)
{
	uint8_t expected[6][REPORT_SIZE] = {
		{0x00, 0x00, 0x04}, {0x00, 0x00, 0x04},
		{0x00, 0x00, 0x04}, {0x00},
		{0x00, 0x00, 0x05}, {0x00},
	};
	const struct host_report *reports;
	struct host_call writes[2];
	struct host_call removal;
	struct host_call read;
	struct pnp_prng prng;
	int64_t released;
	int64_t gap;

	disk_prepare_volume(true, image_seed_held_hide, sizeof(image_seed_held_hide));
	disk_set_init(0, 0, true);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	expected[1][3] = (uint8_t)(HID_KEY_A + pnp_prng_below(&prng, LETTERS));
	zassert_not_equal(expected[1][3], HID_KEY_A, "the random key is the held one");

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	(void)host_reports(&reports);
	/* The release of a: the flow's fourth report, expected[3]. */
	released = host_submit_ms(3U);
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	calls_get(HOST_CALL_CARD_WRITE, writes, 2U);
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");
	zassert_true(removal.returned_ms <= released, "a was let go before the hide returned");
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_PAYLOAD, "the restore took the seed file first");
	zassert_true(host_looks(released, writes[0].called_ms, &gap) > 0U,
		     "no look between the release of a and the restore");
	check_seed_read(&read, PNP_CARD_NO_FILE);
	zassert_true(read.called_ms >= writes[0].returned_ms,
		     "the seed file was read before the restore");
	check_seed_write(&read, &writes[1]);
	zassert_true(writes[1].returned_ms <= reports[4].ms,
		     "b reached the host before the seed's write returned");
	check_source_calls(1);
	check_file(image_seed_held_hide, sizeof(image_seed_held_hide));
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A first seed whose read of the seed file's first byte finds no card, at
 * either of its two tries: the read fails otherwise than with no such file,
 * which gives the first seed up, and nothing is written. No look after it
 * reads the seed file again, the one before the press of a included, with no
 * key down, and the seed is not the file's: the hide removes the payload file
 * only.
 */
START_CASE(test_seed_read_fails, CONFIG_TEST_START_SEED_READ_FAILS)
{
	uint8_t expected[6][REPORT_SIZE] = {
		{0x00}, {0x00}, {0x00, 0x00, 0x04}, {0x00}, {0x00, 0x00, 0x05}, {0x00},
	};
	struct host_call removal;
	struct host_call read;
	struct pnp_prng prng;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_seed_draw_hide, sizeof(image_seed_draw_hide));
	disk_set_init(0, 0, true);
	/*
	 * The start's read is the card's first initialisation, the seed file's read its second and
	 * third, and the removal its fourth.
	 */
	disk_set_init_from(2U, 2U, -EIO, 0);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	draw_reports(&prng, expected, 1U);

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_seed_read(&read, PNP_CARD_NO_CARD);
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(host_looks(read.returned_ms, end, &gap) > 0U, "no look after the read");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 1U,
		      "the seed file was read again");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U, "a second removal");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "a write");
	zassert_equal(disk_inits(), 4U, "%u initialisations", disk_inits());
	check_source_calls(1);
	check_no_file();
	check_no_seed_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A first seed whose write fails at the disk: the write is made once. No look
 * after it reads or writes the seed file again, the one before the press of a
 * included, with no key down, and the seed is not the file's: the hide removes
 * the payload file only.
 */
START_CASE(test_seed_write_fails, CONFIG_TEST_START_SEED_WRITE_FAILS)
{
	uint8_t expected[6][REPORT_SIZE] = {
		{0x00}, {0x00}, {0x00, 0x00, 0x04}, {0x00}, {0x00, 0x00, 0x05}, {0x00},
	};
	struct host_call removal;
	struct host_call write;
	struct host_call read;
	struct pnp_prng prng;
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_seed_draw_hide, sizeof(image_seed_draw_hide));
	disk_set_init(0, 0, true);
	/* The flow writes nothing before the first seed: the disk's first write is the seed's. */
	disk_set_write_fail(1U, -EIO);
	flow_start_kept();

	pnp_prng_seed(&prng, source_bytes, sizeof(source_bytes));
	draw_reports(&prng, expected, 1U);

	check_identity_default();
	check_typed(expected, ARRAY_SIZE(expected));
	calls_get(HOST_CALL_CARD_READ_HEAD, &read, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_seed_read(&read, PNP_CARD_NO_FILE);
	check_card_call(&write, PNP_CARD_FAILED);
	zassert_equal(write.file, HOST_FILE_SEED, "the write took the payload's file");
	zassert_true(write.called_ms >= read.returned_ms, "written before the read returned");
	check_card_call(&removal, PNP_CARD_OK);
	zassert_equal(removal.file, HOST_FILE_PAYLOAD, "the hide took the seed file");

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(host_looks(write.returned_ms, end, &gap) > 0U, "no look after the write");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 1U,
		      "the seed file was read again");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 1U, "the seed was written again");
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U, "a second removal");
	check_source_calls(1);
	check_no_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Arming with a hide pending under the lent drive alone and the bus suspended,
 * as in test_button_write_suspended, with a seed from the seed file: the hide
 * has the seed file's removal pending beside the payload file's, and arming
 * drops both. The armed drive stays lent, so no card call would show work left
 * pending: the case asks the card writer, as the flow does. The host keeps the
 * drive, lent, with both files in place, also after the resume.
 */
START_CASE(test_seed_arm_hide, CONFIG_TEST_START_SEED_ARM_HIDE)
{
	int64_t resumed;
	int64_t pressed;
	int64_t end;

	disk_prepare_volume(true, image_button_lent_hide, sizeof(image_button_lent_hide));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_suspend();

	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_true(start_write_pending(), "the hide is not pending");
	pressed = press_at(end + 100);
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_equal(host_wait_removed(K_TIMEOUT_ABS_MS(pressed + QUIET_MS)), -EAGAIN,
		      "the drive left the bus");
	zassert_equal(host_calls(HOST_CALL_QUIET, NULL, 0U), 0U, "the flow waited for a pause");
	zassert_equal(host_calls(HOST_CALL_WITHDRAW, NULL, 0U), 0U, "the drive was withdrawn");
	zassert_true(pnp_drive_is_lent(), "the drive is not lent");
	zassert_false(start_write_pending(), "arming left work pending");

	resumed = k_uptime_get();
	host_resume();
	k_sleep(K_TIMEOUT_ABS_MS(resumed + DRIVE_LOOK_MS + LATE_MS));
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 0U, "a file was removed");
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "a file was written");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 0U, "the seed file was read");
	zassert_equal(disk_writes(), 0U, "%u writes", disk_writes());
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the card was lent again");
	check_file(image_button_lent_hide, sizeof(image_button_lent_hide));
	check_seed_file(seed_counting, sizeof(seed_counting));
	host_drive_lun(&lun);
	check_medium();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 0U, 1U);
}

/*
 * A suspend during the first card call of a flush that has the seed file's
 * work as well: a hide with a seed from the seed file, a removal of the
 * payload file whose initialisation of the card is slow, as in
 * test_write_entry_reset_keyboard, and a host that suspends the bus during
 * it. The flush asks again before the seed file's call and leaves that work
 * pending: no removal of the seed file while the suspend lasts. A look after
 * the resume removes the seed file, before a reaches the host.
 */
START_CASE(test_seed_hide_suspend, CONFIG_TEST_START_SEED_HIDE_SUSPEND)
{
	const struct host_report *reports;
	struct host_call removals[2];
	int64_t resumed;
	int64_t gap;

	disk_prepare_volume(true, image_hide_a, sizeof(image_hide_a));
	disk_seed_put(seed_counting, sizeof(seed_counting));
	disk_set_init(0, 0, true);
	/* The start's read of both files initialises the disk first, the removal second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	check_identity_default();
	/* The removal runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the payload file was not removed");
	host_suspend();
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not return");
	k_msleep(SUSPEND_SHORT_MS);
	zassert_equal(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U), 1U,
		      "the seed file was removed while the bus was suspended");

	resumed = k_uptime_get();
	host_resume();
	calls_get(HOST_CALL_CARD_REMOVE, removals, 2U);
	check_both_files(removals);
	zassert_true(removals[1].called_ms >= resumed,
		     "the seed file was removed before the resume");
	zassert_true(host_looks(resumed, removals[1].called_ms, &gap) > 0U,
		     "no look between the resume and the seed file's removal");

	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)host_reports(&reports);
	zassert_true(removals[1].returned_ms <= reports[0].ms,
		     "a reached the host before the seed file's removal returned");
	check_no_file();
	check_no_seed_file();
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A suspend during the read before a first seed's write: the payload's first
 * draw with no seed file, a read whose initialisation of the card is slow, as
 * in test_seed_look_counts, and a host that suspends the bus during it. The
 * read finds no file, but the flush asks again before the write and keeps the
 * first seed: no write while the suspend lasts. A look after the resume reads
 * again, then writes the seed, before the drawn key reaches the host.
 */
START_CASE(test_seed_read_suspend, CONFIG_TEST_START_SEED_READ_SUSPEND)
{
	const struct host_report *reports;
	struct host_call reads[2];
	struct host_call write;
	int64_t resumed;

	disk_prepare_volume(true, image_draws, sizeof(image_draws));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the seed file's read its second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	check_identity_default();
	/* The read runs once the card's initialisation for it has begun. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 1000 * USEC_PER_MSEC, k_msleep(1)),
		     "the seed file was not read");
	host_suspend();
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the read did not return");
	calls_get(HOST_CALL_CARD_READ_HEAD, reads, 1U);
	check_seed_read(&reads[0], PNP_CARD_NO_FILE);
	k_msleep(SUSPEND_SHORT_MS);
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U,
		      "the seed was written while the bus was suspended");
	zassert_equal(host_calls(HOST_CALL_CARD_READ_HEAD, NULL, 0U), 1U,
		      "the seed file was read again while the bus was suspended");

	resumed = k_uptime_get();
	host_resume();
	calls_get(HOST_CALL_CARD_READ_HEAD, reads, 2U);
	calls_get(HOST_CALL_CARD_WRITE, &write, 1U);
	check_seed_read(&reads[1], PNP_CARD_NO_FILE);
	zassert_true(reads[1].called_ms >= resumed, "read again before the resume");
	check_seed_write(&reads[1], &write);

	check_draws(source_bytes, sizeof(source_bytes), DRAW_KEYS);
	(void)host_reports(&reports);
	zassert_true(write.returned_ms <= reports[0].ms,
		     "the first key reached the host before the seed's write returned");
	check_source_calls(1);
	check_seed_file(source_bytes, sizeof(source_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/* clang-format off */
/*
 * The exfiltration buffer and the capture of the host's lock keys.
 *
 * The payload's exfil statement hands over a value's two bytes, little-endian.
 * A write of $_EXFIL_MODE_ENABLED (0x4297) other than 0 turns the capture on:
 * the host's changes of Caps Lock are 0 bits and of Num Lock 1 bits, packed
 * from the most significant bit of a byte down; a change of Scroll Lock gives
 * no bit, and the first report after a set is presented gives none. Each bit
 * the capture took opens the LED's exfiltrating category. The pending bytes
 * are appended to loot.bin at the root of the card when they are due: the
 * buffer is at least half full, the oldest byte is old enough (200 ms in the
 * scenarios that shorten it), a lend is owed, or a capture ended. The suite's
 * buffer holds CONFIG_PNP_LOOT_BUFFER_SIZE bytes, 64 unless its scenario sets
 * another.
 */

/* EXFIL of register 1. */
#define LOOT_EXFIL 0xf6, 0xe9, 0x00, 0x01

/* EXFIL of the constant TRUE (1): the two bytes 01 00, with no pool needed. */
#define LOOT_EXFIL_ONE 0xf6, 0xe9, 0x68, 0x42

/* Writes of 0x4297: $_EXFIL_MODE_ENABLED on (TRUE) and off (FALSE). */
#define LOOT_ON  0xe8, 0x01, 0x97, 0x42, 0x68, 0x42, 0x00, 0x00
#define LOOT_OFF 0xe8, 0x01, 0x97, 0x42, 0x67, 0x42, 0x00, 0x00

/* Writes of register 1 to the reserved id @p id (0x4298 for the storage time-out). */
#define LOOT_SET_REG1(id)                                                                          \
	0xe8, 0x01, (uint8_t)((id) & 0xff), (uint8_t)((id) >> 8), 0x00, 0x01, 0x00, 0x00

/* A register pool of one register, $V = @p value. */
#define LOOT_POOL(value) 0xe8, 0xe8, (uint8_t)((value) & 0xff), (uint8_t)((value) >> 8), 0xe8, 0xe8

/* The scenarios that shorten the flush time give it 200 ms. */
#define LOOT_FLUSH_SHORT_MS 200

/* The exfiltrating tail, longer than its 200 ms. */
#define EXFIL_TAIL_MS 200

/* The reports of the key x (usage 0x1b) and of its release. */
static const uint8_t reports_x[][REPORT_SIZE] = {{0x00, 0x00, 0x1b}, {0x00}};

/* DELAY 4000: fifteen units of 255 ms and one of 175 ms, as vector first/delay1000 has them. */
#define LOOT_DELAY_4000 \
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, \
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, \
	0x00, 0xff, \
	0x00, 0xaf
/* DELAY 2500: nine units of 255 ms and one of 205 ms, as vector first/delay1000 has them. */
#define LOOT_DELAY_2500 \
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xff, \
	0x00, 0xff, 0x00, 0xff, \
	0x00, 0xcd

/*
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * EXFIL $V
 * STRING a
 *
 * Two exfil statements in a row, each appending the value 0x1234.
 */
static const uint8_t image_loot_statement[] = {
	LOOT_POOL(0x1234),
	LOOT_EXFIL, LOOT_EXFIL,
	0x04, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * EXFIL thirty-two times, then STRING a
 *
 * The suite's buffer holds 64 bytes: the thirty-second statement makes it
 * full while no host is configured, so nothing is written; the look that
 * finds a host configured writes the 64 bytes.
 */
static const uint8_t image_loot_full_buffer[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * ATTACKMODE OFF
 * EXFIL TRUE thirty-three times
 * ATTACKMODE STORAGE
 *
 * The scenario's buffer holds 65 bytes: the first 32 statements fill 64 bytes,
 * the 33rd statement finds one byte free and is dropped whole.
 */
static const uint8_t image_loot_no_fit[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE, LOOT_EXFIL_ONE,
	LOOT_EXFIL_ONE,
	0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * DELAY 1000
 * 0x4297 = TRUE again
 * DELAY 1000
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on through two delays; the second write of the same value
 * changes nothing; then the capture ends and the byte is written at once.
 */
static const uint8_t image_loot_capture_bits[] = {
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_ON,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * DELAY 1000
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on, a delay for the host's reports, then the end.
 */
static const uint8_t image_loot_capture_delay[] = {
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * WAIT_FOR_SCROLL_CHANGE
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on, a wait for a change of Scroll Lock, then the end: Scroll
 * Lock gives no bit.
 */
static const uint8_t image_loot_capture_scroll[] = {
	LOOT_ON,
	0x04, 0x00,
	0x09, 0xea,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * ATTACKMODE OFF
 * EXFIL TRUE
 * ATTACKMODE HID
 * STRING a
 *
 * A statement while the device is off: nothing is written while it is, the
 * file appears at the configuration.
 */
static const uint8_t image_loot_no_host[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * STRING a
 *
 * The statement under the keyboard alone, then the text.
 */
static const uint8_t image_loot_flush_time[] = {
	LOOT_POOL(0x1234),
	LOOT_EXFIL,
	0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 * DELAY 1000
 * 0x4297 = FALSE
 * STRING b
 *
 * Under the lent set of both: the capture ends and the same set enters again.
 */
static const uint8_t image_loot_lent_end[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * 0x4297 = TRUE
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * STRING a
 * DELAY 1000
 * WAIT_FOR_SCROLL_CHANGE
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on, the statement's two bytes, the text, a delay in which the
 * write is held slow while the capture adds a byte, a wait for Scroll Lock
 * to end, the end of the capture with its write at once.
 */
static const uint8_t image_loot_write_in_flight[] = {
	LOOT_POOL(0x1234),
	LOOT_ON,
	LOOT_EXFIL,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	0x09, 0xea,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * STRING a
 * DELAY 1000
 *
 * A statement's two bytes pending under the keyboard alone, then the text and
 * a delay; the scenario presses the button in it.
 */
static const uint8_t image_loot_arm_keyboard[] = {
	LOOT_POOL(0x1234),
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_EXFIL,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
};

/*
 * ATTACKMODE STORAGE
 * DELAY 500
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * DELAY 1000
 *
 * The drive alone with the default identity, lent; a statement's two bytes
 * then go pending while the host has the card; the scenario presses the
 * button in the delay after it.
 */
static const uint8_t image_loot_arm_drive[] = {
	LOOT_POOL(0x1234),
	0xf2, 0xf2, 0xf2, 0xf2,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_EXFIL,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
};

/*
 * ATTACKMODE STORAGE
 * DELAY 500
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * DELAY 1000
 *
 * The same, for the scenario that suspends the bus before the statement and
 * presses the button after it: the bytes are dropped at arming.
 */
static const uint8_t image_loot_arm_drop[] = {
	LOOT_POOL(0x1234),
	0xf2, 0xf2, 0xf2, 0xf2,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_EXFIL,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
};

/*
 * LED_OFF
 * 0x4289 = TRUE
 * 0x4297 = TRUE
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * STRING a
 * DELAY 1000
 * 0x4297 = FALSE
 * STRING b
 *
 * The LED dark and the exfiltrating gate open: each captured bit opens the
 * exfiltrating category for 200 ms after the last; the statement and the end
 * of the capture do not.
 */
static const uint8_t image_loot_led[] = {
	LOOT_POOL(0x1234),
	0xea, 0xed,
	0xe8, 0x01, 0x88, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe8, 0x01, 0x89, 0x42, 0x68, 0x42, 0x00, 0x00,
	LOOT_ON,
	LOOT_EXFIL,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * DELAY 500
 * 0x4297 = TRUE again
 * DELAY 500
 * 0x4297 = FALSE
 * 0x4297 = FALSE again
 * STRING b
 *
 * The repeat of the non-zero value between bits changes nothing; the repeat
 * of 0 after the end gives no bit, no byte and no card call.
 */
static const uint8_t image_loot_repeat_write[] = {
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_ON,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_OFF,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * ATTACKMODE OFF
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * ATTACKMODE STORAGE
 *
 * A statement's two bytes pending when the drive alone is presented: the set
 * is presented without a lend and owes it, and the look that finds it
 * configured writes the bytes before the lend.
 */
static const uint8_t image_loot_owed_lend[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE,
	0xf2, 0xf2, 0xf2, 0xf2,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * DELAY 500
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on with no bit, its end makes no card call, and no loot.bin
 * appears.
 */
static const uint8_t image_loot_end_empty[] = {
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xf5,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * 0x4297 = TRUE
 * STRING a
 *
 * The capture on at the payload's end, which leaves it on: the host's
 * changes after the end still give bits, and the looks after the end write
 * them.
 */
static const uint8_t image_loot_after_end[] = {
	0xe8, 0x01, 0x89, 0x42, 0x67, 0x42, 0x00, 0x00,
	LOOT_ON,
	0x04, 0x00,
};

/*
 * LOOT_POOL(10000)
 * ATTACKMODE STORAGE
 * $_STORAGE_ACTIVITY_TIMEOUT = $V
 * 0x4297 = TRUE
 * EXFIL $V2 ... the capture's end writes, under the lent drive
 *
 * The time-out written long, then a capture's end whose write goes to the
 * card under the lent drive: the stored bytes are no activity of the host.
 */
static const uint8_t image_loot_storage_activity[] = {
	/* The pool: $T = 10000 (0x2710). */
	0xe8, 0xe8, 0x10, 0x27, 0xe8, 0xe8,
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_SET_REG1(0x4298),
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * ATTACKMODE OFF
 * 0x4297 = TRUE
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * ATTACKMODE HID STORAGE
 * STRING x
 *
 * The wait's loop ends with a capture on: the set of the keyboard and the
 * drive is presented with the two bytes pending and owes its lend; the look
 * that finds it configured makes a slow loot call, a byte arrives during it,
 * and the look again after it writes no loot bytes.
 */
static const uint8_t image_loot_wait_loop[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_ON,
	LOOT_EXFIL_ONE,
	0xf3, 0xf3, 0xf3, 0xf3,
	0x1b, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * STRING a
 * STRING b
 *
 * A statement under the keyboard alone: the append at the flush time fails at
 * the disk, the bytes are gone, and the payload goes on with b.
 */
static const uint8_t image_loot_write_fails[] = {
	LOOT_POOL(0x1234),
	LOOT_EXFIL,
	0x04, 0x00, 0x05, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * EXFIL $V
 * HIDE_PAYLOAD
 * STRING a
 *
 * A hide and the statement's bytes in one flush: the removal's card call
 * decides the loot's.
 */
static const uint8_t image_loot_flush_hide[] = {
	LOOT_POOL(0x1234),
	LOOT_EXFIL,
	0xf8, 0xe9,
	0x04, 0x00,
};

/*
 * 0x4297 = TRUE
 * STRING a
 * DELAY 2500
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on through a delay of 2.5 s; the host's changes fill the buffer
 * to half in the delay, the look's flush writes them, and the capture's end
 * finds nothing pending.
 */
/*
 * ATTACKMODE OFF
 * EXFIL TRUE
 * HIDE_PAYLOAD
 * ATTACKMODE HID
 * STRING a
 *
 * A statement and a hide while the device is off: the hide stays pending, its
 * removal is made by the look that finds the host configured, and the
 * scenario's disk fails that card call with no card while the loot's two
 * bytes are young (the flush time is 60 s): they are dropped all the same.
 */
static const uint8_t image_loot_flush_hide_off[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE,
	0xf8, 0xe9,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};

static const uint8_t image_loot_half_full[] = {
	LOOT_ON,
	0x04, 0x00,
	LOOT_DELAY_2500,
	LOOT_OFF,
	0x05, 0x00,
};
/*
 * VAR $D = 3000
 * 0x4297 = TRUE
 * STRING a
 * DELAY $D
 * 0x4297 = FALSE
 * STRING b
 *
 * The capture on with an empty buffer through a delay of 3 s: the runner
 * sleeps without the flush time's deadline; the host's eight changes make a
 * byte, which posts the wake, and the deadline of the flush time then runs
 * from it; the capture's end writes the byte.
 */
static const uint8_t image_loot_sleep_wake[] = {
	LOOT_POOL(3000),
	LOOT_ON,
	0x04, 0x00,
	0xe7, 0xe9, 0x00, 0x01,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * ATTACKMODE OFF
 * EXFIL TRUE
 * DELAY 1000
 * ATTACKMODE HID
 * STRING a
 *
 * The statement while the device is off, then a delay: the bytes wait with no
 * host configured and give the wait no deadline; at the presentation and the
 * configuration the look writes them.
 */
static const uint8_t image_loot_no_host_deadline[] = {
	0xf0, 0xf0, 0xf0, 0xf0,
	LOOT_EXFIL_ONE,
	0x00, 0xff, 0x00, 0xf5,
	0x00, 0xff, 0x00, 0xf5,
	0xf1, 0xf1, 0xf1, 0xf1,
	0x04, 0x00,
};
/*
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 * WAIT_FOR_SCROLL_CHANGE
 * 0x4297 = FALSE
 * STRING b
 *
 * Under the lent set of both: the capture is on and the payload waits for a
 * change of Scroll Lock; the host's changes fill the buffer, the set enters
 * again, and the capture goes on after the new presentation.
 */
static const uint8_t image_loot_full_lent[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
	0x09, 0xea,
	LOOT_OFF,
	0x05, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 * DELAY 4000
 * 0x4297 = FALSE
 * STRING b
 *
 * Under the lent set of both: the host's changes fill the buffer in the
 * payload's delay; the run loop writes it between two steps.
 */
static const uint8_t image_loot_full_now_delay[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
	LOOT_DELAY_4000,
	LOOT_OFF,
	0x05, 0x00,
};
/*
 * ATTACKMODE HID STORAGE
 * BUTTON_DEF
 *     STRING b
 *     DELAY 4000
 * END_BUTTON
 * 0x4297 = TRUE
 * STRING a
 *
 * Under the lent set of both, the capture on at the payload's end; a press
 * after the end runs the handler's delay, in which the host's changes fill
 * the buffer.
 */
static const uint8_t image_loot_full_now_handler[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	0xea, 0xee, 0x00, 0x01,
	0x05, 0x00,
	LOOT_DELAY_4000,
	0xeb, 0xf4, 0x00, 0x01,
	LOOT_ON,
	0x04, 0x00,
};
/*
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 *
 * Under the lent set of both, the payload ends with the capture left on: the
 * host's changes after the end fill the buffer and the endless wait writes it.
 */
static const uint8_t image_loot_full_now_end[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
};

/*
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 * WAIT_FOR_SCROLL_CHANGE
 *
 * Under the lent set of both: the payload waits for a change of Scroll Lock
 * while the host's changes fill the buffer and the button is pressed.
 */
static const uint8_t image_loot_full_now_arm[] = {
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
	0x09, 0xea,
};

/*
 * LOOT_POOL(0x1234)
 * ATTACKMODE HID STORAGE
 * 0x4297 = TRUE
 * STRING a
 * WAIT_FOR_SCROLL_CHANGE
 * EXFIL $V
 * STRING b
 *
 * Under the lent set of both: the host's changes fill the buffer to 62 bytes
 * while the payload waits; Scroll Lock ends the wait; the statement's two
 * bytes leave the buffer full and the port writes it now.
 */
static const uint8_t image_loot_full_now_once[] = {
	LOOT_POOL(0x1234),
	0xf3, 0xf3, 0xf3, 0xf3,
	LOOT_ON,
	0x04, 0x00,
	0x09, 0xea,
	LOOT_EXFIL,
	0x05, 0x00,
};

/*
 * LOOT_POOL(0x1234)
 * 0x4297 = TRUE
 * EXFIL $V
 * STRING a
 * DELAY 4000
 * 0x4297 = FALSE
 * STRING b
 *
 * The statement's two bytes, the capture on and a delay: the write of the
 * statement is held at the disk while the capture fills the buffer to full.
 */
static const uint8_t image_loot_gated_half[] = {
	LOOT_POOL(0x1234),
	LOOT_ON,
	LOOT_EXFIL,
	0x04, 0x00,
	LOOT_DELAY_4000,
	LOOT_OFF,
	0x05, 0x00,
};
/*
 * LED_OFF
 * 0x4288 = FALSE
 * 0x4289 = FALSE
 * 0x4297 = TRUE
 * STRING a
 * DELAY 1000
 * 0x4297 = FALSE
 * STRING b
 *
 * The LED dark, the injecting category hidden and the exfiltrating gate
 * closed: captured bits open no light.
 */
static const uint8_t image_loot_led_gate[] = {
	0xea, 0xed,
	0xe8, 0x01, 0x88, 0x42, 0x67, 0x42, 0x00, 0x00,
	0xe8, 0x01, 0x89, 0x42, 0x67, 0x42, 0x00, 0x00,
	LOOT_ON,
	0x04, 0x00,
	0x00, 0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0xeb,
	LOOT_OFF,
	0x05, 0x00,
};

/* The reports of the key x: the key down, then its release. */

/* One statement's two bytes of 0x1234, and the two statements of the statement case. */
static const uint8_t loot_one_statement[] = {0x34, 0x12};
static const uint8_t loot_statement_bytes[] = {0x34, 0x12, 0x34, 0x12};

/* The statement's bytes and the captured byte 0x4D, in that order. */
static const uint8_t loot_statement_and_4d[] = {0x34, 0x12, 0x4d};

/* The statement's bytes of the constant TRUE (01 00) and the captured byte 0x4D. */
static const uint8_t loot_true_and_4d[] = {0x01, 0x00, 0x4d};

/* The captured byte 0x4D alone. */
static const uint8_t loot_4d_byte[] = {0x4d};
/* 32 statements of TRUE (01 00), the bytes that fill the scenario's 65-byte buffer. */
static const uint8_t loot_64_true[] = {
	0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
	0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
	0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
	0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
	0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00,
};

/* The byte that a report of both locks on, then both off, makes: 0x55. */
static const uint8_t loot_32_55[] = {
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55,
};
static const uint8_t loot_64_55[] = {
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55,
};
/* The gated statement's two bytes (34 12), then 62 of 0x55: the stayed capture. */
static const uint8_t loot_statement_62_55[] = {
	0x34, 0x12, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55,
};
/* 62 of 0x55, then the statement's two bytes (34 12): the statement left the buffer full. */
static const uint8_t loot_62_55_statement[] = {
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	0x55, 0x55, 0x34, 0x12,
};

/*
 * The loot file holds the @p len bytes of @p expected, read back from the
 * disk's sectors as they are.
 */
static void check_loot(const uint8_t *expected, size_t len)
{
	uint8_t file[1024];
	size_t n = 0U;

	zassert_ok(disk_loot_read(file, sizeof(file), &n), "the volume holds no loot file");
	zassert_equal(n, len, "the loot file holds %zu bytes, not %zu", n, len);
	zassert_mem_equal(file, expected, len, "the loot file holds other bytes");
}

/* The volume holds no loot file. */
static void check_no_loot(void)
{
	uint8_t file[16];
	size_t n;

	zassert_equal(disk_loot_read(file, sizeof(file), &n), -ENOENT,
		      "the volume holds a loot file");
}

/* The card writes to the loot file so far: copies up to @p max of them, oldest first. */
static size_t loot_writes_get(struct host_call *out, size_t max)
{
	struct host_call all[16];
	const size_t n = host_calls(HOST_CALL_CARD_WRITE, all, ARRAY_SIZE(all));
	size_t k = 0U;

	zassert_true(n <= ARRAY_SIZE(all), "%zu card writes", n);
	for (size_t i = 0U; i < n; i++) {
		if (all[i].file == HOST_FILE_LOOT) {
			if (k < max) {
				out[k] = all[i];
			}
			k++;
		}
	}

	return k;
}

/* Waits until at least @p count writes of the loot file have returned, copies them. */
static size_t loot_writes_wait_ms(struct host_call *out, size_t count, int32_t timeout_ms)
{
	struct host_call calls[16];
	size_t n = 0U;

	zassert_true(count <= ARRAY_SIZE(calls));
	(void)WAIT_FOR((n = loot_writes_get(calls, ARRAY_SIZE(calls))) >= count,
		       timeout_ms * USEC_PER_MSEC, k_msleep(1));
	zassert_true(n >= count, "%zu loot writes, not %zu", n, count);
	for (size_t i = 0U; (out != NULL) && (i < count); i++) {
		out[i] = calls[i];
	}

	return n;
}

/* As loot_writes_wait_ms(), waiting up to CALL_RECORD_MS. */
static size_t loot_writes_wait(struct host_call *out, size_t count)
{
	return loot_writes_wait_ms(out, count, CALL_RECORD_MS);
}

/*
 * The host's changes of the lock keys after the first report, which gives no
 * bit: Caps Lock on (0), Num Lock on (1), Caps Lock off (0), Caps Lock on
 * (0), Num Lock off (1), Num Lock on (1), Caps Lock off (0), Num Lock off
 * (1). The bits 0,1,0,0,1,1,0,1 make the byte 0x4D.
 */
static void loot_send_4d(void)
{
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(HID_KBD_LED_NUM_LOCK);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(HID_KBD_LED_NUM_LOCK);
	host_set_leds(0U);
}

/*
 * Sends @p bytes of 0x55: the host's first report (0) must have set Caps Lock
 * and Num Lock off. Each report then changes both locks: turning them on
 * gives the bits 0 (Caps Lock) and 1 (Num Lock), turning them off again the
 * same two, so four reports fill one byte.
 */
static void loot_send_55(size_t bytes)
{
	for (size_t i = 0U; i < (4U * bytes); i++) {
		host_set_leds(((i & 1U) == 0U)
				      ? (HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK)
				      : 0U);
	}
}

/*
 * The statement's two bytes in order: two exfil statements of 0x1234 give
 * loot.bin the four bytes 34 12 34 12, in one append at the look when the
 * flush time has passed, inside the record of a card write.
 */
START_CASE(test_loot_statement, CONFIG_TEST_START_LOOT_STATEMENT)
{
	struct host_call writes[2];

	disk_prepare_volume(true, image_loot_statement, sizeof(image_loot_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the append took another file");
	check_loot(loot_statement_bytes, sizeof(loot_statement_bytes));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * A full buffer is written at once, by the statement that fills it, and
 * drops what comes after while it is full; the port writes the 64 bytes
 * inside the step that fills it.
 */
START_CASE(test_loot_full_buffer, CONFIG_TEST_START_LOOT_FULL_BUFFER)
{
	struct host_call writes[4];
	size_t n;

	disk_prepare_volume(true, image_loot_full_buffer, sizeof(image_loot_full_buffer));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	/* Off: no host is configured, so no look writes and the 32 statements fill the buffer. */
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 0U, "written while off");
	check_no_loot();

	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	n = loot_writes_wait(writes, 1U);
	zassert_equal(n, 1U, "%zu loot writes", n);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the append took another file");
	check_loot(loot_64_true, sizeof(loot_64_true));
	check_marked();
	check_complete(1U, 0U);
}

/*
 * A value that does not fit whole is dropped whole: with the scenario's
 * buffer of 65 bytes, 32 statements fill 64 bytes and the 33rd, finding one
 * free byte, is dropped; when the host configures the presented drive, the
 * look writes the 64 bytes.
 */
START_CASE(test_loot_no_fit, CONFIG_TEST_START_LOOT_NO_FIT)
{
	struct host_call writes[2];

	disk_prepare_volume(true, image_loot_no_fit, sizeof(image_loot_no_fit));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));

	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_loot(loot_64_true, sizeof(loot_64_true));
	check_marked();
	check_complete(1U, 0U);
}

/*
 * The bits from 0x80 first: after the set's first report (no bit), eight
 * changes of Caps Lock and Num Lock make 0x4D. A second write of the same
 * non-zero value between bits, and a second write of 0 after the end, give
 * no bit, no byte and no card call: the file holds one byte.
 */
START_CASE(test_loot_capture_bits, CONFIG_TEST_START_LOOT_CAPTURE_BITS)
{
	struct host_call writes[4];
	const uint8_t expected[] = {0x4d};

	disk_prepare_volume(true, image_loot_capture_bits, sizeof(image_loot_capture_bits));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_send_4d();
	loot_writes_wait_ms(writes, 1U, 4000);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_loot(expected, sizeof(expected));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	/* Nothing after the end of the capture. */
	k_msleep(QUIET_MS);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 1U, "a second loot write");
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Caps before Num in one report: after the first report, one report that
 * turns both locks on gives the Caps bit (0) first, then the Num bit (1);
 * the capture ends with the two bits 0,1 padded with zeros, 0x40.
 */
START_CASE(test_loot_capture_both, CONFIG_TEST_START_LOOT_CAPTURE_BOTH)
{
	struct host_call writes[2];
	const uint8_t expected[] = {0x40};

	disk_prepare_volume(true, image_loot_capture_delay, sizeof(image_loot_capture_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	loot_writes_wait(writes, 1U);
	check_loot(expected, sizeof(expected));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * Scroll gives no bit and ends its wait: after the first report and a Caps
 * Lock change (a 0 bit), a Scroll Lock change made with Caps Lock still on
 * ends the wait and gives no bit; the capture's byte has only the one bit,
 * padded to 0x00.
 */
START_CASE(test_loot_capture_scroll, CONFIG_TEST_START_LOOT_CAPTURE_SCROLL)
{
	struct host_call writes[2];
	const uint8_t expected[] = {0x00};
	int64_t at;

	disk_prepare_volume(true, image_loot_capture_scroll, sizeof(image_loot_capture_scroll));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK);
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_SCROLL_LOCK);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	loot_writes_wait(writes, 1U);
	check_loot(expected, sizeof(expected));
	check_complete(0U, 0U);
}

/*
 * A short last byte: five bits 1,0,1,1,0 then the end: padded with zeros in
 * its low three bits, 0b10110 -> 0xB0.
 */
START_CASE(test_loot_capture_short, CONFIG_TEST_START_LOOT_CAPTURE_SHORT)
{
	struct host_call writes[2];
	const uint8_t expected[] = {0xb0};

	disk_prepare_volume(true, image_loot_capture_delay, sizeof(image_loot_capture_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);                                                      /* first report */
	host_set_leds(HID_KBD_LED_NUM_LOCK);                                    /* Num 1 */
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);            /* Caps 0 */
	host_set_leds(HID_KBD_LED_CAPS_LOCK);                                   /* Num 1 */
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);            /* Num 1 */
	host_set_leds(HID_KBD_LED_NUM_LOCK);                                    /* Caps 0 */
	loot_writes_wait(writes, 1U);
	check_loot(expected, sizeof(expected));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 0U);
}

/*
 * No write without a configured host: a statement made while the device is
 * off writes nothing; the drive alone is presented and configured, and the
 * look that finds it configured writes the bytes.
 */
START_CASE(test_loot_no_host, CONFIG_TEST_START_LOOT_NO_HOST)
{
	struct host_call writes[2];

	disk_prepare_volume(true, image_loot_no_host, sizeof(image_loot_no_host));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	k_msleep(LOOT_FLUSH_SHORT_MS + LATE_MS);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 0U, "written before the host");
	check_no_loot();

	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_loot(loot_64_true, 2U);
	check_marked();
	check_complete(1U, 0U);
}

/*
 * The write within the flush time under the keyboard alone: a statement
 * makes no card call at the statement (the bytes are not due), the runner
 * sleeps to the flush time of 200 ms, and the look then writes them.
 */
START_CASE(test_loot_flush_time, CONFIG_TEST_START_LOOT_FLUSH_TIME)
{
	struct host_call writes[2];
	int64_t submitted;

	disk_prepare_volume(true, image_loot_flush_time, sizeof(image_loot_flush_time));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	submitted = host_first_submit_ms(host_first_config_ms());
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 0U,
		      "written at the statement");
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	TC_PRINT("first report submitted at %lld ms, the loot written at %lld ms\n", submitted,
		 writes[0].called_ms);
	zassert_true(writes[0].called_ms >= (submitted + LOOT_FLUSH_SHORT_MS - LATE_MS),
		     "written %lld ms after the report", writes[0].called_ms - submitted);
	zassert_true(writes[0].called_ms <=
			     (submitted + LOOT_FLUSH_SHORT_MS + LATE_MS +
			      2 * k_ticks_to_ms_ceil32(1)),
		     "written %lld ms after the report", writes[0].called_ms - submitted);
	check_loot(loot_one_statement, sizeof(loot_one_statement));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Under a lent drive the write at the capture's end enters the same set
 * again: the wait for a pause, the withdraw, the card call, the removal, the
 * detach time, the lend, the presentation and the wait for the host; the
 * file holds the byte.
 */
START_CASE(test_loot_lent_end, CONFIG_TEST_START_LOOT_LENT_END)
{
	struct host_call presents[2];
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	const uint8_t expected[] = {0x4d};
	int64_t joined;

	disk_prepare_volume(true, image_loot_lent_end, sizeof(image_loot_lent_end));
	disk_set_init(0, 0, true);
	flow_start_kept();

	/* The lent statement's closing opens with the same steps as check_lent_statement(). */
	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	/* The capture's bits arrive in the delay; the capture's end enters the same set again. */
	loot_send_4d();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	zassert_equal(card.functions, PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE,
		      "set 0x%x presented at the card call", card.functions);
	zassert_true(card.called_ms >= withdraw.returned_ms,
		     "the card call came before the withdraw");
	zassert_true(removal.called_ms >= card.returned_ms,
		     "removed before the card call returned");
	check_loot(expected, sizeof(expected));

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	calls_get(HOST_CALL_PRESENT, presents, 2U);
	zassert_true(presents[1].lent && (presents[1].called_ms >= lend.returned_ms),
		     "the card was not lent before the presentation");
	zassert_equal(host_first_submit_ms(quiet.called_ms), -1,
		      "a report went out before the new configuration");

	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_prompt(joined);
	check_marked();
	check_complete(0U, 1U);
}

START_CASE(test_loot_write_in_flight, CONFIG_TEST_START_LOOT_WRITE_IN_FLIGHT)
{
	struct host_call writes[4];
	int64_t at;

	disk_prepare_volume(true, image_loot_write_in_flight,
			    sizeof(image_loot_write_in_flight));
	disk_set_init(0, 0, true);
	/* The flow writes nothing else: the disk's first write is the loot's. */
	disk_set_write_gate(1U);
	flow_start_kept();

	check_identity_default();
	host_set_leds(0U);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	/* The statement's bytes are due at the flush time; the write is held. */
	zassert_true(WAIT_FOR(disk_writes() >= 1U, 3000 * USEC_PER_MSEC, k_msleep(1)),
		     "the loot write did not begin");
	loot_send_4d();
	disk_open_write_gate();
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the write took another file");
	/* A byte arrived during the call: the byte 0x4D was captured and stays. */
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_SCROLL_LOCK);
	check_went_on(reports_b, ARRAY_SIZE(reports_b), at);
	loot_writes_wait(writes, 2U);
	check_card_call(&writes[1], PNP_CARD_OK);
	check_loot(loot_statement_and_4d, sizeof(loot_statement_and_4d));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Arming by the button's default action with two bytes pending from the
 * keyboard alone: the leave's flush writes them before the armed drive is
 * presented and lent.
 */
START_CASE(test_loot_arm_keyboard, CONFIG_TEST_START_LOOT_ARM_KEYBOARD)
{
	struct host_call writes[2];
	int64_t pressed;
	int64_t removed;

	disk_prepare_volume(true, image_loot_arm_keyboard, sizeof(image_loot_arm_keyboard));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	/* The EXFIL runs after the 500 ms delay that follows a. */
	k_sleep(K_MSEC(500 + LATE_MS));
	zassert_true(start_write_pending(), "the statement is not pending");
	pressed = press();
	removed = check_button_armed(PNP_START_ERROR_NONE, 1U);
	check_armed_at_once(pressed, removed);
	TC_PRINT("pressed at %lld ms, the set removed at %lld ms\n", pressed, removed);
	calls_get(HOST_CALL_CARD_WRITE, &writes[0], 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the write took another file");
	zassert_true(writes[0].returned_ms <= removed, "written after the set left");
	check_loot(loot_one_statement, sizeof(loot_one_statement));
	check_marked();
}

/*
 * Arming from the drive alone, presented and lent, with the payload's two
 * bytes pending: the armed set is entered again, its leave writes the bytes
 * between the withdraw and the removal, and the drive comes back with the
 * medium.
 */
START_CASE(test_loot_arm_drive, CONFIG_TEST_START_LOOT_ARM_DRIVE)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	int64_t pressed;

	disk_prepare_volume(true, image_loot_arm_drive, sizeof(image_loot_arm_drive));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	/* The payload's wait ends once the hold-off has passed; EXFIL runs 500 ms later. */
	k_sleep(K_TIMEOUT_ABS_MS(host_config_ms() + HOLD_OFF_MS + 500 + LATE_MS));
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "a look wrote under the lent drive");
	zassert_true(start_write_pending(), "the statement is not pending");

	pressed = press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the drive did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the loot was not written between the withdraw and the removal");
	zassert_between_inclusive(quiet.called_ms - pressed, 0, LATE_MS,
				  "the pause began %lld ms late", quiet.called_ms - pressed);
	check_loot(loot_one_statement, sizeof(loot_one_statement));
	check_marked();

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	zassert_equal(lend.caller, HOST_CALLER_FLOW, "the worker lent");
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 1U, "a second loot write");
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
}

/*
 * Arming from the drive alone, presented and lent, with two bytes pending and
 * the bus suspended: the predicate does not hold, arming drops the bytes and
 * logs them, and the host keeps the drive. Once the bus resumes nothing is
 * written: an armed device never takes the card back.
 */
START_CASE(test_loot_arm_drop, CONFIG_TEST_START_LOOT_ARM_DROP)
{
	struct host_call lend;

	disk_prepare_volume(true, image_loot_arm_drop, sizeof(image_loot_arm_drop));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	check_first_lend();
	host_suspend();
	k_sleep(K_TIMEOUT_ABS_MS(host_config_ms() + HOLD_OFF_MS + 500 + LATE_MS));
	zassert_true(start_write_pending(), "the statement is not pending");
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "still lent, yet a write");
	(void)press();

	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(pnp_drive_is_lent(), "the host lost the drive");
	zassert_false(start_write_pending(), "arming left the loot pending");
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "the loot was written");
	check_no_loot();
	host_resume();
	k_msleep(DRIVE_LOOK_MS + LATE_MS);
	zassert_equal(host_calls(HOST_CALL_CARD_WRITE, NULL, 0U), 0U, "written after arming");
	zassert_equal(host_calls(HOST_CALL_LEND, NULL, 0U), 1U, "the card was lent again");
	check_no_loot();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	lend_latest(&lend);
	check_drive_down(0U, 0U, 1U);
}

/*
 * A write that changes nothing does nothing: a second write of the same
 * non-zero value between bits gives no bit, and a second write of 0 after the
 * capture ended gives no byte and no card call. The file holds the one byte
 * 0x4D.
 */
START_CASE(test_loot_repeat_write, CONFIG_TEST_START_LOOT_REPEAT_WRITE)
{
	struct host_call writes[4];
	const uint8_t expected[] = {0x4d};

	disk_prepare_volume(true, image_loot_repeat_write, sizeof(image_loot_repeat_write));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_send_4d();
	loot_writes_wait(writes, 1U);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 1U, "more than one loot write");
	check_loot(expected, sizeof(expected));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	k_msleep(QUIET_MS);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 1U,
		      "a write after the repeat 0");
	check_complete(0U, 0U);
}

/*
 * An owed lend makes the bytes due: a leading OFF, a statement's two bytes,
 * then the drive alone presented without a lend; the look that finds it
 * configured writes the bytes before it lends the card.
 */
START_CASE(test_loot_owed_lend, CONFIG_TEST_START_LOOT_DUE_OWED_LEND)
{
	struct host_call writes[2];
	struct host_call lend;

	disk_prepare_volume(true, image_loot_owed_lend, sizeof(image_loot_owed_lend));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);

	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_loot(loot_64_true, 2U);
	check_marked();
	lend_wait(1U, 1000, &lend);
	zassert_true(lend.called_ms >= writes[0].returned_ms, "lent before the write returned");
	check_medium();
	check_complete(1U, 0U);
}

/*
 * A capture that ends with no byte pending: the write of 0 makes no card
 * call, and no loot.bin appears.
 */
START_CASE(test_loot_end_empty, CONFIG_TEST_START_LOOT_END_EMPTY)
{
	struct host_call writes[2];

	disk_prepare_volume(true, image_loot_end_empty, sizeof(image_loot_end_empty));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	k_msleep(QUIET_MS);
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 0U, "a loot write was made");
	check_no_loot();
	check_complete(0U, 0U);
}

/*
 * A capture left on at the payload's end still captures: the host changes a
 * lock after the end, the bit is captured, and the looks after the end write
 * their byte when it is due.
 */
START_CASE(test_loot_after_end, CONFIG_TEST_START_LOOT_AFTER_END)
{
	struct host_call writes[2];

	disk_prepare_volume(true, image_loot_after_end, sizeof(image_loot_after_end));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	/*
	 * After the end the runner waits on the event object; a lock report
	 * posts the events bit, which wakes it for a look. Eight changes make a
	 * byte, which the looks after the end write when it is due.
	 */
	loot_send_4d();
	loot_writes_wait_ms(writes, 1U, 3000);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_4d_byte, sizeof(loot_4d_byte));
	check_marked();
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, 0);
}

/*
 * The stored bytes do not count as host activity: the payload writes the
 * storage time-out long (10 s) and a capture ends under the lent drive, whose
 * write leaves the time left running from the write of the time-out and does
 * not change the activity flag's value between the reads around it.
 */
START_CASE(test_loot_storage_activity, CONFIG_TEST_START_LOOT_STORAGE_ACTIVITY)
{
	struct host_call presents[2];
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	const uint8_t expected[] = {0x4d};
	uint16_t left_before;
	uint16_t left_after;
	int64_t written;
	int64_t joined;

	disk_prepare_volume(true, image_loot_storage_activity,
			    sizeof(image_loot_storage_activity));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	host_drive_lun(&lun);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	/* The payload writes the time-out once the hold-off has passed. */
	written = host_config_ms() + HOLD_OFF_MS;
	left_before = storage_left();
	zassert_true(left_before > 9000U, "%u ms left", left_before);

	/* The capture's end, under the lent drive, writes the byte with the set entered again. */
	loot_send_4d();
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	left_after = storage_left();
	TC_PRINT("%u ms left before the write at %lld ms, %u ms after it returned at %lld ms\n",
		 left_before, card.called_ms, left_after, card.returned_ms);
	zassert_true(left_after <= left_before, "%u ms left after the write", left_after);
	zassert_true(left_after > 0U, "the countdown ran out: the write reloaded it");
	zassert_between_inclusive(left_after, 10000 - (k_uptime_get() - written) - LATE_MS,
				  10000, "%u ms left", left_after);
	check_loot(expected, sizeof(expected));

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	calls_get(HOST_CALL_PRESENT, presents, 2U);
	zassert_true(presents[1].lent && (presents[1].called_ms >= lend.returned_ms),
		     "the card was not lent before the presentation");

	host_configure();
	zassert_true(pnp_usb_keyboard_ready(&joined), "the keyboard is not configured");
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_marked();
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_drive_down(0U, 1U, 1U);
}

/*
 * The wait's loop ends with a capture on: a leading OFF, the capture on and a
 * statement's value (two bytes pending), then the set of the keyboard and the
 * drive, presented without a lend and owing it. The host configures it; the
 * look that finds it configured makes a loot call whose initialisation is
 * slow, and during it the host sends the first report (no bit) and eight
 * lock changes (0x4D). The look again that the wait makes after the call
 * writes no loot bytes; the wait returns after the hold-off; the run loop's
 * look writes the stayed byte and lends; the report of x comes after.
 */
START_CASE(test_loot_wait_loop, CONFIG_TEST_START_LOOT_WAIT_LOOP)
{
	struct host_call writes[4];
	int64_t gap;
	size_t n;

	disk_prepare_volume(true, image_loot_wait_loop, sizeof(image_loot_wait_loop));
	disk_set_init(0, 0, true);
	/* The start's read is the first initialisation, the look's loot call the second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));

	/* The look's loot call is slow past the hold-off; the host sends its changes during it. */
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 2000 * USEC_PER_MSEC, k_msleep(1)),
		     "the look's loot call did not begin");
	loot_send_4d();
	zassert_true(WAIT_FOR((n = loot_writes_get(writes, ARRAY_SIZE(writes))) >= 1U,
			      (PAST_HOLD_INIT_MS + 2000) * USEC_PER_MSEC, k_msleep(1)),
		     "the loot call did not return");
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the write took another file");

	/* The report of x comes after the wait's hold-off; meanwhile the stayed byte is written. */
	check_typed(reports_x, ARRAY_SIZE(reports_x));
	loot_writes_wait(writes, 2U);
	check_card_call(&writes[1], PNP_CARD_OK);
	zassert_equal(writes[1].file, HOST_FILE_LOOT, "the write took another file");
	zassert_true(writes[1].called_ms >= writes[0].returned_ms, "the second write came first");
	/*
	 * Between the slow call's return and the second loot call there are two
	 * looks: the look again, which makes no call, and the run loop's look,
	 * which writes the stayed byte and lends.
	 */
	n = host_looks(writes[0].returned_ms, writes[1].called_ms, &gap);
	TC_PRINT("%zu looks between the slow call's return at %lld ms and the second call at "
		 "%lld ms\n", n, writes[0].returned_ms, writes[1].called_ms);
	zassert_true(n >= 2U, "%zu looks between the calls", n);
	check_loot(loot_true_and_4d, sizeof(loot_true_and_4d));
	check_marked();
	check_complete(1U, 0U);
}

/*
 * The LED category with its gate and its tail: each captured bit opens the
 * exfiltrating category (green, 10 Hz); the tail closes it 200 ms after the
 * last bit; the gate 0x4289 hides it; the statement and the write of 0 do
 * not open it. LED_OFF turns the payload's colour off, and the injecting
 * category is hidden by its flag so that only the capture's bits and their
 * tail light the LED.
 */
START_CASE(test_loot_led, CONFIG_TEST_START_LOOT_LED)
{
	struct host_call writes[2];
	int64_t since;
	int64_t at;

	disk_prepare_volume(true, image_loot_led, sizeof(image_loot_led));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	/* The statement and a delay: the LED is dark, and no bit opened the category. */
	at = host_first_submit_ms(since);
	k_sleep(K_TIMEOUT_ABS_MS(at + 100 + LATE_MS));
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_GREEN, at + LATE_MS), -1,
		      "the statement or the delay lit the LED");
	/* A captured bit opens the category: green in 10 Hz blinks (a period of 100 ms). */
	host_set_leds(0U);
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	k_sleep(K_TIMEOUT_ABS_MS(at + EXFIL_TAIL_MS + LATE_MS));
	zassert_true(fake_led_first_on(PNP_STATUS_LED_GREEN, at) >= 0,
		     "no green after the captured bit");
	check_led_blink(PNP_STATUS_LED_GREEN, at, at + EXFIL_TAIL_MS + LATE_MS, 100U, 2U);
	/* The tail ends 200 ms after the last bit, and the capture's end does not open it again. */
	loot_writes_wait_ms(writes, 1U, 3000);
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	k_msleep(EXFIL_TAIL_MS + LATE_MS);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_GREEN,
					 k_uptime_get() - QUIET_MS + LATE_MS),
		      -1, "the capture's end lit the LED");
	check_end(PNP_STATUS_LED_OFF, 0U, 0U);
}

/*
 * The record of a card write around the append: the record is valid at the
 * disk write of loot.bin and clear when the card call returns; a start that
 * finds the record valid arms as for the payload file's write.
 */
START_CASE(test_loot_record, CONFIG_TEST_START_LOOT_RECORD)
{
	disk_prepare_volume(true, image_loot_statement, sizeof(image_loot_statement));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_writes_wait(NULL, 1U);
	check_marked();
	zassert_true(disk_marked_writes() > 0U, "no marked write of the disk");
	check_complete(0U, 0U);
}


/*
 * A failing append: the statement's two bytes are due at the flush time, the
 * disk write fails, the bytes are gone, no second attempt follows at a later
 * look, and the payload goes on with b.
 */
START_CASE(test_loot_write_fails, CONFIG_TEST_START_LOOT_WRITE_FAILS)
{
	struct host_call writes[2];
	int64_t end;
	int64_t gap;

	disk_prepare_volume(true, image_loot_write_fails, sizeof(image_loot_write_fails));
	disk_set_init(0, 0, true);
	/* The flow writes nothing else: the disk's first write is the loot's. */
	disk_set_write_fail(1U, -EIO);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_FAILED);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the append took another file");
	{
		uint8_t file[16];
		size_t len = 0U;

		zassert_ok(disk_loot_read(file, sizeof(file), &len),
			   "the failed append left no file");
		zassert_equal(len, 0U, "the failed append left %zu bytes", len);
	}
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	end = check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_true(host_looks(writes[0].returned_ms, end, &gap) > 0U, "no look after the write");
	zassert_equal(loot_writes_get(writes, ARRAY_SIZE(writes)), 1U, "the append was made again");
	{
		uint8_t file[16];
		size_t len = 0U;

		zassert_ok(disk_loot_read(file, sizeof(file), &len), "the loot file was removed");
		zassert_equal(len, 0U, "a later append left %zu bytes", len);
	}
	check_marked();
	check_complete(0U, 0U);
}


/*
 * A call earlier in the same flush that found no card skips the loot call: a
 * hide and the statement's bytes go in one flush, the removal's card call
 * fails with no card, and the loot's bytes are dropped without a call.
 */
START_CASE(test_loot_no_card_earlier, CONFIG_TEST_START_LOOT_NO_CARD_EARLIER)
{
	struct host_call removal;

	disk_prepare_volume(true, image_loot_flush_hide, sizeof(image_loot_flush_hide));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, -ENODEV, 0);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	(void)removal;
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_NO_CARD);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "a loot call was made");
	check_file(image_loot_flush_hide, sizeof(image_loot_flush_hide));
	check_no_loot();
	check_no_write();
	check_complete(0U, 0U);
}

/*
 * A suspend during the payload file's card call of a flush that also holds
 * loot bytes: the predicate is asked again before the loot call and says no,
 * so no loot call is made and the bytes stay; after the resume the loot bytes
 * are written.
 */
START_CASE(test_loot_reask, CONFIG_TEST_START_LOOT_REASK)
{
	struct host_call removal;
	struct host_call writes[2];
	int64_t resumed;

	disk_prepare_volume(true, image_loot_flush_hide, sizeof(image_loot_flush_hide));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, 0, PAST_HOLD_INIT_MS);
	flow_start_kept();

	check_identity_default();
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 2000 * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not begin");
	host_suspend();
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not return");
	k_msleep(SUSPEND_SHORT_MS);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "a loot call while suspended");
	check_no_loot();

	resumed = k_uptime_get();
	host_resume();
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_true(writes[0].called_ms >= resumed, "the loot was written before the resume");
	check_loot(loot_statement_bytes, 2U);
	check_no_file();
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_OK);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Half full is a due reason on its own: with the capture on and the host's
 * changes filling the buffer to half (32 bytes of 0x55) in the payload's
 * delay, the look's flush writes them without waiting the flush time, and
 * the capture's end writes nothing more.
 */
START_CASE(test_loot_half_full, CONFIG_TEST_START_LOOT_HALF_FULL)
{
	struct host_call writes[2];
	int64_t at;

	disk_prepare_volume(true, image_loot_half_full, sizeof(image_loot_half_full));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	host_set_leds(0U);
	loot_send_55(31U);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "written before half full");
	/*
	 * The 32nd byte makes the buffer half full: two more reports of both
	 * locks give four bits, then two reports of none four more. The scenario
	 * sets the flush time to 60 s, so a write that came at the flush time
	 * would be far away; the half-full rule writes it within a few tens of
	 * milliseconds of the last report.
	 */
	at = k_uptime_get();
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(0U);
	loot_writes_wait_ms(writes, 1U, 500);
	check_card_call(&writes[0], PNP_CARD_OK);
	zassert_true(writes[0].called_ms < at + 200, "waited %lld ms",
		     writes[0].called_ms - at);
	check_loot(loot_32_55, sizeof(loot_32_55));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_marked();
	check_complete(0U, 0U);
}

/*
 * The runner sleeps without a deadline on an empty buffer and wakes at the
 * first byte: with the capture on and the buffer empty during a delay of
 * 3 s, the looks are the sparse ones of the test's own waits; a captured
 * first byte posts the events bit and the look wakes at once (the deadline of
 * the flush time then runs and the capture's end writes the byte).
 */
START_CASE(test_loot_sleep_wake, CONFIG_TEST_START_LOOT_SLEEP_WAKE)
{
	struct host_call writes[2];
	int64_t quiet;
	int64_t sent;
	int64_t gap;

	disk_prepare_volume(true, image_loot_sleep_wake, sizeof(image_loot_sleep_wake));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	quiet = k_uptime_get();
	k_msleep(800);
	/* The delay alone: the flow looks when its own wake of the delay comes. */
	zassert_true(host_looks(quiet, k_uptime_get(), &gap) <= 2U,
		     "%zu looks inside the delay", host_looks(quiet, k_uptime_get(), &gap));

	host_set_leds(0U);
	sent = k_uptime_get();
	/* Eight Caps Lock changes make the byte 0x00, which posts the runner's wake. */
	for (size_t i = 0U; i < 8U; i++) {
		host_set_leds(((i & 1U) == 0U) ? HID_KBD_LED_CAPS_LOCK : 0U);
	}
	zassert_true(WAIT_FOR(host_looks(sent, k_uptime_get(), &gap) > 0U,
			      100 * USEC_PER_MSEC, k_msleep(1)),
		     "no look at the captured byte");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	loot_writes_wait_ms(writes, 1U, 2500);
	check_card_call(&writes[0], PNP_CARD_OK);
	{
		const uint8_t expected[] = {0x00};

		check_loot(expected, sizeof(expected));
	}
	check_marked();
	check_complete(0U, 0U);
}

/*
 * Bytes pending with no configured host give no deadline and no spin: the
 * statement while the device is off leaves two bytes that wait through a
 * delay of 1000 ms with no look at the flush time of 200 ms and no card call;
 * at the presentation and the configuration the look writes them.
 */
START_CASE(test_loot_no_host_deadline, CONFIG_TEST_START_LOOT_NO_HOST_DEADLINE)
{
	struct host_call writes[2];
	int64_t quiet;
	int64_t gap;

	disk_prepare_volume(true, image_loot_no_host_deadline,
			    sizeof(image_loot_no_host_deadline));
	disk_set_init(0, 0, true);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	quiet = k_uptime_get();
	k_msleep(LOOT_FLUSH_SHORT_MS + 250);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "written with no host");
	zassert_true(host_looks(quiet, k_uptime_get(), &gap) <= 2U,
		     "%zu looks in the delay", host_looks(quiet, k_uptime_get(), &gap));
	check_no_loot();

	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_loot(loot_true_and_4d, 2U);
	check_marked();
	check_complete(1U, 0U);
}

/*
 * The gate 0x4289 hides the exfiltrating category: with the gate closed and
 * the payload's colour off, a captured bit lights nothing, and the capture's
 * end still writes the byte.
 */
START_CASE(test_loot_led_gate, CONFIG_TEST_START_LOOT_LED_GATE)
{
	struct host_call writes[2];
	int64_t since;
	int64_t at;

	disk_prepare_volume(true, image_loot_led_gate, sizeof(image_loot_led_gate));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	zassert_true(pnp_usb_keyboard_ready(&since), "the keyboard is not configured");
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	at = host_first_submit_ms(since);
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_CAPS_LOCK | HID_KBD_LED_NUM_LOCK);
	host_set_leds(HID_KBD_LED_NUM_LOCK);
	k_msleep(150 + LATE_MS);
	zassert_equal(fake_led_first_on(PNP_STATUS_LED_GREEN, at + LATE_MS), -1,
		      "green with the gate closed");
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	loot_writes_wait(writes, 1U);
	check_card_call(&writes[0], PNP_CARD_OK);
	{
		const uint8_t expected[] = {0x40};

		check_loot(expected, sizeof(expected));
	}
	check_end(PNP_STATUS_LED_OFF, 0U, 0U);
}

/*
 * A call earlier in the same flush that found no card at all, while the
 * predicate no longer holds: the earlier call's status decides first, so
 * the loot's bytes are dropped without a call and are not kept for later.
 */
START_CASE(test_loot_no_card_suspend, CONFIG_TEST_START_LOOT_NO_CARD_SUSPEND)
{
	struct host_call removal;
	int64_t resumed;

	disk_prepare_volume(true, image_loot_flush_hide, sizeof(image_loot_flush_hide));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, -ENODEV, PAST_HOLD_INIT_MS);
	flow_start_kept();

	check_identity_default();
	zassert_true(WAIT_FOR(disk_inits() >= 2U, 2000 * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not begin");
	host_suspend();
	zassert_true(WAIT_FOR(host_calls(HOST_CALL_CARD_REMOVE, NULL, 0U) >= 1U,
			      (PAST_HOLD_INIT_MS + 1000) * USEC_PER_MSEC, k_msleep(1)),
		     "the removal did not return");
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_NO_CARD);
	k_msleep(SUSPEND_SHORT_MS);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "a loot call was made");

	resumed = k_uptime_get();
	host_resume();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	k_msleep(QUIET_MS);
	{
		int64_t gap;

		zassert_true(host_looks(resumed, k_uptime_get(), &gap) > 0U,
			     "no look after the resume");
	}
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "the loot was written after the resume");
	check_no_loot();
	check_file(image_loot_flush_hide, sizeof(image_loot_flush_hide));
	check_no_write();
	check_complete(0U, 0U);
}

/*
 * Under the lent set of both, the host's changes fill the buffer to full
 * while the payload waits: the run loop writes it between two steps by
 * entering the set again, and the capture goes on after the new
 * presentation (its first report gives no bit, the next changes do).
 */
START_CASE(test_loot_full_lent, CONFIG_TEST_START_LOOT_FULL_LENT)
{
	struct host_call presents[4];
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;
	const uint8_t expected[128] = {
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
		0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55,
	};

	disk_prepare_volume(true, image_loot_full_lent, sizeof(image_loot_full_lent));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	/* The first batch: the buffer fills, and the run loop enters the set again. */
	host_set_leds(0U);
	loot_send_55(64U);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the loot was not written between the withdraw and the removal");
	check_loot(expected, 64U);

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();

	/* The capture goes on after the new presentation: first report, then 64 more bytes. */
	host_set_leds(0U);
	loot_send_55(64U);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave again");
	{
		struct host_call q2;
		struct host_call w2;
		struct host_call c2;
		struct host_call r2;

		calls_get(HOST_CALL_QUIET, &q2, 2U);
		calls_get(HOST_CALL_WITHDRAW, &w2, 2U);
		calls_get(HOST_CALL_CARD_WRITE, &c2, 2U);
		calls_get(HOST_CALL_REMOVE, &r2, 2U);
		check_leave(&q2, &w2, &r2);
		check_card_call(&c2, PNP_CARD_OK);
		zassert_equal(c2.file, HOST_FILE_LOOT, "the second write took another file");
		zassert_true((c2.called_ms >= w2.returned_ms) &&
				     (r2.called_ms >= c2.returned_ms),
			     "the second write came outside the leave");
	}
	check_loot(expected, sizeof(expected));
	host_attach(&desc);
	check_desc_default();
	lend_wait(3U, 1000, &lend);
	calls_get(HOST_CALL_PRESENT, presents, 3U);
	zassert_true(presents[2].lent, "the card was not lent at the third presentation");
	host_configure();
	host_drive_lun(&lun);
	check_medium();
	/* Scroll Lock ends the payload's wait; the capture stays on, the byte holds no bit. */
	host_set_leds(0U);
	host_set_leds(HID_KBD_LED_SCROLL_LOCK);
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	check_complete(0U, 2U);
}

/*
 * The "full now" flag carried out during a delay of the payload: under the
 * lent set of both the capture fills the buffer in the delay, the run loop
 * wakes and enters the set again, and the drive comes back lent.
 */
START_CASE(test_loot_full_now_delay, CONFIG_TEST_START_LOOT_FULL_NOW_DELAY)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;

	disk_prepare_volume(true, image_loot_full_now_delay, sizeof(image_loot_full_now_delay));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	host_set_leds(0U);
	loot_send_55(64U);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_64_55, sizeof(loot_64_55));

	host_attach(&desc);
	check_desc_default();
	{
		struct host_call lend;

		lend_wait(2U, 1000, &lend);
		check_lend_first(&lend, removal.returned_ms);
	}
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	/* The delay goes on; at its end the capture ends with nothing pending, then b. */
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(loot_writes_get(NULL, 0U), 1U, "a second loot write");
	check_marked();
	check_complete(0U, 1U);
}

/*
 * The "full now" flag carried out after the payload's end, while the endless
 * wait looks after each wake, with the capture still on.
 */
START_CASE(test_loot_full_now_end, CONFIG_TEST_START_LOOT_FULL_NOW_END)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;

	disk_prepare_volume(true, image_loot_full_now_end, sizeof(image_loot_full_now_end));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	host_set_leds(0U);
	loot_send_55(64U);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_64_55, sizeof(loot_64_55));

	host_attach(&desc);
	check_desc_default();
	{
		struct host_call lend;

		lend_wait(2U, 1000, &lend);
		check_lend_first(&lend, removal.returned_ms);
	}
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_marked();
	check_complete(0U, 1U);
}

/*
 * The "full now" flag carried out while a handler runs after the payload's
 * end: the handler branch calls run(), which looks and calls loot_now()
 * first; the handler's delay holds the host's changes.
 */
START_CASE(test_loot_full_now_handler, CONFIG_TEST_START_LOOT_FULL_NOW_HANDLER)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	int64_t pressed;

	disk_prepare_volume(true, image_loot_full_now_handler, sizeof(image_loot_full_now_handler));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);

	pressed = press();
	check_state(PNP_START_RUNNING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_typed(reports_b, ARRAY_SIZE(reports_b));

	host_set_leds(0U);
	loot_send_55(64U);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	(void)pressed;
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_64_55, sizeof(loot_64_55));

	host_attach(&desc);
	check_desc_default();
	{
		struct host_call lend;

		lend_wait(2U, 1000, &lend);
		check_lend_first(&lend, removal.returned_ms);
	}
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_state(PNP_START_COMPLETE, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	check_marked();
	check_complete(0U, 1U);
}

/*
 * A request for arming pending in the look that takes the "full now" flag:
 * the flag is cleared and no write is made by it; the arming carries the
 * pending bytes by its own rule (the leave's write between the withdraw and
 * the removal), and the armed drive stays lent.
 */
START_CASE(test_loot_full_now_arm, CONFIG_TEST_START_LOOT_FULL_NOW_ARM)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;

	disk_prepare_volume(true, image_loot_full_now_arm, sizeof(image_loot_full_now_arm));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	host_set_leds(0U);
	loot_send_55(64U);
	(void)press();
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, STATE_WAIT_MS);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	zassert_true((card.called_ms >= withdraw.returned_ms) &&
			     (removal.called_ms >= card.returned_ms),
		     "the loot was not written between the withdraw and the removal");
	check_loot(loot_64_55, sizeof(loot_64_55));

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	host_configure();
	check_interfaces(classes_drive, ARRAY_SIZE(classes_drive));
	host_drive_lun(&lun);
	check_medium();
	zassert_true(pnp_drive_is_lent(), "the host lost the drive");
	zassert_equal(loot_writes_get(NULL, 0U), 1U, "a second loot write");
	check_state(PNP_START_ARMING, PNP_START_ERROR_NONE, 0);
	check_drive_down(0U, 1U, 1U);
}

/*
 * The capture fills the buffer and the port's own write (a statement that
 * leaves it full) writes it first: the flag is cleared by the take, the run
 * loop finds nothing pending and makes no call, so under the lent drive
 * there is one new connection, not two.
 */
START_CASE(test_loot_full_now_once, CONFIG_TEST_START_LOOT_FULL_NOW_ONCE)
{
	struct host_call withdraw;
	struct host_call removal;
	struct host_call quiet;
	struct host_call card;
	struct host_call lend;

	disk_prepare_volume(true, image_loot_full_now_once, sizeof(image_loot_full_now_once));
	disk_set_init(0, 0, true);
	flow_start_kept();

	check_identity_default();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	check_first_lend();
	check_typed(reports_a, ARRAY_SIZE(reports_a));

	/* 62 bytes captured, then Scroll Lock ends the wait and the statement fills the buffer. */
	host_set_leds(0U);
	loot_send_55(62U);
	host_set_leds(HID_KBD_LED_SCROLL_LOCK);
	zassert_ok(host_wait_removed(K_SECONDS(3)), "the set did not leave");
	/* The new connection comes once: a second would remove the set again. */
	k_msleep(QUIET_MS);
	zassert_equal(host_calls(HOST_CALL_REMOVE, NULL, 0U), 1U, "a second connection");
	calls_get(HOST_CALL_QUIET, &quiet, 1U);
	calls_get(HOST_CALL_WITHDRAW, &withdraw, 1U);
	calls_get(HOST_CALL_CARD_WRITE, &card, 1U);
	calls_get(HOST_CALL_REMOVE, &removal, 1U);
	check_leave(&quiet, &withdraw, &removal);
	check_card_call(&card, PNP_CARD_OK);
	zassert_equal(card.file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_62_55_statement, sizeof(loot_62_55_statement));

	host_attach(&desc);
	check_desc_default();
	lend_wait(2U, 1000, &lend);
	check_lend_first(&lend, removal.returned_ms);
	host_configure();
	check_interfaces(classes_both, ARRAY_SIZE(classes_both));
	host_drive_lun(&lun);
	check_medium();
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(loot_writes_get(NULL, 0U), 1U, "a second loot write");
	check_marked();
	check_complete(0U, 1U);
}

/*
 * The capture filling the buffer during a gated write: the statement's write
 * is held at the disk while the host's changes fill the buffer to full (the
 * bytes in flight still count); when the call returns the "full now" flag is
 * cleared, the first append holds the statement's two bytes, and the stayed
 * bytes are written by the next look's flush.
 */
START_CASE(test_loot_gated_half, CONFIG_TEST_START_LOOT_GATED_HALF)
{
	struct host_call writes[4];

	disk_prepare_volume(true, image_loot_gated_half, sizeof(image_loot_gated_half));
	disk_set_init(0, 0, true);
	/* The flow writes nothing else: the disk's first write is the loot's. */
	disk_set_write_gate(1U);
	flow_start_kept();

	check_identity_default();
	host_set_leds(0U);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	zassert_true(WAIT_FOR(disk_writes() >= 1U, 3000 * USEC_PER_MSEC, k_msleep(1)),
		     "the loot write did not begin");
	/* 62 bytes captured during the call: the buffer holds 64 with the two in flight. */
	loot_send_55(62U);
	disk_open_write_gate();
	loot_writes_wait(writes, 2U);
	check_card_call(&writes[0], PNP_CARD_OK);
	check_card_call(&writes[1], PNP_CARD_OK);
	zassert_equal(writes[0].file, HOST_FILE_LOOT, "the write took another file");
	zassert_equal(writes[1].file, HOST_FILE_LOOT, "the write took another file");
	check_loot(loot_statement_62_55, sizeof(loot_statement_62_55));
	check_typed(reports_b, ARRAY_SIZE(reports_b));
	zassert_equal(loot_writes_get(NULL, 0U), 2U, "a third loot write");
	check_marked();
	check_complete(0U, 0U);
}

/*
 * An earlier call that found no card drops the loot's bytes even when they
 * are not due: the hide's removal is made by a look's flush (force false)
 * and fails with no card, while the statement's two bytes are young and the
 * upload time is 60 s. No loot call is made and the bytes are gone; the
 * payload goes on with a.
 */
START_CASE(test_loot_no_card_young, CONFIG_TEST_START_LOOT_NO_CARD_YOUNG)
{
	struct host_call removal;

	disk_prepare_volume(true, image_loot_flush_hide_off, sizeof(image_loot_flush_hide_off));
	disk_set_init(0, 0, true);
	/* The start's read is the card's first initialisation, the removal its second. */
	disk_set_init_at(2U, -ENODEV, 0);
	flow_start_kept();

	zassert_equal(host_kept_result(&desc, K_SECONDS(3)), -ECONNRESET,
		      "the kept request did not come back cancelled");
	zassert_ok(host_wait_removed(K_SECONDS(1)), "the device did not leave the bus");
	host_attach(&desc);
	check_desc_default();
	host_configure();
	check_interfaces(classes_keyboard, ARRAY_SIZE(classes_keyboard));
	calls_get(HOST_CALL_CARD_REMOVE, &removal, 1U);
	check_card_call(&removal, PNP_CARD_NO_CARD);
	check_typed(reports_a, ARRAY_SIZE(reports_a));
	k_msleep(QUIET_MS);
	zassert_equal(loot_writes_get(NULL, 0U), 0U, "a loot call was made");
	check_no_loot();
	check_file(image_loot_flush_hide_off, sizeof(image_loot_flush_hide_off));
	check_complete(1U, 0U);
}

/* clang-format on */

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

	/*
	 * The flow never returns: its stack is measured where it stands, and its
	 * thread is stopped before the host takes everything back.
	 */
	stack_print(&flow_thread, NULL);
	k_thread_abort(&flow_thread);
	host_cleanup();
	stacks_print();
	flow_started = false;
}

ZTEST_SUITE(start, NULL, start_setup, NULL, start_after, NULL);

/* The image holds its case: only a registered case defines the constant. */
BUILD_ASSERT(START_CASE_REGISTERED == 1);
