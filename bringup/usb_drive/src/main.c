/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The product's drive function alone, over the counting disk in front of the
 * card. The card is initialised once and stays with the host; the class's
 * reads, writes and syncs are counted and timed. One line reports each bus
 * event, two lines once a second report the counts and the times when a count
 * changed, and the LED shows the state.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/app_version.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd_msg.h>

#include <plugnpwn/build_text.h>
#include <plugnpwn/usb_device.h>

#include "counting_disk.h"

/* The disk behind the counting disk. */
#define CARD_DISK CONFIG_BRINGUP_USB_DRIVE_CARD

/* The disk that the drive function presents: the counting disk. */
#define DRIVE_DISK CONFIG_PNP_USB_DEVICE_DISK

/* The period of the count lines. */
#define REPORT_MS 1000

/* Room for the events of an enumeration while a line is printed. */
#define EVENT_QUEUE_LEN 16

/* The self-test's calls: eight sectors and one, of the RAM disk's 512 bytes. */
#define SELF_TEST_SECTORS     8U
#define SELF_TEST_SECTOR_SIZE 512U

/*
 * The self-test's patterns: byte i of the eight sectors is the seed plus the
 * remainder of i divided by the period below. A sector's 512 bytes are two
 * periods and 10 bytes, so each sector starts 10 further into the period than
 * the one before it: with the seeds 1 to 3 no two sectors of the three
 * patterns are alike, and no byte is zero, so a call that reaches another
 * sector, or none, does not compare equal.
 */
#define PATTERN_PERIOD 251U
/* Written to the card's disk directly: the reads through the counting disk must give it. */
#define SEED_DIRECT    1U
/* Carried by the write of eight sectors through the counting disk. */
#define SEED_EIGHT     2U
/* Carried by the write of one sector through the counting disk. */
#define SEED_ONE       3U

/* Room for the unused bytes of a stack as decimal digits. */
#define STACK_TEXT_LEN 12

/* A string of the identity, without the terminating NUL. */
#define STR_TEXT(array) {.chars = (array), .len = ARRAY_SIZE(array) - 1U}

/* The image's major and minor version, as the INQUIRY data's revision. */
#define DRIVE_REVISION STRINGIFY(APP_VERSION_MAJOR) "." STRINGIFY(APP_VERSION_MINOR)

/* The red half of the two-colour LED. */
#define RED_NODE   DT_ALIAS(pwm_led0)
/* The green half of the LED. */
#define GREEN_NODE DT_ALIAS(pwm_led1)

/* An LED can be driven when its node has "pwms" and its PWM controller is enabled. */
#define PWM_LED_USABLE(node_id)                                                                    \
	UTIL_AND(DT_NODE_HAS_PROP(node_id, pwms), DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(node_id)))

#if defined(CONFIG_BRINGUP_USB_DRIVE_LED) && !PWM_LED_USABLE(RED_NODE)
#error "pwm-led0 must name a PWM LED whose controller is enabled"
#endif

#if defined(CONFIG_BRINGUP_USB_DRIVE_LED) && !PWM_LED_USABLE(GREEN_NODE)
#error "pwm-led1 must name a PWM LED whose controller is enabled"
#endif

/* What the LED shows. */
enum led_view {
	/* Nothing written yet. */
	LED_UNSET,
	LED_DARK,
	LED_GREEN,
	LED_RED,
};

/* What the bus listener keeps of one message of the device stack. */
struct bus_event {
	int64_t uptime_ms;
	enum usbd_msg_type type;
};

/* The card's sizes; 0 where the card did not initialise or the query failed. */
struct card_info {
	uint32_t sectors;
	uint32_t sector_size;
};

/* What the count lines compare and print: the counts at one report. */
struct report {
	int64_t t_ms;
	struct pnp_usb_device_storage_stats stats;
	struct counting_disk_counts counts;
};

K_MSGQ_DEFINE_STATIC_TYPE(bus_events, struct bus_event, EVENT_QUEUE_LEN);

/* Messages that did not fit in the queue. */
static atomic_t dropped = ATOMIC_INIT(0);

