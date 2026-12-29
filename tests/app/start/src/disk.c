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
 *
 * At each write the disk reads the flow's record of a card write, and a case
 * reads the payload's file back from the sectors as they are, without the
 * disk access layer and its references to the disk: also while the drive is
 * lent. The file system formats this size as FAT12, with the boot sector at
 * sector 0, and writes short names only.
 *
 * The seed file a case puts on the disk, takes off and reads back in the same
 * way, through the sectors, so that none of the disk's counts moves, and
 * without a mount: the file system of the tree mounts no volume of the disk
 * while the flow may. For a case the reads of the seed file's first cluster
 * fail, as an unreadable card fails them. The loot file is read back the same
 * way; and one write can be held open until the case opens the gate, so that
 * bytes can arrive while the card call runs.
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
#include "start_priv.h"

#define DISK_NAME    "SD"
#define MOUNT_POINT  "/SD:"
#define FILE_PATH    MOUNT_POINT "/inject.bin"
#define SECTOR_SIZE  DISK_SECTOR_SIZE
#define SECTOR_COUNT DISK_SECTOR_COUNT

/* Sectors that are not all zeros, at most. */
#define SLOT_COUNT 16U

/* The fields of a FAT boot sector that locate the root directory and the data. */
#define BPB_BYTES_PER_SECTOR    11U
#define BPB_SECTORS_PER_CLUSTER 13U
#define BPB_RESERVED_SECTORS    14U
#define BPB_FATS                16U
#define BPB_ROOT_ENTRIES        17U
#define BPB_TOTAL_SECTORS       19U
#define BPB_SECTORS_PER_FAT     22U

/* A directory entry: its short name, attributes, first cluster and size. */
#define DIR_ENTRY_SIZE     32U
#define DIR_NAME_LEN       11U
#define DIR_ATTR           11U
#define DIR_FIRST_CLUSTER  26U
#define DIR_FILE_SIZE      28U
#define DIR_END            0x00U
#define DIR_DELETED        0xE5U
#define DIR_ATTR_LONG_NAME 0x0FU
#define DIR_ATTR_NOT_FILE  0x18U
#define DIR_ATTR_ARCHIVE   0x20U

/* /inject.bin, /seed.bin and /loot.bin as short names: the base and the extension, padded. */
#define FILE_SHORT_NAME "INJECT  BIN"
#define SEED_SHORT_NAME "SEED    BIN"
#define LOOT_SHORT_NAME "LOOT    BIN"

/* The first cluster of the data area, and the first FAT12 value that ends a chain. */
#define CLUSTER_FIRST 2U
#define FAT12_END     0xFF8U
/* A free cluster, and the value that the test writes to end its own chains. */
#define FAT12_FREE    0x000U
#define FAT12_LAST    0xFFFU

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

/* The first of the initialisations, counted from 1, that end otherwise, and their number. */
static uint32_t init_nth;
static uint32_t init_nth_count;
static int init_nth_err;
static int32_t init_nth_delay_ms;

static bool initialised;
/* The latest initialisation found no card. */
static bool absent;
static atomic_t inits;
static atomic_t deinits;
static int64_t first_init_ms = -1;
static atomic_t reads;
static int64_t first_read_ms = -1;
static bool deinit_stack_known;
static size_t deinit_stack_used;
static size_t deinit_stack_size;

/* The write, counted from 1 since the preparation, that fails; 0 for none. */
static uint32_t write_nth;
static int write_nth_err;

/* The write, counted from 1 since the preparation, that waits for disk_open_write_gate(). */
static uint32_t write_gate_nth;
static K_SEM_DEFINE(write_gate, 0, 1);

static atomic_t writes;
static atomic_t marked_writes;
static int64_t first_write_ms = -1;
static int64_t last_write_ms = -1;

/* The sectors whose reads fail, the seed file's first cluster; none while the count is 0. */
static uint32_t unreadable_first;
static uint32_t unreadable_count;

/* Where the volume keeps its tables, its root directory and its data, by its boot sector. */
struct volume {
	uint32_t per_cluster;
	uint32_t fat;
	uint32_t fat_count;
	uint32_t fat_sectors;
	uint32_t root;
	uint32_t entries;
	uint32_t data;
	/* The first cluster past the data area. */
	uint32_t cluster_end;
};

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

	if ((nth >= init_nth) && ((nth - init_nth) < init_nth_count)) {
		err = init_nth_err;
		delay_ms = init_nth_delay_ms;
	}

	if (delay_ms > 0) {
		(void)k_msleep(delay_ms);
	}

	if (err == 0) {
		initialised = true;
	}

	absent = (err == -ENODEV);

	return err;
}

