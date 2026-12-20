/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/spinlock.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/toolchain.h>

#include "ram_disk.h"

static uint8_t disk_bytes[RAM_DISK_LARGE_SIZE];

/* Set by the test thread, read by the class's thread at each command. */
static atomic_t disk_status = ATOMIC_INIT(DISK_STATUS_OK);
static atomic_t disk_sectors = ATOMIC_INIT(RAM_DISK_SECTOR_COUNT);
static atomic_t disk_failing;

/* Guards the observer: the test thread sets it, the thread that calls the disk reads it. */
static struct k_spinlock observer_lock;
static void (*disk_observer)(char op);

/* Tells the observer of a call, outside the lock. */
static void observe(const char op)
{
	void (*observer)(char op);
	k_spinlock_key_t key;

	key = k_spin_lock(&observer_lock);
	observer = disk_observer;
	k_spin_unlock(&observer_lock, key);

	if (observer != NULL) {
		observer(op);
	}
}

/* Whether a read or write fails before it reaches the bytes: no medium, or a failing one. */
static bool access_fails(void)
{
	return (atomic_get(&disk_status) != DISK_STATUS_OK) || (atomic_get(&disk_failing) != 0);
}

/* Whether @p count sectors from @p sector lie on the disk, without an overflow. */
static bool range_is_valid(const uint32_t sector, const uint32_t count)
{
	const uint32_t sectors = (uint32_t)atomic_get(&disk_sectors);

	return (sector < sectors) && (count <= (sectors - sector));
}

static int ram_disk_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return 0;
}

static int ram_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	return (int)atomic_get(&disk_status);
}

static int ram_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	ARG_UNUSED(disk);

	observe(RAM_DISK_OP_READ);

	if (access_fails()) {
		return -EIO;
	}

	if (!range_is_valid(sector, count)) {
		return -EINVAL;
	}

	memcpy(buf, &disk_bytes[sector * RAM_DISK_SECTOR_SIZE], count * RAM_DISK_SECTOR_SIZE);

	return 0;
}

static int ram_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			  uint32_t count)
{
	ARG_UNUSED(disk);

	observe(RAM_DISK_OP_WRITE);

	if (access_fails()) {
		return -EIO;
	}

	if (!range_is_valid(sector, count)) {
		return -EINVAL;
	}

	memcpy(&disk_bytes[sector * RAM_DISK_SECTOR_SIZE], buf, count * RAM_DISK_SECTOR_SIZE);

	return 0;
}

static int ram_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	ARG_UNUSED(disk);

	switch (cmd) {
	case DISK_IOCTL_GET_SECTOR_COUNT:
		*(uint32_t *)buf = (uint32_t)atomic_get(&disk_sectors);
		return 0;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buf = RAM_DISK_SECTOR_SIZE;
		return 0;
	case DISK_IOCTL_CTRL_SYNC:
		observe(RAM_DISK_OP_SYNC);
		/* Nothing is cached. */
		return 0;
	case DISK_IOCTL_CTRL_INIT:
	case DISK_IOCTL_CTRL_DEINIT:
		/* Nothing is to start or stop. */
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct disk_operations ram_disk_ops = {
	.init = ram_disk_init,
	.status = ram_disk_status,
	.read = ram_disk_read,
	.write = ram_disk_write,
	.ioctl = ram_disk_ioctl,
};

static struct disk_info ram_disk_info = {
	.name = CONFIG_PNP_USB_DEVICE_DISK,
	.ops = &ram_disk_ops,
};

int ram_disk_register(void)
{
	return disk_access_register(&ram_disk_info);
}

void ram_disk_set_status(int status)
{
	(void)atomic_set(&disk_status, status);
}

void ram_disk_set_large(bool large)
{
	(void)atomic_set(&disk_sectors,
			 large ? RAM_DISK_LARGE_SECTOR_COUNT : RAM_DISK_SECTOR_COUNT);
}

void ram_disk_set_failing(bool failing)
{
	(void)atomic_set(&disk_failing, failing ? 1 : 0);
}

void ram_disk_set_observer(void (*observer)(char op))
{
	k_spinlock_key_t key;

	key = k_spin_lock(&observer_lock);
	disk_observer = observer;
	k_spin_unlock(&observer_lock, key);
}

void ram_disk_fill(uint8_t seed)
{
	/* Each byte differs from its neighbours, and each sector from the others. */
	for (size_t i = 0U; i < sizeof(disk_bytes); i++) {
		disk_bytes[i] = (uint8_t)((i * 7U) + (i / RAM_DISK_SECTOR_SIZE) + seed);
	}
}

const uint8_t *ram_disk_data(void)
{
	return disk_bytes;
}