static const uint16_t manufacturer[] = u"PlugnPwn";
static const uint16_t product[] = u"PlugnPwn bring-up drive";
/* The same on every board: a set with the drive needs one, and one board at a time is on a host. */
static const uint16_t serial[] = u"000000000001";

static const struct pnp_usb_identity identity = {
	.vid = CONFIG_BRINGUP_USB_VID,
	.pid = CONFIG_BRINGUP_USB_PID,
	.manufacturer = STR_TEXT(manufacturer),
	.product = STR_TEXT(product),
	.serial = STR_TEXT(serial),
};

static const struct pnp_usb_drive_texts texts = {
	.vendor = "PlugnPwn",
	.product = "Bring-up drive",
	.revision = DRIVE_REVISION,
};

/* Static: the main stack does not hold eight sectors. */
static uint8_t self_test_buf[SELF_TEST_SECTORS * SELF_TEST_SECTOR_SIZE];

/* All zero where an alias is missing, which the LED option rules out; nothing else uses them. */
static const struct pwm_dt_spec red = PWM_DT_SPEC_GET_OR(RED_NODE, {0});
static const struct pwm_dt_spec green = PWM_DT_SPEC_GET_OR(GREEN_NODE, {0});
static bool led_usable;
static enum led_view led_shown = LED_UNSET;

/*
 * Runs on the system work queue, not in the thread that prints: it stores the
 * message and never waits.
 */
static void bus_listener(const struct usbd_msg *msg)
{
	const struct bus_event event = {
		.uptime_ms = k_uptime_get(),
		.type = msg->type,
	};

	if (k_msgq_put(&bus_events, &event, K_NO_WAIT) != 0) {
		(void)atomic_inc(&dropped);
	}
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

/*
 * Initialises the card's disk, once for the whole run, reads its two sizes and
 * prints the card's line. Returns the result of disk_access_init().
 */
static int card_start(struct card_info *card)
{
	int64_t start_ms = k_uptime_get();
	int64_t init_ms;
	int err;

	err = disk_access_init(CARD_DISK);
	init_ms = k_uptime_get() - start_ms;

	if ((err == 0) &&
	    (disk_access_ioctl(CARD_DISK, DISK_IOCTL_GET_SECTOR_COUNT, &card->sectors) != 0)) {
		card->sectors = 0U;
	}

	if ((err == 0) &&
	    (disk_access_ioctl(CARD_DISK, DISK_IOCTL_GET_SECTOR_SIZE, &card->sector_size) != 0)) {
		card->sector_size = 0U;
	}

	printk("usb_drive: card_init=%d init_ms=%lld sectors=%u sector_size=%u\n", err, init_ms,
	       card->sectors, card->sector_size);

	return err;
}

/* Byte index of the pattern of seed, counted over the eight sectors. */
static uint8_t pattern_byte(uint8_t seed, size_t index)
{
	return (uint8_t)(seed + (index % PATTERN_PERIOD));
}

/* Puts the pattern of seed into the first len bytes of the self-test's buffer. */
static void pattern_fill(uint8_t seed, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		self_test_buf[i] = pattern_byte(seed, i);
	}
}

/* Whether the self-test's buffer holds the pattern of seed from byte first up to byte end. */
static bool pattern_holds(uint8_t seed, size_t first, size_t end)
{
	for (size_t i = first; i < end; i++) {
		if (self_test_buf[i] != pattern_byte(seed, i)) {
			return false;
		}
	}

	return true;
}

/*
 * The five counted calls through the counting disk, by its name, and around
 * them the test's own calls, which are not counted: the two size queries
 * through the counting disk, and a write and a read of the card's disk by its
 * own name. Returns whether the counting disk passed its size queries, reads
 * and writes on: the two sizes that it reports are the card's; its two reads
 * give the pattern that the test wrote to the card's disk, in the part of the
 * buffer that each fills, cleared before it; and the card's disk then holds
 * what its two writes carried. A call of the card's disk that fails fails the
 * check.
 */