static int test_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	if (initialised) {
		return DISK_STATUS_OK;
	}

	/* As the SD disk reports it: no medium without a card, not initialised with one. */
	return absent ? DISK_STATUS_NOMEDIA : DISK_STATUS_UNINIT;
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

	if ((unreadable_count > 0U) && (sector < (unreadable_first + unreadable_count)) &&
	    ((sector + count) > unreadable_first)) {
		return -EIO;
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
	const int64_t now = k_uptime_get();
	uint32_t nth;
	int err;

	ARG_UNUSED(disk);

	if ((sector >= SECTOR_COUNT) || (count > (SECTOR_COUNT - sector))) {
		return -EIO;
	}

	nth = (uint32_t)atomic_inc(&writes) + 1U;
	if (nth == 1U) {
		first_write_ms = now;
	}

	last_write_ms = now;
	if ((start_mark.word == START_MARK_WORD) && (start_mark.check == ~START_MARK_WORD)) {
		(void)atomic_inc(&marked_writes);
	}

	if (nth == write_gate_nth) {
		(void)k_sem_take(&write_gate, K_FOREVER);
	}

	if (nth == write_nth) {
		return write_nth_err;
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
	(void)atomic_set(&writes, 0);
	(void)atomic_set(&marked_writes, 0);
	first_write_ms = -1;
	last_write_ms = -1;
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
	disk_set_init_from(nth, 1U, err, delay_ms);
}

void disk_set_init_from(uint32_t nth, uint32_t count, int err, int32_t delay_ms)
{
	init_nth = nth;
	init_nth_count = count;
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

void disk_set_write_fail(uint32_t nth, int err)
{
	write_nth = nth;
	write_nth_err = err;
}

void disk_set_write_gate(uint32_t nth)
{
	write_gate_nth = nth;
}

void disk_open_write_gate(void)
{
	k_sem_give(&write_gate);
}

uint32_t disk_writes(void)
{
	return (uint32_t)atomic_get(&writes);
}

uint32_t disk_marked_writes(void)
{
	return (uint32_t)atomic_get(&marked_writes);
}

int64_t disk_first_write_ms(void)
{
	return first_write_ms;
}

int64_t disk_last_write_ms(void)
{
	return last_write_ms;
}

/* The byte @p offset bytes into the disk from the start of @p sector, as the sectors hold it. */
static uint8_t disk_byte(uint32_t sector, uint32_t offset)
{
	const struct slot *slot = slot_find(sector + (offset / SECTOR_SIZE));

	return (slot != NULL) ? slot->data[offset % SECTOR_SIZE] : 0U;
}

static uint16_t disk_le16(uint32_t sector, uint32_t offset)
{
	return (uint16_t)disk_byte(sector, offset) |
	       (uint16_t)((uint16_t)disk_byte(sector, offset + 1U) << 8);
}

static uint32_t disk_le32(uint32_t sector, uint32_t offset)
{
	return (uint32_t)disk_le16(sector, offset) |
	       ((uint32_t)disk_le16(sector, offset + 2U) << 16);
}

/* The cluster after @p cluster in the FAT12 table that starts at @p fat. */
static uint32_t fat12_next(uint32_t fat, uint32_t cluster)
{
	const uint16_t pair = disk_le16(fat, cluster + (cluster / 2U));

	return ((cluster % 2U) == 0U) ? (pair & 0x0FFFU) : (uint32_t)(pair >> 4);
}

static void volume_get(struct volume *vol)
{
	vol->per_cluster = disk_byte(0U, BPB_SECTORS_PER_CLUSTER);
	vol->fat = disk_le16(0U, BPB_RESERVED_SECTORS);
	vol->fat_count = disk_byte(0U, BPB_FATS);
	vol->fat_sectors = disk_le16(0U, BPB_SECTORS_PER_FAT);
	vol->root = vol->fat + (vol->fat_count * vol->fat_sectors);
	vol->entries = disk_le16(0U, BPB_ROOT_ENTRIES);
	vol->data = vol->root + DIV_ROUND_UP(vol->entries * DIR_ENTRY_SIZE, SECTOR_SIZE);

	zassert_equal(disk_le16(0U, BPB_BYTES_PER_SECTOR), SECTOR_SIZE, "no boot sector at 0");
	zassert_true(vol->per_cluster > 0U, "no cluster size");
	vol->cluster_end =
		CLUSTER_FIRST + ((disk_le16(0U, BPB_TOTAL_SECTORS) - vol->data) / vol->per_cluster);
}

/* The first sector of @p cluster. */
static uint32_t cluster_sector(const struct volume *vol, uint32_t cluster)
{
	return vol->data + ((cluster - CLUSTER_FIRST) * vol->per_cluster);
}

/*
 * The root directory's entry of the file with the short name @p short_name:
 * its offset from the directory's first sector.
 */
static int entry_find(const struct volume *vol, const char *short_name, uint32_t *entry)
{
	for (uint32_t i = 0U; i < vol->entries; i++) {
		const uint32_t at = i * DIR_ENTRY_SIZE;
		const uint8_t attr = disk_byte(vol->root, at + DIR_ATTR);
		char name[DIR_NAME_LEN];

		if (disk_byte(vol->root, at) == DIR_END) {
			break;
		}

		if ((disk_byte(vol->root, at) == DIR_DELETED) || (attr == DIR_ATTR_LONG_NAME) ||
		    ((attr & DIR_ATTR_NOT_FILE) != 0U)) {
			continue;
		}

		for (uint32_t k = 0U; k < DIR_NAME_LEN; k++) {
			name[k] = (char)disk_byte(vol->root, at + k);
		}

		if (memcmp(name, short_name, DIR_NAME_LEN) == 0) {
			*entry = at;
			return 0;
		}
	}

	return -ENOENT;
}

static int file_read(const char *short_name, uint8_t *buf, size_t size, size_t *len)
{
	struct volume vol;
	uint32_t file_size;
	uint32_t cluster;
	uint32_t copied = 0U;
	uint32_t at;

	volume_get(&vol);
	if (entry_find(&vol, short_name, &at) != 0) {
		return -ENOENT;
	}

	file_size = disk_le32(vol.root, at + DIR_FILE_SIZE);
	cluster = disk_le16(vol.root, at + DIR_FIRST_CLUSTER);
	zassert_true(file_size <= size, "a file of %u bytes", file_size);
	while (copied < file_size) {
		const uint32_t n = MIN(vol.per_cluster * SECTOR_SIZE, file_size - copied);
		const uint32_t first = cluster_sector(&vol, cluster);

		zassert_true((cluster >= CLUSTER_FIRST) && (cluster < FAT12_END),
			     "the file's chain ends at %u of %u bytes", copied, file_size);
		for (uint32_t b = 0U; b < n; b++) {
			buf[copied + b] = disk_byte(first, b);
		}

		copied += n;
		cluster = fat12_next(vol.fat, cluster);
	}

	*len = file_size;

	return 0;
}

int disk_file_read(uint8_t *buf, size_t size, size_t *len)
{
	return file_read(FILE_SHORT_NAME, buf, size, len);
}

int disk_seed_read(uint8_t *buf, size_t size, size_t *len)
{
	return file_read(SEED_SHORT_NAME, buf, size, len);
}

int disk_loot_read(uint8_t *buf, size_t size, size_t *len)
{
	return file_read(LOOT_SHORT_NAME, buf, size, len);
}

/*
 * Sets the byte @p offset bytes into the disk from the start of @p sector. A
 * zero needs no slot where the sector has none: it reads as zeros already.
 */
static void disk_byte_set(uint32_t sector, uint32_t offset, uint8_t value)
{
	const uint32_t at = sector + (offset / SECTOR_SIZE);
	struct slot *slot = slot_find(at);

	if (slot == NULL) {
		if (value == 0U) {
			return;
		}

		ARRAY_FOR_EACH_PTR(slots, free_slot) {
			if (!free_slot->used) {
				slot = free_slot;
				break;
			}
		}

		zassert_not_null(slot, "no slot for sector %u", at);
		slot->used = true;
		slot->sector = at;
		memset(slot->data, 0, SECTOR_SIZE);
	}

	slot->data[offset % SECTOR_SIZE] = value;
}

/* Sets the entry of @p cluster to @p value in every copy of the FAT12 table. */
static void fat12_set(const struct volume *vol, uint32_t cluster, uint32_t value)
{
	const uint32_t at = cluster + (cluster / 2U);

	for (uint32_t k = 0U; k < vol->fat_count; k++) {
		const uint32_t fat = vol->fat + (k * vol->fat_sectors);
		uint16_t pair = disk_le16(fat, at);

		if ((cluster % 2U) == 0U) {
			pair = (uint16_t)((pair & 0xF000U) | (value & 0x0FFFU));
		} else {
			pair = (uint16_t)((pair & 0x000FU) | ((value & 0x0FFFU) << 4));
		}

		disk_byte_set(fat, at, (uint8_t)pair);
		disk_byte_set(fat, at + 1U, (uint8_t)(pair >> 8));
	}
}

/* The first free cluster. */
static uint32_t cluster_free(const struct volume *vol)
{
	for (uint32_t cluster = CLUSTER_FIRST; cluster < vol->cluster_end; cluster++) {
		if (fat12_next(vol->fat, cluster) == FAT12_FREE) {
			return cluster;
		}
	}

	zassert_unreachable("the volume is full");

	return 0U;
}

/* The offset of the root directory's first free entry. */
static uint32_t entry_free(const struct volume *vol)
{
	for (uint32_t i = 0U; i < vol->entries; i++) {
		const uint8_t first = disk_byte(vol->root, i * DIR_ENTRY_SIZE);

		if ((first == DIR_END) || (first == DIR_DELETED)) {
			return i * DIR_ENTRY_SIZE;
		}
	}

	zassert_unreachable("the root directory is full");

	return 0U;
}

void disk_seed_put(const uint8_t *data, size_t len)
{
	struct volume vol;
	uint32_t first = 0U;
	uint32_t last = 0U;
	size_t done = 0U;
	uint32_t at;

	volume_get(&vol);
	zassert_equal(entry_find(&vol, SEED_SHORT_NAME, &at), -ENOENT, "a seed file is there");

	while (done < len) {
		const uint32_t cluster = cluster_free(&vol);
		const uint32_t bytes = vol.per_cluster * SECTOR_SIZE;
		const size_t n = MIN(len - done, (size_t)bytes);

		fat12_set(&vol, cluster, FAT12_LAST);
		if (last == 0U) {
			first = cluster;
		} else {
			fat12_set(&vol, last, cluster);
		}

		for (uint32_t b = 0U; b < bytes; b++) {
			disk_byte_set(cluster_sector(&vol, cluster), b,
				      (b < n) ? data[done + b] : 0U);
		}

		last = cluster;
		done += n;
	}

	at = entry_free(&vol);
	for (uint32_t k = 0U; k < DIR_ENTRY_SIZE; k++) {
		disk_byte_set(vol.root, at + k,
			      (k < DIR_NAME_LEN) ? (uint8_t)SEED_SHORT_NAME[k] : 0U);
	}

	disk_byte_set(vol.root, at + DIR_ATTR, DIR_ATTR_ARCHIVE);
	disk_byte_set(vol.root, at + DIR_FIRST_CLUSTER, (uint8_t)first);
	disk_byte_set(vol.root, at + DIR_FIRST_CLUSTER + 1U, (uint8_t)(first >> 8));
	for (uint32_t k = 0U; k < 4U; k++) {
		disk_byte_set(vol.root, at + DIR_FILE_SIZE + k, (uint8_t)(len >> (8U * k)));
	}
}

void disk_seed_remove(void)
{
	struct volume vol;
	uint32_t cluster;
	uint32_t at;

	volume_get(&vol);
	zassert_ok(entry_find(&vol, SEED_SHORT_NAME, &at), "no seed file is there");

	cluster = disk_le16(vol.root, at + DIR_FIRST_CLUSTER);
	while ((cluster >= CLUSTER_FIRST) && (cluster < FAT12_END)) {
		const uint32_t next = fat12_next(vol.fat, cluster);

		fat12_set(&vol, cluster, FAT12_FREE);
		cluster = next;
	}

	disk_byte_set(vol.root, at, DIR_DELETED);
}

void disk_seed_unreadable(bool unreadable)
{
	struct volume vol;
	uint32_t cluster;
	uint32_t at;

	if (!unreadable) {
		unreadable_count = 0U;
		return;
	}

	volume_get(&vol);
	zassert_ok(entry_find(&vol, SEED_SHORT_NAME, &at), "no seed file is there");
	cluster = disk_le16(vol.root, at + DIR_FIRST_CLUSTER);
	zassert_true((cluster >= CLUSTER_FIRST) && (cluster < FAT12_END),
		     "the seed file has no cluster");
	unreadable_first = cluster_sector(&vol, cluster);
	unreadable_count = vol.per_cluster;
}
