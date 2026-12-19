/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The disk "SD" of the test, registered in the disk access layer. It has 128
 * sectors of 512 bytes, the smallest FAT volume that the file system of the
 * tree formats with its defaults, but it keeps only the sectors that are not
 * all zeros: a few, once formatted and holding one small file. Each case
 * prepares the disk with the file system of the tree before the flow starts.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <ff.h>

#include "disk.h"

#define DISK_NAME    "SD"
#define MOUNT_POINT  "/SD:"
#define FILE_PATH    MOUNT_POINT "/inject.bin"
#define SECTOR_SIZE  DISK_SECTOR_SIZE
#define SECTOR_COUNT DISK_SECTOR_COUNT

/* Sectors that are not all zeros, at most. */
#define SLOT_COUNT 16U

/* The name that the flow gives the card worker, which releases the disk at the end of its read. */
#define WORKER_NAME "card"

struct slot {
	bool used;
	uint32_t sector;
	uint8_t data[SECTOR_SIZE];
};

static struct slot slots[SLOT_COUNT];

static int init_err;
static int32_t init_delay_ms;
static bool init_gated;
static K_SEM_DEFINE(init_gate, 0, 1);

/* The initialisation, counted from 1, that ends otherwise; 0 for none. */
static uint32_t init_nth;
static int init_nth_err;
static int32_t init_nth_delay_ms;

static bool initialised;
static atomic_t inits;
static atomic_t deinits;
static int64_t first_init_ms = -1;
static atomic_t reads;
static int64_t first_read_ms = -1;
static bool deinit_stack_known;
static size_t deinit_stack_used;
static size_t deinit_stack_size;

static struct slot *slot_find(uint32_t sector)
{
	ARRAY_FOR_EACH_PTR(slots, slot) {
		if (slot->used && (slot->sector == sector)) {
			return slot;
		}
	}

	return NULL;
}

static bool sector_is_zero(const uint8_t *buf)
{
	for (size_t i = 0U; i < SECTOR_SIZE; i++) {
		if (buf[i] != 0U) {
			return false;
		}
	}

	return true;
}

static int sector_write(uint32_t sector, const uint8_t *buf)
{
	struct slot *slot = slot_find(sector);

	if (slot == NULL) {
		if (sector_is_zero(buf)) {
			/* An absent sector reads as zeros already. */
			return 0;
		}

		ARRAY_FOR_EACH_PTR(slots, free_slot) {
			if (!free_slot->used) {
				slot = free_slot;
				break;
			}
		}

		if (slot == NULL) {
			return -ENOSPC;
		}

		slot->used = true;
		slot->sector = sector;
	}

	memcpy(slot->data, buf, SECTOR_SIZE);

	return 0;
}

static int test_disk_init(struct disk_info *disk)
{
	const uint32_t nth = (uint32_t)atomic_inc(&inits) + 1U;
	int32_t delay_ms = init_delay_ms;
	int err = init_err;

	ARG_UNUSED(disk);

	if (nth == 1U) {
		first_init_ms = k_uptime_get();
		if (init_gated) {
			(void)k_sem_take(&init_gate, K_FOREVER);
		}
	}

	if (nth == init_nth) {
		err = init_nth_err;
		delay_ms = init_nth_delay_ms;
	}

	if (delay_ms > 0) {
		(void)k_msleep(delay_ms);
	}

	if (err == 0) {
		initialised = true;
	}

	return err;
}

static int test_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return initialised ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
}

static int test_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	ARG_UNUSED(disk);

	if ((sector >= SECTOR_COUNT) || (count > (SECTOR_COUNT - sector))) {
		return -EIO;
	}

	if (atomic_inc(&reads) == 0) {
		first_read_ms = k_uptime_get();
	}

	for (uint32_t i = 0U; i < count; i++) {
		const struct slot *slot = slot_find(sector + i);
		uint8_t *const dst = &buf[i * SECTOR_SIZE];

		if (slot != NULL) {
			memcpy(dst, slot->data, SECTOR_SIZE);
		} else {
			memset(dst, 0, SECTOR_SIZE);
		}
	}

	return 0;
}