static bool self_test_calls(const struct card_info *card)
{
	const size_t len = sizeof(self_test_buf);
	uint32_t sector_count = 0U;
	uint32_t sector_size = 0U;
	int count_err;
	int size_err;
	int direct_err;
	bool sizes;
	bool reads;
	bool writes;

	/* The counting disk passes the size queries on without counting them. */
	count_err = disk_access_ioctl(DRIVE_DISK, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count);
	size_err = disk_access_ioctl(DRIVE_DISK, DISK_IOCTL_GET_SECTOR_SIZE, &sector_size);
	sizes = (count_err == 0) && (size_err == 0) && (sector_count == card->sectors) &&
		(sector_size == card->sector_size);

	/* The test's own write: the two reads through the counting disk must give it. */
	pattern_fill(SEED_DIRECT, len);
	direct_err = disk_access_write(CARD_DISK, self_test_buf, 0U, SELF_TEST_SECTORS);

	/* The counted calls' results are in the counts: a call that failed is counted in errors. */
	memset(self_test_buf, 0, len);
	(void)disk_access_read(DRIVE_DISK, self_test_buf, 0U, SELF_TEST_SECTORS);
	reads = (direct_err == 0) && pattern_holds(SEED_DIRECT, 0U, len);

	memset(self_test_buf, 0, SELF_TEST_SECTOR_SIZE);
	(void)disk_access_read(DRIVE_DISK, self_test_buf, 0U, 1U);
	reads = reads && pattern_holds(SEED_DIRECT, 0U, SELF_TEST_SECTOR_SIZE);

	pattern_fill(SEED_EIGHT, len);
	(void)disk_access_write(DRIVE_DISK, self_test_buf, 0U, SELF_TEST_SECTORS);
	pattern_fill(SEED_ONE, SELF_TEST_SECTOR_SIZE);
	(void)disk_access_write(DRIVE_DISK, self_test_buf, 0U, 1U);
	(void)disk_access_ioctl(DRIVE_DISK, DISK_IOCTL_CTRL_SYNC, NULL);

	/* The test's own read: the card's disk must hold what the two writes carried. */
	memset(self_test_buf, 0, len);
	direct_err = disk_access_read(CARD_DISK, self_test_buf, 0U, SELF_TEST_SECTORS);
	writes = (direct_err == 0) && pattern_holds(SEED_ONE, 0U, SELF_TEST_SECTOR_SIZE) &&
		 pattern_holds(SEED_EIGHT, SELF_TEST_SECTOR_SIZE, len);

	return sizes && reads && writes;
}

/*
 * Calls the counting disk through the disk layer, by its name, as the class
 * does: a read of eight sectors, a read of one, a write of eight, a write of
 * one and a sync. Calls of the test's own, which are not counted, check that
 * the counting disk passes its size queries, reads and writes on. Prints the
 * counts and the data check, and sets the counts to zero. A disk with other
 * sectors, or with fewer than eight, gets no call, and the test fails.
 */
static void run_self_test(const struct card_info *card)
{
	struct counting_disk_counts counts;
	bool data = false;
	bool pass;

	if ((card->sector_size == SELF_TEST_SECTOR_SIZE) && (card->sectors >= SELF_TEST_SECTORS)) {
		data = self_test_calls(card);
	}

	counting_disk_counts_get(&counts);
	pass = data && (counts.reads == 2U) && (counts.read_sectors == (SELF_TEST_SECTORS + 1U)) &&
	       (counts.writes == 2U) && (counts.write_sectors == (SELF_TEST_SECTORS + 1U)) &&
	       (counts.write_min == 1U) && (counts.write_max == SELF_TEST_SECTORS) &&
	       (counts.syncs == 1U) && (counts.errors == 0U);

	printk("usb_drive: self_test=%s reads=%u read_sectors=%u writes=%u write_sectors=%u"
	       " write_min=%u write_max=%u syncs=%u errors=%u data=%s\n",
	       pass ? "pass" : "fail", counts.reads, counts.read_sectors, counts.writes,
	       counts.write_sectors, counts.write_min, counts.write_max, counts.syncs,
	       counts.errors, data ? "ok" : "bad");

	counting_disk_reset();
}

