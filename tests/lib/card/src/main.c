/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The card read against a disk of the test: 1 MiB of RAM registered as "SD". On demand its
 * initialisation finds no card, fails or waits, its reads fail from a chosen sector on, and its
 * status reports it not initialised from a chosen status call on. It counts the
 * initialisations, status calls, reads, writes and DEINITs that reach it, and keeps the highest
 * reference count that its reads saw. Each test prepares its volume with the file system of the
 * tree before the read under test.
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
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <ff.h>

#include <plugnpwn/card.h>

#define DISK_NAME    "SD"
#define MOUNT_POINT  "/SD:"
#define FILE_PATH    MOUNT_POINT "/FILE.BIN"
#define SECTOR_SIZE  512U
#define SECTOR_COUNT 2048U
#define BUFFER_SIZE  ((size_t)CONFIG_PNP_CARD_BUFFER_SIZE)

/* How long the slow card takes to initialise. */
#define SLOW_INIT_MS 300

/* A first faulty sector or status call that the disk never reaches. */
#define NO_FAILURE UINT32_MAX

/* The read's own reference and the mount's: any above them is a power-on by FatFs. */
#define READ_REFS 2U

/* How the disk behaves, and what reached it. */
struct disk_state {
	int init_err;
	int32_t init_delay_ms;
	uint32_t fail_from;
	uint32_t uninit_from;
	bool initialised;
	uint32_t inits;
	uint32_t status_calls;
	uint32_t reads;
	uint32_t writes;
	uint32_t deinits;
	uint32_t peak_refs;
};

static struct disk_state disk_state;
static uint8_t disk_image[SECTOR_COUNT * SECTOR_SIZE];

static bool in_disk(uint32_t sector, uint32_t count)
{
	return (sector < SECTOR_COUNT) && (count <= (SECTOR_COUNT - sector));
}

static int test_disk_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	disk_state.inits++;
	if (disk_state.init_delay_ms > 0) {
		(void)k_msleep(disk_state.init_delay_ms);
	}
	if (disk_state.init_err == 0) {
		disk_state.initialised = true;
	}

	return disk_state.init_err;
}

static int test_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	disk_state.status_calls++;
	if (disk_state.status_calls >= disk_state.uninit_from) {
		/* The chosen fault: initialised or not, the disk reports that it is not. */
		return DISK_STATUS_UNINIT;
	}

	return disk_state.initialised ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
}

static int test_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	disk_state.peak_refs = MAX(disk_state.peak_refs, (uint32_t)disk->refcnt);
	disk_state.reads++;
	if (!in_disk(sector, count) || ((sector + count) > disk_state.fail_from)) {
		return -EIO;
	}
	memcpy(buf, &disk_image[sector * SECTOR_SIZE], count * SECTOR_SIZE);

	return 0;
}

static int test_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			   uint32_t count)
{
	ARG_UNUSED(disk);

	disk_state.writes++;
	if (!in_disk(sector, count)) {
		return -EIO;
	}
	memcpy(&disk_image[sector * SECTOR_SIZE], buf, count * SECTOR_SIZE);

	return 0;
}

static int test_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	int ret = 0;

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
		ret = test_disk_init(disk);
		break;
	case DISK_IOCTL_CTRL_DEINIT:
		disk_state.deinits++;
		disk_state.initialised = false;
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

/* The test's own mount, with which it prepares each volume. */
static FATFS prep_fat;
static struct fs_mount_t prep_mnt = {
	.type = FS_FATFS,
	.mnt_point = MOUNT_POINT,
	.fs_data = &prep_fat,
};
static bool prep_mounted;

/* Byte i of a test file: a sequence that no FAT structure holds. */
static uint8_t pattern_byte(size_t i)
{
	return (uint8_t)((((uint32_t)i + 1U) * 2654435761U) >> 24);
}

/*
 * Formats the disk and, with_file set, writes FILE_PATH of len bytes. Leaves no mount and no
 * reference, and clears the counters.
 */