static int test_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			   uint32_t count)
{
	int err;

	ARG_UNUSED(disk);

	if ((sector >= SECTOR_COUNT) || (count > (SECTOR_COUNT - sector))) {
		return -EIO;
	}

	for (uint32_t i = 0U; i < count; i++) {
		err = sector_write(sector + i, &buf[i * SECTOR_SIZE]);
		if (err != 0) {
			return err;
		}
	}

	return 0;
}

/* At the worker's first release: the withdraw of a lend releases the disk from other threads. */
static void deinit_stack_note(void)
{
	const k_tid_t thread = k_current_get();
	size_t unused;

	if (deinit_stack_known || (strcmp(k_thread_name_get(thread), WORKER_NAME) != 0)) {
		return;
	}

	if (k_thread_stack_space_get(thread, &unused) == 0) {
		deinit_stack_used = thread->stack_info.size - unused;
		deinit_stack_size = thread->stack_info.size;
		deinit_stack_known = true;
	}
}

static int test_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	int ret = 0;

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
		ret = test_disk_init(disk);
		break;
	case DISK_IOCTL_CTRL_DEINIT:
		(void)atomic_inc(&deinits);
		initialised = false;
		deinit_stack_note();
		break;
	case DISK_IOCTL_CTRL_SYNC:
		break;
	case DISK_IOCTL_GET_SECTOR_COUNT:
		*(uint32_t *)buf = SECTOR_COUNT;
		break;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buf = SECTOR_SIZE;
		break;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		*(uint32_t *)buf = 1U;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static const struct disk_operations test_disk_ops = {
	.init = test_disk_init,
	.status = test_disk_status,
	.read = test_disk_read,
	.write = test_disk_write,
	.ioctl = test_disk_ioctl,
};

static struct disk_info test_disk = {
	.name = DISK_NAME,
	.ops = &test_disk_ops,
};

void disk_register(void)
{
	zassert_ok(disk_access_register(&test_disk));
}

static void counters_clear(void)
{
	(void)atomic_set(&inits, 0);
	(void)atomic_set(&deinits, 0);
	first_init_ms = -1;
	(void)atomic_set(&reads, 0);
	first_read_ms = -1;
	deinit_stack_known = false;
}

void disk_prepare_empty(void)
{
	memset(slots, 0, sizeof(slots));
	counters_clear();
}

void disk_prepare_volume(bool with_file, const uint8_t *data, size_t len)
{
	static FATFS fat;
	struct fs_mount_t mnt = {
		.type = FS_FATFS,
		.mnt_point = MOUNT_POINT,
		.fs_data = &fat,
	};
	struct fs_file_t file;
	bool force = true;

	memset(slots, 0, sizeof(slots));
	zassert_ok(fs_mkfs(FS_FATFS, (uintptr_t)DISK_NAME ":", NULL, 0));
	zassert_ok(fs_mount(&mnt));

	if (with_file) {
		fs_file_t_init(&file);
		zassert_ok(fs_open(&file, FILE_PATH, FS_O_CREATE | FS_O_WRITE));
		if (len > 0U) {
			zassert_equal(fs_write(&file, data, len), (ssize_t)len);
		}

		zassert_ok(fs_close(&file));
	}

	zassert_ok(fs_unmount(&mnt));

	/* fs_mkfs() keeps a reference to the disk: the flow's read must initialise it again. */
	zassert_ok(disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, &force));
	counters_clear();
}

void disk_set_init(int err, int32_t delay_ms, bool gated)
{
	init_err = err;
	init_delay_ms = delay_ms;
	init_gated = gated;
}

void disk_set_init_at(uint32_t nth, int err, int32_t delay_ms)
{
	init_nth = nth;
	init_nth_err = err;
	init_nth_delay_ms = delay_ms;
}

void disk_open_gate(void)
{
	k_sem_give(&init_gate);
}

int64_t disk_init_ms(void)
{
	return first_init_ms;
}

uint32_t disk_inits(void)
{
	return (uint32_t)atomic_get(&inits);
}

uint32_t disk_deinits(void)
{
	return (uint32_t)atomic_get(&deinits);
}

uint32_t disk_reads(void)
{
	return (uint32_t)atomic_get(&reads);
}

int64_t disk_first_read_ms(void)
{
	return first_read_ms;
}

bool disk_deinit_stack(size_t *used, size_t *size)
{
	*used = deinit_stack_used;
	*size = deinit_stack_size;

	return deinit_stack_known;
}