/*
 * Presents the drive function alone, once the counting disk is registered.
 * Stores the error of the registration or of pnp_usb_device_init() in
 * *init_err and that of pnp_usb_device_present() in *present_err; -ECANCELED
 * stays where a step was not called.
 */
static void present_drive(int register_err, int *init_err, int *present_err)
{
	*init_err = register_err;
	if (*init_err == 0) {
		pnp_usb_device_set_listener(bus_listener);
		*init_err = pnp_usb_device_init();
	}

	if (*init_err == 0) {
		*present_err = pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity, &texts);
	}
}

/* KiB per second over an interval: the sectors moved in it, at the card's sector size. */
static uint32_t kib_per_s(uint32_t sectors, uint32_t sector_size, int64_t elapsed_ms)
{
	uint64_t bytes = (uint64_t)sectors * sector_size;

	if (elapsed_ms <= 0) {
		return 0U;
	}

	return (uint32_t)((bytes * MSEC_PER_SEC) / ((uint64_t)elapsed_ms * 1024U));
}

/* The unused bytes of a thread's stack as text, or "n/a" without a thread to read. */
static const char *stack_text(k_tid_t thread, char *buf, size_t len)
{
	size_t unused;

	if ((thread == NULL) || (k_thread_stack_space_get(thread, &unused) != 0)) {
		return "n/a";
	}

	(void)snprintk(buf, len, "%zu", unused);

	return buf;
}

static bool counts_changed(const struct report *last, const struct report *now)
{
	return (now->stats.commands != last->stats.commands) ||
	       (now->stats.read_writes != last->stats.read_writes) ||
	       (now->counts.reads != last->counts.reads) ||
	       (now->counts.read_sectors != last->counts.read_sectors) ||
	       (now->counts.writes != last->counts.writes) ||
	       (now->counts.write_sectors != last->counts.write_sectors) ||
	       (now->counts.syncs != last->counts.syncs) ||
	       (now->counts.errors != last->counts.errors);
}

/*
 * Takes the counts at t_ms and prints the two count lines when a count changed
 * since the last report, with the rates over the time between the two. The
 * counts become the last report's.
 */
static void report_counts(struct report *last, int64_t t_ms, uint32_t sector_size)
{
	char stack_msc[STACK_TEXT_LEN];
	char stack_sysworkq[STACK_TEXT_LEN];
	struct report now = {.t_ms = t_ms};
	uint32_t write_kib_s;
	uint32_t read_kib_s;
	int64_t elapsed_ms;

	pnp_usb_device_storage_stats(&now.stats);
	counting_disk_counts_get(&now.counts);

	if (counts_changed(last, &now)) {
		elapsed_ms = now.t_ms - last->t_ms;
		read_kib_s = kib_per_s(now.counts.read_sectors - last->counts.read_sectors,
				       sector_size, elapsed_ms);
		write_kib_s = kib_per_s(now.counts.write_sectors - last->counts.write_sectors,
					sector_size, elapsed_ms);

		printk("usb_drive: t_ms=%lld configured=%d suspended=%d cmds=%u rw_cmds=%u"
		       " reads=%u read_sectors=%u writes=%u write_sectors=%u write_min=%u"
		       " write_max=%u syncs=%u errors=%u\n",
		       now.t_ms, pnp_usb_device_configured() ? 1 : 0,
		       pnp_usb_device_suspended() ? 1 : 0, now.stats.commands,
		       now.stats.read_writes, now.counts.reads, now.counts.read_sectors,
		       now.counts.writes, now.counts.write_sectors, now.counts.write_min,
		       now.counts.write_max, now.counts.syncs, now.counts.errors);

		printk("usb_drive: read_max_us=%u write_max_us=%u sync_max_us=%u gap_max_us=%u"
		       " read_kib_s=%u write_kib_s=%u stack_msc=%s stack_sysworkq=%s\n",
		       now.counts.read_max_us, now.counts.write_max_us, now.counts.sync_max_us,
		       now.counts.gap_max_us, read_kib_s, write_kib_s,
		       stack_text(counting_disk_class_thread(), stack_msc, sizeof(stack_msc)),
		       stack_text(k_work_queue_thread_get(&k_sys_work_q), stack_sysworkq,
				  sizeof(stack_sysworkq)));
	}

	*last = now;
}