static void prepare(bool with_file, size_t len)
{
	static uint8_t chunk[SECTOR_SIZE];
	struct fs_file_t file;
	size_t done = 0U;
	size_t n;

	zassert_ok(fs_mkfs(FS_FATFS, (uintptr_t)DISK_NAME ":", NULL, 0));
	zassert_ok(fs_mount(&prep_mnt));
	prep_mounted = true;

	if (with_file) {
		fs_file_t_init(&file);
		zassert_ok(fs_open(&file, FILE_PATH, FS_O_CREATE | FS_O_WRITE));
		while (done < len) {
			n = MIN(len - done, sizeof(chunk));
			for (size_t i = 0U; i < n; i++) {
				chunk[i] = pattern_byte(done + i);
			}
			zassert_equal(fs_write(&file, chunk, n), (ssize_t)n);
			done += n;
		}
		zassert_ok(fs_close(&file));
	}

	zassert_ok(fs_unmount(&prep_mnt));
	prep_mounted = false;

	/* fs_mkfs() powered the disk on and kept that reference. */
	zassert_ok(disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_equal(test_disk.refcnt, 0U);

	disk_state.inits = 0U;
	disk_state.status_calls = 0U;
	disk_state.reads = 0U;
	disk_state.writes = 0U;
	disk_state.deinits = 0U;
	disk_state.peak_refs = 0U;
}

/* The first sector of the test file's data, or SECTOR_COUNT when no sector starts with it. */
static uint32_t file_first_sector(void)
{
	uint8_t head[16];
	uint32_t sector = 0U;

	for (size_t i = 0U; i < sizeof(head); i++) {
		head[i] = pattern_byte(i);
	}
	while ((sector < SECTOR_COUNT) &&
	       (memcmp(&disk_image[sector * SECTOR_SIZE], head, sizeof(head)) != 0)) {
		sector++;
	}

	return sector;
}

static bool image_is_zero(void)
{
	size_t i = 0U;

	while ((i < sizeof(disk_image)) && (disk_image[i] == 0U)) {
		i++;
	}

	return i == sizeof(disk_image);
}

static void read_card(struct pnp_card_result *res)
{
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, res);
}

/* What every read leaves: no reference, no write, and this many DEINITs at the disk. */
static void assert_disk_released(uint32_t deinits)
{
	zassert_equal(disk_state.deinits, deinits, "DEINITs: %u", disk_state.deinits);
	zassert_equal(test_disk.refcnt, 0U, "references: %u", (unsigned int)test_disk.refcnt);
	zassert_equal(disk_state.writes, 0U, "writes: %u", disk_state.writes);
}

static void assert_file_read(const struct pnp_card_result *res, size_t len)
{
	const uint8_t *data = pnp_card_data();
	size_t i = 0U;

	zassert_equal(res->status, PNP_CARD_OK, "status %d, err %d", res->status, res->err);
	zassert_equal(res->err, 0);
	zassert_equal(res->len, len, "len %zu", res->len);

	while ((i < len) && (data[i] == pattern_byte(i))) {
		i++;
	}
	zassert_equal(i, len, "byte %zu differs", i);
}

static void check_file_of_length(size_t len)
{
	struct pnp_card_result res;

	prepare(true, len);
	read_card(&res);

	assert_file_read(&res, len);
	assert_disk_released(1U);
}

static void *card_suite_setup(void)
{
	zassert_ok(disk_access_register(&test_disk));

	return NULL;
}

static void card_suite_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A test that stopped half-way leaves no mount and no reference to the next one. */
	if (prep_mounted) {
		(void)fs_unmount(&prep_mnt);
		prep_mounted = false;
	}
	if (test_disk.refcnt != 0U) {
		bool force = true;

		(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, &force);
	}

	memset(disk_image, 0, sizeof(disk_image));
	disk_state = (struct disk_state){
		.fail_from = NO_FAILURE,
		.uninit_from = NO_FAILURE,
	};
}

ZTEST_SUITE(card, NULL, card_suite_setup, card_suite_before, NULL, NULL);

ZTEST(card, test_absent_card_is_no_card)
{
	struct pnp_card_result res;

	disk_state.init_err = -ENODEV;
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_CARD);
	zassert_equal(res.err, -ENODEV);
	zassert_equal(res.len, 0U);
	zassert_equal(disk_state.inits, 1U);
	assert_disk_released(0U);
}

