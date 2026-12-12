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
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/toolchain.h>

#include "ram_disk.h"

static uint8_t disk_bytes[RAM_DISK_SIZE];

/* Set by the test thread, read by the class's thread at each command. */
static atomic_t disk_status = ATOMIC_INIT(DISK_STATUS_OK);

/* Whether @p count sectors from @p sector lie on the disk, without an overflow. */
static bool range_is_valid(const uint32_t sector, const uint32_t count)
{
	return (sector < RAM_DISK_SECTOR_COUNT) && (count <= (RAM_DISK_SECTOR_COUNT - sector));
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

	if (atomic_get(&disk_status) != DISK_STATUS_OK) {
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

	if (atomic_get(&disk_status) != DISK_STATUS_OK) {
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
		*(uint32_t *)buf = RAM_DISK_SECTOR_COUNT;
		return 0;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		*(uint32_t *)buf = RAM_DISK_SECTOR_SIZE;
		return 0;
	case DISK_IOCTL_CTRL_SYNC:
	case DISK_IOCTL_CTRL_INIT:
	case DISK_IOCTL_CTRL_DEINIT:
		/* Nothing is cached and nothing is to start or stop. */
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
