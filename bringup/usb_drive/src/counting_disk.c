/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The counting disk passes the calls of the mass storage class on to the
 * card's disk. Its counts and times change under one spin lock, which is never
 * held across a call of the card's disk: the card's calls block.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_device.h>

#include "counting_disk.h"

/* The disk that every call is passed on to. */
#define CARD_DISK CONFIG_BRINGUP_USB_DRIVE_CARD

/* The calls that are counted and timed. */
enum counted_call {
	CALL_READ,
	CALL_WRITE,
	CALL_SYNC,
};

/* Guards the state below it: the class's thread changes it, the main thread reads it. */
static struct k_spinlock counts_lock;
static struct counting_disk_counts counts;
/* The cycle count at the end of the last read or write call. */
static uint64_t rw_end;
/* Whether the next read or write call ends a gap: no command block came since rw_end. */
static bool gap_open;
static k_tid_t class_thread;

/*
 * The cycle counter. The 64-bit one where the system timer has it, as on the
 * RP2350, whose 32-bit count at the system clock's rate wraps within half a
 * minute; else the 32-bit one.
 */
static uint64_t cycles_now(void)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return k_cycle_get_64();
	}

	return k_cycle_get_32();
}

/* The cycles from start to end. The 32-bit count is taken modulo its wrap. */
static uint64_t cycles_between(uint64_t start, uint64_t end)
{
	if (IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER)) {
		return end - start;
	}

	return (uint32_t)(end - start);
}

/* Whole microseconds; a time beyond 32 bits of them, over an hour, reads as the largest value. */
static uint32_t cycles_to_us(uint64_t cycles)
{
	uint64_t us = k_cyc_to_us_floor64(cycles);

	return (us > UINT32_MAX) ? UINT32_MAX : (uint32_t)us;
}

/* Counts an answer of the card's disk that is an error. */
static void count_error(int err)
{
	if (err != 0) {
		K_SPINLOCK(&counts_lock) {
			counts.errors++;
		}
	}
}

/*
 * The start of a read or write call: ends the gap that the last such call
 * opened, unless a command block came between the two. Returns the cycle
 * count at the start.
 */
static uint64_t rw_start(void)
{
	uint64_t now = cycles_now();

	K_SPINLOCK(&counts_lock) {
		if (gap_open) {
			counts.gap_max_us =
				MAX(counts.gap_max_us, cycles_to_us(cycles_between(rw_end, now)));
			gap_open = false;
		}
	}

	return now;
}

/*
 * The end of a counted call: counts it and its sectors, times it from start,
 * and counts an error of the card's disk. A read or a write opens a gap.
 */
static void call_end(enum counted_call call, uint32_t sectors, uint64_t start, int err)
{
	uint64_t end = cycles_now();
	uint32_t us = cycles_to_us(cycles_between(start, end));

	K_SPINLOCK(&counts_lock) {
		if (call == CALL_READ) {
			counts.reads++;
			counts.read_sectors += sectors;
			counts.read_max_us = MAX(counts.read_max_us, us);
		} else if (call == CALL_WRITE) {
			counts.write_min =
				(counts.writes == 0U) ? sectors : MIN(counts.write_min, sectors);
			counts.write_max = MAX(counts.write_max, sectors);
			counts.writes++;
			counts.write_sectors += sectors;
			counts.write_max_us = MAX(counts.write_max_us, us);
		} else {
			counts.syncs++;
			counts.sync_max_us = MAX(counts.sync_max_us, us);
		}

		if (call != CALL_SYNC) {
			rw_end = end;
			gap_open = true;
		}

		if (err != 0) {
			counts.errors++;
		}
	}
}

static int counting_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	/* The image initialised the card: an init of this disk has nothing to do. */
	return 0;
}

static int counting_status(struct disk_info *disk)
{
	int status;

	ARG_UNUSED(disk);

	status = disk_access_status(CARD_DISK);
	count_error(status);

	return status;
}

static int counting_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	uint64_t start;
	int err;

	ARG_UNUSED(disk);

	start = rw_start();
	err = disk_access_read(CARD_DISK, buf, sector, count);
	call_end(CALL_READ, count, start, err);

	return err;
}

static int counting_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			  uint32_t count)
{
	uint64_t start;
	int err;

	ARG_UNUSED(disk);

	start = rw_start();
	err = disk_access_write(CARD_DISK, buf, sector, count);
	call_end(CALL_WRITE, count, start, err);

	return err;
}

static int counting_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	uint64_t start;
	int err;

	ARG_UNUSED(disk);

	/*
	 * The card's one reference is the image's: a user that initialises or
	 * releases this disk changes nothing at the card.
	 */
	if ((cmd == DISK_IOCTL_CTRL_INIT) || (cmd == DISK_IOCTL_CTRL_DEINIT)) {
		return 0;
	}

	if (cmd != DISK_IOCTL_CTRL_SYNC) {
		/* The size queries, the erase block size and every other call: not counted. */
		err = disk_access_ioctl(CARD_DISK, cmd, buf);
		count_error(err);

		return err;
	}

	start = cycles_now();
	err = disk_access_ioctl(CARD_DISK, cmd, buf);
	call_end(CALL_SYNC, 0U, start, err);

	return err;
}

/*
 * Hears of each command block of the host, in the class's thread, before the
 * class acts on it: a gap ends at the command's boundary. Never waits.
 */
static void command_block(bool read_write)
{
	k_tid_t self = k_current_get();

	ARG_UNUSED(read_write);

	K_SPINLOCK(&counts_lock) {
		gap_open = false;
		class_thread = self;
	}
}

/* No erase: the class never erases, and the product's front disk has no erase either. */
static const struct disk_operations counting_ops = {
	.init = counting_init,
	.status = counting_status,
	.read = counting_read,
	.write = counting_write,
	.ioctl = counting_ioctl,
};

static struct disk_info counting_disk = {
	.name = CONFIG_PNP_USB_DEVICE_DISK,
	.ops = &counting_ops,
};

int counting_disk_register(void)
{
	int err;

	err = disk_access_register(&counting_disk);
	if (err == 0) {
		pnp_usb_device_storage_listener(command_block);
	}

	return err;
}

void counting_disk_counts_get(struct counting_disk_counts *out)
{
	K_SPINLOCK(&counts_lock) {
		*out = counts;
	}
}

void counting_disk_reset(void)
{
	K_SPINLOCK(&counts_lock) {
		counts = (struct counting_disk_counts){0};
		gap_open = false;
	}
}

k_tid_t counting_disk_class_thread(void)
{
	k_tid_t thread = NULL;

	K_SPINLOCK(&counts_lock) {
		thread = class_thread;
	}

	return thread;
}