ZTEST(card, test_failing_init_is_no_card)
{
	struct pnp_card_result res;

	disk_state.init_err = -EIO;
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_CARD);
	zassert_equal(res.err, -EIO);
	zassert_equal(disk_state.inits, 1U);
	assert_disk_released(0U);
}

ZTEST(card, test_slow_init_is_waited_for)
{
	struct pnp_card_result res;
	int64_t start;

	prepare(true, 4096U);
	disk_state.init_delay_ms = SLOW_INIT_MS;

	start = k_uptime_get();
	read_card(&res);

	/* Kernel time against kernel time: the sleep of the initialisation is never shorter. */
	zassert_true(k_uptime_delta(&start) >= SLOW_INIT_MS);
	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
}

ZTEST(card, test_disk_without_volume_is_no_volume)
{
	struct pnp_card_result res;

	/* The disk is all zeros: it holds no FAT volume. */
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_VOLUME);
	zassert_equal(res.err, -ENODEV);
	zassert_true(disk_state.reads > 0U);
	zassert_true(image_is_zero(), "the disk changed");
	assert_disk_released(1U);
}

ZTEST(card, test_volume_without_file_is_no_file)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_FILE);
	zassert_equal(res.err, -ENOENT);
	assert_disk_released(1U);
}

ZTEST(card, test_two_byte_file_is_read)
{
	check_file_of_length(2U);
}

ZTEST(card, test_odd_length_file_is_read)
{
	check_file_of_length(1001U);
}

ZTEST(card, test_4096_byte_file_is_read)
{
	check_file_of_length(4096U);
}

ZTEST(card, test_buffer_sized_file_is_read)
{
	check_file_of_length(BUFFER_SIZE);
}

ZTEST(card, test_file_over_buffer_is_bad_file)
{
	struct pnp_card_result res;

	prepare(true, BUFFER_SIZE + 1U);
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_BAD_FILE);
	zassert_equal(res.err, -EFBIG);
	zassert_equal(res.len, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_empty_file_is_read)
{
	check_file_of_length(0U);
}

ZTEST(card, test_read_error_in_file_is_bad_file)
{
	struct pnp_card_result res;
	uint32_t sector;

	prepare(true, 4096U);
	sector = file_first_sector();
	zassert_true(sector < SECTOR_COUNT, "the file's data are not on the disk");
	disk_state.fail_from = sector;

	read_card(&res);

	zassert_equal(res.status, PNP_CARD_BAD_FILE);
	zassert_equal(res.err, -EIO);
	zassert_equal(res.len, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_read_error_at_mount_is_no_card)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	disk_state.fail_from = 0U;

	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_CARD);
	zassert_equal(res.err, -EIO);
	assert_disk_released(1U);
}

ZTEST(card, test_uninit_status_during_read_releases_disk)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	/*
	 * The mount makes no status call, so the first is the stat's. From it on, the disk reports
	 * that it is not initialised, and FatFs powers it on again at the stat and at the open.
	 */
	disk_state.uninit_from = 1U;

	read_card(&res);

	/* Whatever the result: FatFs took the disk again, and every reference was given back. */
	zassert_true(disk_state.peak_refs > READ_REFS, "references: at most %u",
		     disk_state.peak_refs);
	assert_disk_released(1U);

	/* With the status normal again, the next read starts the disk afresh. */
	disk_state.uninit_from = NO_FAILURE;
	disk_state.inits = 0U;
	disk_state.deinits = 0U;

	read_card(&res);

	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
}

ZTEST(card, test_null_argument_changes_nothing)
{
	struct pnp_card_result res = {
		.status = PNP_CARD_BAD_FILE,
		.err = 1,
		.len = 1U,
	};

	/* Only the default run-time checks return on a NULL argument. */
	zassume_true(IS_ENABLED(CONFIG_RUNTIME_ERROR_CHECKS));

	pnp_card_read(NULL, MOUNT_POINT, FILE_PATH, &res);
	pnp_card_read(DISK_NAME, NULL, FILE_PATH, &res);
	pnp_card_read(DISK_NAME, MOUNT_POINT, NULL, &res);
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL);

	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(res.status, PNP_CARD_BAD_FILE);
	zassert_equal(res.err, 1);
	zassert_equal(res.len, 1U);
}