/* Full duty is a constant level, so the LED adds no switching to a measurement. */
static int led_put(const struct pwm_dt_spec *led, bool on)
{
	return pwm_set_pulse_dt(led, on ? led->period : 0U);
}

/*
 * Red from the first error on; else green while the host has configured the
 * device and the bus is not suspended; else dark. The half that goes dark is
 * written first, so the two are never lit together. Writes only on a change,
 * and never without CONFIG_BRINGUP_USB_DRIVE_LED.
 */
static void led_show(bool error)
{
	enum led_view view;
	int ret;

	if (!IS_ENABLED(CONFIG_BRINGUP_USB_DRIVE_LED) || !led_usable) {
		return;
	}

	if (error) {
		view = LED_RED;
	} else if (pnp_usb_device_configured() && !pnp_usb_device_suspended()) {
		view = LED_GREEN;
	} else {
		view = LED_DARK;
	}

	if (view == led_shown) {
		return;
	}

	if (view == LED_RED) {
		ret = led_put(&green, false);
		if (ret == 0) {
			ret = led_put(&red, true);
		}
	} else {
		ret = led_put(&red, false);
		if (ret == 0) {
			ret = led_put(&green, view == LED_GREEN);
		}
	}

	/* The lines have no field for it: the LED stops, the lines go on. */
	if (ret != 0) {
		led_usable = false;
	}

	led_shown = view;
}

int main(void)
{
	struct card_info card = {0};
	struct report last = {0};
	struct bus_event event;
	int present_err = -ECANCELED;
	int init_err = -ECANCELED;
	int register_err;
	int64_t next_ms;
	int64_t now_ms;
	bool error;
	int card_err;

	printk("usb_drive: build=%s id=%04x:%04x buffer=%d card=%s\n", PNP_BUILD_TEXT,
	       CONFIG_BRINGUP_USB_VID, CONFIG_BRINGUP_USB_PID, CONFIG_USBD_MSC_SCSI_BUFFER_SIZE,
	       CARD_DISK);

	card_err = card_start(&card);
	register_err = counting_disk_register();

	if (IS_ENABLED(CONFIG_BRINGUP_USB_DRIVE_SELF_TEST)) {
		run_self_test(&card);
	}

	/* Without the card nothing is presented. */
	if (card_err == 0) {
		present_drive(register_err, &init_err, &present_err);
	}

	printk("usb_drive: init=%d present=%d\n", init_err, present_err);

	error = (card_err != 0) || (init_err != 0) || (present_err != 0);
	led_usable = IS_ENABLED(CONFIG_BRINGUP_USB_DRIVE_LED) && pwm_is_ready_dt(&red) &&
		     pwm_is_ready_dt(&green);
	led_show(error);

	last.t_ms = k_uptime_get();
	pnp_usb_device_storage_stats(&last.stats);
	counting_disk_counts_get(&last.counts);
	next_ms = last.t_ms + REPORT_MS;

	while (true) {
		now_ms = k_uptime_get();

		if (now_ms >= next_ms) {
			report_counts(&last, now_ms, card.sector_size);
			next_ms = now_ms + REPORT_MS;
		} else if (k_msgq_get(&bus_events, &event, K_MSEC(next_ms - now_ms)) == 0) {
			printk("usb_drive: event=%s uptime_ms=%lld dropped=%ld\n",
			       event_name(event.type), event.uptime_ms, atomic_get(&dropped));
		} else {
			/* The period is over: the next pass reports. */
		}

		if (last.counts.errors != 0U) {
			error = true;
		}

		led_show(error);
	}

	return 0;
}
