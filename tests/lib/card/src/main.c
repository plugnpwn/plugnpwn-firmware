/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The card library against a disk of the test: 1 MiB of RAM registered as "SD". On demand its
 * initialisation finds no card, fails or waits, and one chosen initialisation fails or waits
 * otherwise than the others; after a failed initialisation its status reports not initialised,
 * as a card that is there, or no medium, or fails itself. Its reads and its writes fail from a
 * chosen sector on, it loses every write after a chosen number of them, as a power cut would, and
 * its status reports it not initialised from a chosen status call on. It counts the
 * initialisations, status calls, reads, writes, syncs and DEINITs that reach it, and keeps
 * the highest reference count that its reads saw. While a test watches the card's token, it also
 * counts the initialisations, reads, writes and DEINITs that found the token free. Each test
 * prepares its volume with the file system of the tree before the call under test, and checks
 * what a write left with a mount of its own.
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
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <ff.h>

#include <plugnpwn/card.h>

#define DISK_NAME    "SD"
#define MOUNT_POINT  "/SD:"
#define FILE_PATH    MOUNT_POINT "/FILE.BIN"
#define FILE_ENTRY   "FILE    BIN"
#define LOG_PATH     MOUNT_POINT "/LOG.TXT"
#define NEW_PATH     MOUNT_POINT "/NEW.BIN"
#define NEW_ENTRY    "NEW     BIN"
#define FILL_PATH    MOUNT_POINT "/FILL.BIN"
#define DIR_PATH     MOUNT_POINT "/DIR"
#define SECTOR_SIZE  512U
#define SECTOR_COUNT 2048U
#define BUFFER_SIZE  ((size_t)CONFIG_PNP_CARD_BUFFER_SIZE)

/* How long the slow card takes to initialise. */
#define SLOW_INIT_MS 300

/* The tries that a card which is there gets when its initialisation fails at once. */
#define INIT_TRIES ((CONFIG_PNP_CARD_INIT_RETRY_MS > 0) ? 2U : 1U)

/* A failed initialisation that lasts past the bound of a second try. */
#define PAST_BOUND_MS (CONFIG_PNP_CARD_INIT_RETRY_MS + SLOW_INIT_MS)

/* A failed initialisation that ends short of that bound, where the bound leaves room for it. */
#define BELOW_BOUND_MS (CONFIG_PNP_CARD_INIT_RETRY_MS - SLOW_INIT_MS)

/* A first faulty sector or status call that the disk never reaches. */
#define NO_FAILURE UINT32_MAX

/* The call's own reference and the mount's: any above them is a power-on by FatFs. */
#define CALL_REFS 2U

/* The data that the writes under test take their bytes from. */
#define DATA_SIZE 16384U

/* What a full volume leaves free for the write under test: whole clusters. */
#define FULL_GAP 8192U

/* The token's waits: one that runs out, the give that ends one, and one that never runs out. */
#define TOKEN_WAIT_MS 100
#define TOKEN_GIVE_MS 50
#define TOKEN_LONG_MS 2000

/* The stack of the thread that measures the calls. */
#define MEASURE_STACK_SIZE 4096

/*
 * Where the boot sector of FAT12 and FAT16 keeps the layout, and what a directory entry holds:
 * its name, whose first byte also marks a deleted entry, and its attributes.
 */
#define BPB_RSVD_SEC_CNT 14
#define BPB_NUM_FATS     16
#define BPB_ROOT_ENT_CNT 17
#define BPB_FAT_SZ16     22
#define DIR_ENTRY_SIZE   32U
#define DIR_NAME_SIZE    11U
#define DIR_DELETED      0xe5U
#define DIR_ATTR         11U
#define ATTR_READ_ONLY   0x01U
#define ATTR_VOLUME_ID   0x08U
#define ATTR_ARCHIVE     0x20U

/* How the disk behaves, and what reached it. */
struct disk_state {
	int init_err;
	int32_t init_delay_ms;
	/*
	 * The initialisation, counted from 1 since the counts were cleared, that ends with
	 * init_at_err after init_at_delay_ms instead; 0 for none.
	 */
	uint32_t init_at;
	int init_at_err;
	int32_t init_at_delay_ms;
	/*
	 * What the status reports after a failed initialisation: with 0 not initialised, a card
	 * that is there; otherwise this, no medium or an error of the call.
	 */
	int failed_status;
	bool init_failed;
	uint32_t fail_from;
	uint32_t write_fail_from;
	uint32_t cut_after;
	uint32_t uninit_from;
	bool initialised;
	uint32_t inits;
	uint32_t status_calls;
	uint32_t reads;
	uint32_t writes;
	uint32_t syncs;
	uint32_t deinits;
	uint32_t peak_refs;
	bool watch_token;
	uint32_t token_free;
};

static struct disk_state disk_state;
static uint8_t disk_image[SECTOR_COUNT * SECTOR_SIZE];
static uint8_t write_data[DATA_SIZE];

static bool in_disk(uint32_t sector, uint32_t count)
{
	return (sector < SECTOR_COUNT) && (count <= (SECTOR_COUNT - sector));
}

/* While the test watches the token, counts a disk call that finds it free, and leaves it free. */
static void check_token(void)
{
	if (disk_state.watch_token && (pnp_card_take(K_NO_WAIT) == 0)) {
		disk_state.token_free++;
		pnp_card_give();
	}
}

static int test_disk_init(struct disk_info *disk)
{
	int32_t delay_ms = disk_state.init_delay_ms;
	int err = disk_state.init_err;

	ARG_UNUSED(disk);

	check_token();
	disk_state.inits++;
	if (disk_state.inits == disk_state.init_at) {
		err = disk_state.init_at_err;
		delay_ms = disk_state.init_at_delay_ms;
	}
	if (delay_ms > 0) {
		(void)k_msleep(delay_ms);
	}
	disk_state.init_failed = (err != 0);
	if (err == 0) {
		disk_state.initialised = true;
	}

	return err;
}

static int test_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	disk_state.status_calls++;
	if (disk_state.status_calls >= disk_state.uninit_from) {
		/* The chosen fault: initialised or not, the disk reports that it is not. */
		return DISK_STATUS_UNINIT;
	}
	if (disk_state.init_failed && (disk_state.failed_status != 0)) {
		return disk_state.failed_status;
	}

	return disk_state.initialised ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
}

static int test_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	check_token();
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

	check_token();
	disk_state.writes++;
	if (!in_disk(sector, count) || ((sector + count) > disk_state.write_fail_from)) {
		return -EIO;
	}
	/* A write after the cut is lost without an error, as if the power had gone. */
	if (disk_state.writes > disk_state.cut_after) {
		return 0;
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
		check_token();
		disk_state.deinits++;
		disk_state.initialised = false;
		break;
	case DISK_IOCTL_CTRL_SYNC:
		disk_state.syncs++;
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

/*
 * The disk of the FAT32 cases, which they give the same name: more sectors than the smallest
 * FAT32 volume takes, of which only those written with data are kept in RAM. FAT32 needs more
 * than 65525 clusters, which with clusters of one sector and two FATs takes at least 66600
 * sectors. A sector never written, or last written with zeros, reads as zeros. It counts the
 * reads and writes that reach it, and keeps the most sectors that it held at once. As the other
 * disk does, it fails every write from a chosen sector on.
 */
#define FAT32_SECTOR_COUNT 66700U
#define FAT32_KEPT_MAX     64U

static struct {
	uint32_t sector;
	uint8_t data[SECTOR_SIZE];
} fat32_kept[FAT32_KEPT_MAX];
static size_t fat32_kept_count;
static size_t fat32_kept_peak;

/* The index of the kept sector, or fat32_kept_count when the sector is not kept. */
static size_t fat32_find(uint32_t sector)
{
	size_t i = 0U;

	while ((i < fat32_kept_count) && (fat32_kept[i].sector != sector)) {
		i++;
	}

	return i;
}

static bool fat32_in_disk(uint32_t sector, uint32_t count)
{
	return (sector < FAT32_SECTOR_COUNT) && (count <= (FAT32_SECTOR_COUNT - sector));
}

static bool sector_is_zero(const uint8_t *data)
{
	size_t i = 0U;

	while ((i < SECTOR_SIZE) && (data[i] == 0U)) {
		i++;
	}

	return i == SECTOR_SIZE;
}

static int fat32_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	ARG_UNUSED(disk);

	disk_state.reads++;
	if (!fat32_in_disk(sector, count)) {
		return -EIO;
	}
	for (uint32_t i = 0U; i < count; i++) {
		const size_t at = fat32_find(sector + i);

		if (at < fat32_kept_count) {
			memcpy(&buf[i * SECTOR_SIZE], fat32_kept[at].data, SECTOR_SIZE);
		} else {
			memset(&buf[i * SECTOR_SIZE], 0, SECTOR_SIZE);
		}
	}

	return 0;
}

static int fat32_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			    uint32_t count)
{
	ARG_UNUSED(disk);

	disk_state.writes++;
	if (!fat32_in_disk(sector, count) || ((sector + count) > disk_state.write_fail_from)) {
		return -EIO;
	}
	for (uint32_t i = 0U; i < count; i++) {
		const uint8_t *data = &buf[i * SECTOR_SIZE];
		const size_t at = fat32_find(sector + i);

		if (sector_is_zero(data)) {
			/* A sector of zeros is not kept: the last kept sector takes its place. */
			if (at < fat32_kept_count) {
				fat32_kept_count--;
				fat32_kept[at] = fat32_kept[fat32_kept_count];
			}
			continue;
		}
		if (at == fat32_kept_count) {
			if (fat32_kept_count == FAT32_KEPT_MAX) {
				printk("the FAT32 disk keeps at most %u sectors\n", FAT32_KEPT_MAX);
				return -ENOSPC;
			}
			fat32_kept[at].sector = sector + i;
			fat32_kept_count++;
			fat32_kept_peak = MAX(fat32_kept_peak, fat32_kept_count);
		}
		memcpy(fat32_kept[at].data, data, SECTOR_SIZE);
	}

	return 0;
}

/* The disk's control operations, with the size of the FAT32 disk. */
static int fat32_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	if (cmd == DISK_IOCTL_GET_SECTOR_COUNT) {
		*(uint32_t *)buf = FAT32_SECTOR_COUNT;
		return 0;
	}

	return test_disk_ioctl(disk, cmd, buf);
}

static const struct disk_operations fat32_disk_ops = {
	.init = test_disk_init,
	.status = test_disk_status,
	.read = fat32_disk_read,
	.write = fat32_disk_write,
	.ioctl = fat32_disk_ioctl,
};

/* FAT32 with clusters of one sector and two FATs, without a partition table. */
static MKFS_PARM fat32_format = {
	.fmt = FM_FAT32 | FM_SFD,
	.n_fat = 2U,
	.au_size = SECTOR_SIZE,
};

/* The format that prepare() gives the volume: NULL for the file system's default, FAT12 here. */
static MKFS_PARM *volume_format;

/* The test's own mount, with which it prepares each volume and checks what a call left. */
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

/* Byte i of the data of a write: another such sequence. */
static uint8_t data_byte(size_t i)
{
	return (uint8_t)((((uint32_t)i + 1U) * 2246822519U) >> 24);
}

/* Clears what reached the disk, before the call under test. */
static void reset_counts(void)
{
	disk_state.inits = 0U;
	disk_state.status_calls = 0U;
	disk_state.reads = 0U;
	disk_state.writes = 0U;
	disk_state.syncs = 0U;
	disk_state.deinits = 0U;
	disk_state.peak_refs = 0U;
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

	zassert_ok(fs_mkfs(FS_FATFS, (uintptr_t)DISK_NAME ":", volume_format, 0));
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

	reset_counts();
}

/* Mounts the volume with the test's own mount, to prepare it or to check what a call left. */
static void test_mount(void)
{
	zassert_ok(fs_mount(&prep_mnt));
	prep_mounted = true;
}

/* The unmount's power-off gives the mount's reference back: no reference stays. */
static void test_unmount(void)
{
	zassert_ok(fs_unmount(&prep_mnt));
	prep_mounted = false;
	zassert_equal(test_disk.refcnt, 0U, "references: %u", (unsigned int)test_disk.refcnt);
}

/*
 * Fills the volume with a file of the test, of zeros, so that exactly gap bytes stay free, and
 * clears the counters. Returns the length of that file.
 */
static size_t fill_volume(size_t gap)
{
	static uint8_t chunk[4096];
	struct fs_statvfs st;
	struct fs_file_t file;
	size_t len;
	size_t left;
	size_t n;

	test_mount();
	zassert_ok(fs_statvfs(MOUNT_POINT, &st));
	zassert_equal(gap % st.f_frsize, 0U, "clusters of %lu bytes", st.f_frsize);
	zassert_true((st.f_bfree * st.f_frsize) > gap, "%lu clusters free", st.f_bfree);
	len = (st.f_bfree * st.f_frsize) - gap;
	left = len;

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, FILL_PATH, FS_O_CREATE | FS_O_WRITE));
	while (left > 0U) {
		n = MIN(left, sizeof(chunk));
		zassert_equal(fs_write(&file, chunk, n), (ssize_t)n);
		left -= n;
	}
	zassert_ok(fs_close(&file));

	zassert_ok(fs_statvfs(MOUNT_POINT, &st));
	zassert_equal(st.f_bfree * st.f_frsize, gap, "%lu clusters free", st.f_bfree);
	test_unmount();

	reset_counts();

	return len;
}

/* Checks with the test's own mount that the file of fill_volume() holds its len zeros still. */
static void assert_fill_kept(size_t len)
{
	static uint8_t chunk[SECTOR_SIZE];
	struct fs_dirent entry;
	struct fs_file_t file;

	test_mount();
	zassert_ok(fs_stat(FILL_PATH, &entry));
	zassert_equal(entry.size, len, "size %zu", entry.size);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, FILL_PATH, FS_O_READ));
	for (size_t done = 0U; done < len; done += sizeof(chunk)) {
		zassert_equal(fs_read(&file, chunk, sizeof(chunk)), (ssize_t)sizeof(chunk));
		zassert_true(sector_is_zero(chunk), "the file changed at byte %zu", done);
	}
	zassert_ok(fs_close(&file));
	test_unmount();
}

/* The bytes that the volume has free, as the test's own mount counts them. */
static size_t free_bytes(void)
{
	struct fs_statvfs st;

	test_mount();
	zassert_ok(fs_statvfs(MOUNT_POINT, &st));
	test_unmount();

	return st.f_bfree * st.f_frsize;
}

/* The first sector of the root directory of the FAT12 or FAT16 volume that fs_mkfs() made. */
static uint32_t root_dir_sector(void)
{
	const uint16_t fat_size = sys_get_le16(&disk_image[BPB_FAT_SZ16]);

	/* FAT32 keeps its root directory in clusters, and its FAT size elsewhere. */
	zassert_not_equal(fat_size, 0U, "not a FAT12 or FAT16 volume");

	return sys_get_le16(&disk_image[BPB_RSVD_SEC_CNT]) +
	       ((uint32_t)disk_image[BPB_NUM_FATS] * fat_size);
}

/* The offset in the image just past the root directory, whose size FAT12 and FAT16 fix. */
static size_t root_dir_end(void)
{
	return ((size_t)root_dir_sector() * SECTOR_SIZE) +
	       ((size_t)sys_get_le16(&disk_image[BPB_ROOT_ENT_CNT]) * DIR_ENTRY_SIZE);
}

/* The first sector of the data area, which follows the root directory. */
static uint32_t data_first_sector(void)
{
	return (uint32_t)DIV_ROUND_UP(root_dir_end(), SECTOR_SIZE);
}

/* The offset in the image of the root directory's entry whose 11-byte name is name. */
static size_t root_entry(const char *name)
{
	const size_t end = root_dir_end();
	size_t at = (size_t)root_dir_sector() * SECTOR_SIZE;

	while ((at < end) && (memcmp(&disk_image[at], name, DIR_NAME_SIZE) != 0)) {
		at += DIR_ENTRY_SIZE;
	}
	zassert_true(at < end, "no entry %s in the root directory", name);

	return at;
}

/* Gives every free entry of the root directory an empty file of its own, so that none is left. */
static void fill_root_dir(void)
{
	const size_t end = root_dir_end();
	char name[DIR_NAME_SIZE + 1U];
	unsigned int files = 0U;

	for (size_t at = (size_t)root_dir_sector() * SECTOR_SIZE; at < end; at += DIR_ENTRY_SIZE) {
		if ((disk_image[at] == 0U) || (disk_image[at] == DIR_DELETED)) {
			(void)snprintk(name, sizeof(name), "F%07uBIN", files);
			files++;
			memset(&disk_image[at], 0, DIR_ENTRY_SIZE);
			memcpy(&disk_image[at], name, DIR_NAME_SIZE);
			disk_image[at + DIR_ATTR] = ATTR_ARCHIVE;
		}
	}
	zassert_true(files > 0U, "the root directory was full already");
}

/*
 * Puts a volume label into the first free entry of the root directory, where a host that labels
 * the volume puts it. Returns the entry's offset in the image.
 */
static size_t put_label(void)
{
	static const char label[DIR_NAME_SIZE + 1U] = "PLUGNPWN   ";
	const size_t root = (size_t)root_dir_sector() * SECTOR_SIZE;
	size_t at = root;

	while ((at < (root + SECTOR_SIZE)) && (disk_image[at] != 0U)) {
		at += DIR_ENTRY_SIZE;
	}
	zassert_true(at < (root + SECTOR_SIZE), "no free entry in the root directory");

	memset(&disk_image[at], 0, DIR_ENTRY_SIZE);
	memcpy(&disk_image[at], label, DIR_NAME_SIZE);
	disk_image[at + DIR_ATTR] = ATTR_VOLUME_ID;

	return at;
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

/* No card: each initialisation finds none, and the status then reports no medium. */
static void card_absent(void)
{
	disk_state.init_err = -ENODEV;
	disk_state.failed_status = DISK_STATUS_NOMEDIA;
}

static void read_card(struct pnp_card_result *res)
{
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, res);
}

/* A write of the first len bytes of the data, without a wait for the token. */
static void write_card(const char *path, size_t len, enum pnp_card_write_mode mode,
		       struct pnp_card_result *res)
{
	pnp_card_write(DISK_NAME, MOUNT_POINT, path, write_data, len, mode, K_NO_WAIT, res);
}

static void remove_card(const char *path, struct pnp_card_result *res)
{
	pnp_card_remove(DISK_NAME, MOUNT_POINT, path, K_NO_WAIT, res);
}

static void assert_token_free(void)
{
	zassert_ok(pnp_card_take(K_NO_WAIT), "the token is held");
	pnp_card_give();
}

/* What every call leaves: no reference, this many DEINITs at the disk, and the token free. */
static void assert_released(uint32_t deinits)
{
	zassert_equal(disk_state.deinits, deinits, "DEINITs: %u", disk_state.deinits);
	zassert_equal(test_disk.refcnt, 0U, "references: %u", (unsigned int)test_disk.refcnt);
	assert_token_free();
}

/* What a call that changes nothing leaves: the disk released, and no write. */
static void assert_disk_released(uint32_t deinits)
{
	assert_released(deinits);
	zassert_equal(disk_state.writes, 0U, "writes: %u", disk_state.writes);
}

static void assert_result(const struct pnp_card_result *res, enum pnp_card_status status, int err,
			  size_t len)
{
	zassert_equal(res->status, status, "status %d, err %d", res->status, res->err);
	zassert_equal(res->err, err, "err %d", res->err);
	zassert_equal(res->len, len, "len %zu", res->len);
}

/* What a write that succeeded leaves: the data written, the disk synced and released. */
static void assert_written(const struct pnp_card_result *res, size_t len)
{
	assert_result(res, PNP_CARD_OK, 0, len);
	zassert_true(disk_state.writes > 0U, "nothing was written");
	zassert_true(disk_state.syncs > 0U, "the disk was not synced");
	assert_released(1U);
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

/*
 * Checks with the test's own mount that the file at path holds len bytes: the first head bytes
 * of the test file's sequence, then the data of the writes from their start.
 */
static void assert_file_holds(const char *path, size_t head, size_t len)
{
	static uint8_t chunk[SECTOR_SIZE];
	struct fs_dirent entry;
	struct fs_file_t file;
	size_t done = 0U;
	ssize_t rc;

	test_mount();
	zassert_ok(fs_stat(path, &entry), "no file %s", path);
	zassert_equal(entry.type, FS_DIR_ENTRY_FILE);
	zassert_equal(entry.size, len, "size %zu", entry.size);

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, path, FS_O_READ));
	while (done < len) {
		rc = fs_read(&file, chunk, MIN(sizeof(chunk), len - done));
		zassert_true(rc > 0, "read: %d", (int)rc);
		for (size_t i = 0U; i < (size_t)rc; i++) {
			const size_t at = done + i;
			const uint8_t byte = (at < head) ? pattern_byte(at) : data_byte(at - head);

			zassert_equal(chunk[i], byte, "byte %zu differs", at);
		}
		done += (size_t)rc;
	}
	zassert_ok(fs_close(&file));
	test_unmount();
}

/* Checks with the test's own mount what fs_stat() gives for path, and the entry's type. */
static void assert_stat(const char *path, int err, enum fs_dir_entry_type type)
{
	struct fs_dirent entry = {0};

	test_mount();
	zassert_equal(fs_stat(path, &entry), err, "stat of %s", path);
	if (err == 0) {
		zassert_equal(entry.type, type, "type %d", entry.type);
	}
	test_unmount();
}

static void check_file_of_length(size_t len)
{
	struct pnp_card_result res;

	prepare(true, len);
	read_card(&res);

	assert_file_read(&res, len);
	assert_disk_released(1U);
}

/* Gives the token back from the system work queue, while the test waits in a call. */
static void give_token(struct k_work *work)
{
	ARG_UNUSED(work);

	pnp_card_give();
}

static K_WORK_DELAYABLE_DEFINE(give_work, give_token);

static K_THREAD_STACK_DEFINE(measure_stack, MEASURE_STACK_SIZE);
static struct k_thread measure_thread;
static struct pnp_card_result measure_res[3];

static void measure_read(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	read_card(&measure_res[0]);
}

/* A new file, an append to it, and a replace that removes it first. */
static void measure_writes(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	write_card(NEW_PATH, 4096U, PNP_CARD_REPLACE, &measure_res[0]);
	write_card(NEW_PATH, 1000U, PNP_CARD_APPEND, &measure_res[1]);
	write_card(NEW_PATH, 2048U, PNP_CARD_REPLACE, &measure_res[2]);
}

static void measure_remove(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	remove_card(NEW_PATH, &measure_res[0]);
}

/* A read of the first sector of the test file into a buffer of the test. */
static void measure_read_head(void *p1, void *p2, void *p3)
{
	static uint8_t head[SECTOR_SIZE];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pnp_card_read_head(DISK_NAME, MOUNT_POINT, FILE_PATH, head, sizeof(head), &measure_res[0]);
}

/* A read of the test file whole and of the first sector of NEW_PATH into a buffer of the test. */
static void measure_read_with_head(void *p1, void *p2, void *p3)
{
	static uint8_t head[SECTOR_SIZE];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, head, sizeof(head),
				&measure_res[0], &measure_res[1]);
}

/* Runs entry in a preemptible thread on a fresh stack: the bytes of the stack that it used. */
static size_t stack_used_by(k_thread_entry_t entry)
{
	size_t unused;

	(void)k_thread_create(&measure_thread, measure_stack, K_THREAD_STACK_SIZEOF(measure_stack),
			      entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_ok(k_thread_join(&measure_thread, K_SECONDS(10)), "the calls did not end");
	zassert_ok(k_thread_stack_space_get(&measure_thread, &unused));
	zassert_true(unused > 0U, "the stack was used up");

	return measure_thread.stack_info.size - unused;
}

static void *card_suite_setup(void)
{
	for (size_t i = 0U; i < sizeof(write_data); i++) {
		write_data[i] = data_byte(i);
	}

	zassert_ok(disk_access_register(&test_disk));

	return NULL;
}

static void card_suite_before(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A token test that stopped half-way leaves no give pending and the token free. */
	(void)k_work_cancel_delayable(&give_work);
	(void)pnp_card_take(K_NO_WAIT);
	pnp_card_give();

	/* A FAT32 case leaves its disk and its format behind. */
	test_disk.ops = &test_disk_ops;
	volume_format = NULL;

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
		.write_fail_from = NO_FAILURE,
		.cut_after = NO_FAILURE,
		.uninit_from = NO_FAILURE,
	};
}

ZTEST_SUITE(card, NULL, card_suite_setup, card_suite_before, NULL, NULL);

ZTEST(card, test_absent_card_is_no_card)
{
	struct pnp_card_result res;

	card_absent();
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_CARD);
	zassert_equal(res.err, -ENODEV);
	zassert_equal(res.len, 0U);
	/* A disk without a medium gets no second try. */
	zassert_equal(disk_state.inits, 1U);
	assert_disk_released(0U);
}

ZTEST(card, test_failing_init_is_no_card)
{
	struct pnp_card_result res;

	/* A card that is there and fails both tries at once. */
	disk_state.init_err = -EIO;
	read_card(&res);

	zassert_equal(res.status, PNP_CARD_NO_CARD);
	zassert_equal(res.err, -EIO);
	zassert_equal(disk_state.inits, INIT_TRIES);
	assert_disk_released(0U);
}

/*
 * A card that is there and fails its first initialisation at once, as after a command that
 * failed its check: the second try initialises it, and the read goes on.
 */
ZTEST(card, test_init_failed_once_is_tried_again)
{
	struct pnp_card_result res;
	int64_t start;

	prepare(true, 4096U);
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;

	start = k_uptime_get();
	read_card(&res);
	TC_PRINT("a failed initialisation and a second try: the read took %lld ms\n",
		 k_uptime_delta(&start));

	zassert_equal(disk_state.inits, INIT_TRIES, "initialisations: %u", disk_state.inits);
	if (INIT_TRIES == 1U) {
		assert_result(&res, PNP_CARD_NO_CARD, -EIO, 0U);
		assert_disk_released(0U);
	} else {
		assert_file_read(&res, 4096U);
		assert_disk_released(1U);
	}
}

/* A card that is there and fails both tries: no card, with the error of the last try. */
ZTEST(card, test_init_failed_twice_is_no_card)
{
	struct pnp_card_result res;
	int64_t start;

	prepare(true, 4096U);
	disk_state.init_err = -ENOTSUP;
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;

	start = k_uptime_get();
	read_card(&res);
	TC_PRINT("two failed initialisations: the read took %lld ms\n", k_uptime_delta(&start));

	zassert_equal(disk_state.inits, INIT_TRIES, "initialisations: %u", disk_state.inits);
	assert_result(&res, PNP_CARD_NO_CARD, (INIT_TRIES == 1U) ? -EIO : -ENOTSUP, 0U);
	assert_disk_released(0U);
}

/* A failed initialisation after which the disk reports no medium: no card, and no second try. */
ZTEST(card, test_init_failed_without_medium_is_not_tried_again)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.failed_status = DISK_STATUS_NOMEDIA;

	read_card(&res);

	assert_result(&res, PNP_CARD_NO_CARD, -EIO, 0U);
	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	assert_disk_released(0U);
}

/* A failed initialisation after which the status call fails itself: no second try either. */
ZTEST(card, test_init_failed_with_failing_status_is_not_tried_again)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.failed_status = -EIO;

	read_card(&res);

	assert_result(&res, PNP_CARD_NO_CARD, -EIO, 0U);
	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	assert_disk_released(0U);
}

/*
 * A card that is there and fails its initialisation shortly before the bound: the failure still
 * counts as quick, and the second try initialises the card.
 */
ZTEST(card, test_init_failed_below_bound_is_tried_again)
{
	struct pnp_card_result res;
	int64_t start;
	int64_t took;

	/* Only a bound above the slow card's time leaves room for a failure short of it. */
	zassume_true(CONFIG_PNP_CARD_INIT_RETRY_MS > SLOW_INIT_MS);

	prepare(true, 4096U);
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.init_at_delay_ms = BELOW_BOUND_MS;

	start = k_uptime_get();
	read_card(&res);
	took = k_uptime_delta(&start);
	TC_PRINT("a failed initialisation after %d ms and a second try: the read took %lld ms\n",
		 BELOW_BOUND_MS, took);

	zassert_equal(disk_state.inits, 2U, "initialisations: %u", disk_state.inits);
	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
	/* Kernel time against kernel time: the sleep of the initialisation is never shorter. */
	zassert_true(took >= BELOW_BOUND_MS, "the read took %lld ms", took);
}

/*
 * A card that is there and fails its initialisation only after the bound, as one that never
 * leaves its busy state does: no second try, which would double the wait.
 */
ZTEST(card, test_slow_failed_init_is_not_tried_again)
{
	struct pnp_card_result res;
	int64_t start;
	int64_t took;

	prepare(true, 4096U);
	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -ENOTSUP;
	disk_state.init_at_delay_ms = PAST_BOUND_MS;

	start = k_uptime_get();
	read_card(&res);
	took = k_uptime_delta(&start);
	TC_PRINT("an initialisation that failed after %d ms: the read took %lld ms\n",
		 PAST_BOUND_MS, took);

	assert_result(&res, PNP_CARD_NO_CARD, -ENOTSUP, 0U);
	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	/* Kernel time against kernel time: the sleep of the initialisation is never shorter. */
	zassert_true(took >= PAST_BOUND_MS, "the read took %lld ms", took);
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
	zassert_true(disk_state.peak_refs > CALL_REFS, "references: at most %u",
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

	pnp_card_write(NULL, MOUNT_POINT, FILE_PATH, write_data, 1U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);
	pnp_card_write(DISK_NAME, NULL, FILE_PATH, write_data, 1U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);
	pnp_card_write(DISK_NAME, MOUNT_POINT, NULL, write_data, 1U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, 1U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, write_data, 1U, PNP_CARD_REPLACE,
		       K_NO_WAIT, NULL);

	pnp_card_remove(NULL, MOUNT_POINT, FILE_PATH, K_NO_WAIT, &res);
	pnp_card_remove(DISK_NAME, NULL, FILE_PATH, K_NO_WAIT, &res);
	pnp_card_remove(DISK_NAME, MOUNT_POINT, NULL, K_NO_WAIT, &res);
	pnp_card_remove(DISK_NAME, MOUNT_POINT, FILE_PATH, K_NO_WAIT, NULL);

	/* The disk's initialisation is called with the token held. */
	zassert_ok(pnp_card_take(K_NO_WAIT));
	zassert_equal(pnp_card_disk_init(NULL), -EINVAL);
	pnp_card_give();

	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(res.status, PNP_CARD_BAD_FILE);
	zassert_equal(res.err, 1);
	zassert_equal(res.len, 1U);
	assert_token_free();
}

ZTEST(card, test_replace_creates_file)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_written(&res, 1001U);
	assert_file_holds(FILE_PATH, 0U, 1001U);
}

ZTEST(card, test_replace_writes_existing_file_anew)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	/* Shorter than the file was, and none of its old bytes. */
	assert_written(&res, 1001U);
	assert_file_holds(FILE_PATH, 0U, 1001U);
}

ZTEST(card, test_append_creates_file)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);

	assert_written(&res, 100U);
	assert_file_holds(LOG_PATH, 0U, 100U);
}

ZTEST(card, test_append_adds_to_existing_file)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	write_card(FILE_PATH, 1000U, PNP_CARD_APPEND, &res);

	assert_written(&res, 1000U);
	assert_file_holds(FILE_PATH, 4096U, 5096U);
}

ZTEST(card, test_empty_write_creates_or_keeps_file)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	pnp_card_write(DISK_NAME, MOUNT_POINT, NEW_PATH, NULL, 0U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);

	assert_written(&res, 0U);
	assert_file_holds(NEW_PATH, 0U, 0U);

	/* An empty append leaves the file as it was. */
	reset_counts();
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, 0U, PNP_CARD_APPEND, K_NO_WAIT,
		       &res);

	assert_result(&res, PNP_CARD_OK, 0, 0U);
	assert_released(1U);
	assert_file_holds(FILE_PATH, 4096U, 4096U);
}

ZTEST(card, test_empty_replace_leaves_file_of_no_byte)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, 0U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);

	assert_written(&res, 0U);
	assert_file_holds(FILE_PATH, 0U, 0U);
}

ZTEST(card, test_remove_deletes_file)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	remove_card(FILE_PATH, &res);

	assert_result(&res, PNP_CARD_OK, 0, 0U);
	zassert_true(disk_state.writes > 0U, "nothing was written");
	zassert_true(disk_state.syncs > 0U, "the disk was not synced");
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);
}

ZTEST(card, test_remove_missing_file_is_no_file)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	remove_card(FILE_PATH, &res);

	assert_result(&res, PNP_CARD_NO_FILE, -ENOENT, 0U);
	assert_disk_released(1U);

	/* A directory of the path that does not exist gives the same. */
	reset_counts();
	remove_card(MOUNT_POINT "/NODIR/FILE.BIN", &res);

	assert_result(&res, PNP_CARD_NO_FILE, -ENOENT, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_remove_directory_is_refused)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	test_mount();
	zassert_ok(fs_mkdir(DIR_PATH));
	test_unmount();
	reset_counts();

	/* The directory is empty, which fs_unlink() alone would remove. */
	remove_card(DIR_PATH, &res);

	assert_result(&res, PNP_CARD_FAILED, -EISDIR, 0U);
	assert_disk_released(1U);
	assert_stat(DIR_PATH, 0, FS_DIR_ENTRY_DIR);
}

ZTEST(card, test_write_to_directory_is_failed)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	test_mount();
	zassert_ok(fs_mkdir(DIR_PATH));
	test_unmount();
	reset_counts();

	write_card(DIR_PATH, 100U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	write_card(DIR_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	assert_disk_released(2U);
	assert_stat(DIR_PATH, 0, FS_DIR_ENTRY_DIR);
}

ZTEST(card, test_read_only_file_is_kept)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	disk_image[root_entry(FILE_ENTRY) + DIR_ATTR] |= ATTR_READ_ONLY;

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	write_card(FILE_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	assert_disk_released(3U);
	assert_file_holds(FILE_PATH, 4096U, 4096U);
}

ZTEST(card, test_full_root_directory_is_failed)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	fill_root_dir();

	/* The root directory of FAT12 cannot grow: a new file finds no entry. */
	write_card(NEW_PATH, 100U, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_full_volume_is_full)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	(void)fill_volume(FULL_GAP);

	/* A replace keeps none of the data: the new file is removed, and its clusters freed. */
	write_card(FILE_PATH, 2U * FULL_GAP, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);
	zassert_true(disk_state.syncs > 0U, "the disk was not synced");
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);

	/* An append keeps the bytes that fitted, closed and synced: all that the replace freed. */
	reset_counts();
	write_card(LOG_PATH, 2U * FULL_GAP, PNP_CARD_APPEND, &res);

	assert_result(&res, PNP_CARD_FULL, -ENOSPC, FULL_GAP);
	zassert_true(disk_state.syncs > 0U, "the disk was not synced");
	assert_released(1U);
	assert_file_holds(LOG_PATH, 0U, FULL_GAP);
}

ZTEST(card, test_replace_at_full_volume_leaves_no_file)
{
	struct pnp_card_result res;
	size_t fill;

	prepare(true, 4096U);
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_OK, 0, 100U);
	fill = fill_volume(FULL_GAP);

	/* The removal frees the file's 4096 bytes; the data need more than these and the gap. */
	write_card(FILE_PATH, 2U * FULL_GAP, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);
	zassert_equal(free_bytes(), FULL_GAP + 4096U, "the clusters were not freed");

	/* Every other file is as it was. */
	assert_file_holds(LOG_PATH, 0U, 100U);
	assert_fill_kept(fill);
}

ZTEST(card, test_calls_on_disk_without_volume_are_no_volume)
{
	struct pnp_card_result res;

	/* The disk is all zeros: it holds no FAT volume, and no call may make one. */
	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_NO_VOLUME, -ENODEV, 0U);
	assert_disk_released(1U);

	reset_counts();
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_NO_VOLUME, -ENODEV, 0U);
	assert_disk_released(1U);

	reset_counts();
	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_NO_VOLUME, -ENODEV, 0U);
	assert_disk_released(1U);

	zassert_true(image_is_zero(), "the disk changed");
}

ZTEST(card, test_calls_to_absent_card_are_no_card)
{
	struct pnp_card_result res;

	card_absent();

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_NO_CARD, -ENODEV, 0U);

	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_NO_CARD, -ENODEV, 0U);

	/* One try for each call: a disk without a medium gets no second. */
	zassert_equal(disk_state.inits, 2U);
	assert_disk_released(0U);
}

ZTEST(card, test_write_error_is_failed)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	disk_state.write_fail_from = 0U;

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);
	zassert_true(disk_state.writes > 0U, "no write was tried");
	assert_released(1U);

	/* No write reached the disk: the file is as it was. */
	disk_state.write_fail_from = NO_FAILURE;
	assert_file_holds(FILE_PATH, 4096U, 4096U);
}

ZTEST(card, test_close_error_is_failed)
{
	struct pnp_card_result res;
	uint32_t first;

	prepare(false, 0U);
	/*
	 * The new file starts at the first sector of the data area, and every write after that
	 * sector fails. fs_write() writes the data's first whole sector itself and keeps the rest
	 * in FatFs's buffer, which only the close writes: the write succeeds, the close fails.
	 */
	first = data_first_sector();
	disk_state.write_fail_from = first + 1U;

	write_card(NEW_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);
	zassert_mem_equal(&disk_image[first * SECTOR_SIZE], write_data, SECTOR_SIZE,
			  "the write did not reach the disk");
	assert_released(1U);

	/* The close recorded no length, and the removal of the file failed as the close did. */
	disk_state.write_fail_from = NO_FAILURE;
	assert_file_holds(NEW_PATH, 0U, 0U);
}

ZTEST(card, test_uninit_status_during_write_releases_disk)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	/* From the first status call on, the disk reports that it is not initialised. */
	disk_state.uninit_from = 1U;

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	/* Whatever the result: FatFs took the disk again, and every reference was given back. */
	zassert_true(disk_state.peak_refs > CALL_REFS, "references: at most %u",
		     disk_state.peak_refs);
	assert_released(1U);
}

/* What a write that a power cut stopped left at FILE_PATH, as the test's own mount reads it. */
enum cut_outcome {
	CUT_NO_FILE,
	CUT_EMPTY,
	CUT_OLD,
	CUT_OLD_OVER_NEW,
	CUT_OLD_OVER_OTHER,
	CUT_UNREADABLE,
	CUT_NEW,
	CUT_OTHER,
	CUT_OUTCOMES,
};

static const char *const cut_outcome_names[CUT_OUTCOMES] = {
	[CUT_NO_FILE] = "no file",
	[CUT_EMPTY] = "an empty file",
	[CUT_OLD] = "the old file",
	[CUT_OLD_OVER_NEW] = "the old entry over new data",
	[CUT_OLD_OVER_OTHER] = "the old entry over another file's data",
	[CUT_UNREADABLE] = "a file whose read fails",
	[CUT_NEW] = "the new file",
	[CUT_OTHER] = "something else",
};

/* Where the data of the write of another file start in write_data: past those of every cut. */
#define OTHER_DATA_AT 8192U

/*
 * A write that the test cuts after each of its disk writes in turn: the length of the file
 * before it, 0 for none, the write, whether a cluster that a removal freed lies before the file,
 * and the outcomes that the library's header states for it.
 */
struct cut_case {
	const char *name;
	size_t old_len;
	size_t len;
	enum pnp_card_write_mode mode;
	bool hole;
	uint32_t outcomes;
};

/* What a cut leaves of a replace of a file: never part of the data. */
#define REPLACE_OUTCOMES (BIT(CUT_OLD) | BIT(CUT_NO_FILE) | BIT(CUT_EMPTY) | BIT(CUT_NEW))

/* An old directory entry over clusters that hold other bytes than the old file's. */
#define OLD_ENTRY_OVER_DATA (BIT(CUT_OLD_OVER_NEW) | BIT(CUT_OLD_OVER_OTHER))

/*
 * The file that the append finds ends inside a sector, which the append writes again. The file
 * of the last case lies within one cluster, behind a free cluster. After a mount, FAT12
 * looks for a free cluster from the start of the volume: the replace puts its data in that one,
 * and the removal frees the file's own cluster. A write of another file follows each of its cuts
 * and takes the first free cluster, which an entry left over a freed cluster would show.
 */
static const struct cut_case cut_cases[] = {
	{"a replace of a file", 4096U, 1001U, PNP_CARD_REPLACE, false, REPLACE_OUTCOMES},
	{"an append to a file", 4000U, 1001U, PNP_CARD_APPEND, false, BIT(CUT_OLD) | BIT(CUT_NEW)},
	{"a replace that creates the file", 0U, 1001U, PNP_CARD_REPLACE, false,
	 BIT(CUT_NO_FILE) | BIT(CUT_EMPTY) | BIT(CUT_NEW)},
	{"an append that creates the file", 0U, 1001U, PNP_CARD_APPEND, false,
	 BIT(CUT_NO_FILE) | BIT(CUT_EMPTY) | BIT(CUT_NEW)},
	{"a replace of a file within one cluster", 300U, 100U, PNP_CARD_REPLACE, true,
	 REPLACE_OUTCOMES},
};

/*
 * Prepares FILE_PATH of len bytes, at most a sector, behind the volume's first cluster, which a
 * directory takes and its removal frees again.
 */
static void prepare_hole(size_t len)
{
	static uint8_t data[SECTOR_SIZE];
	struct fs_file_t file;

	zassert_true(len <= sizeof(data));
	for (size_t i = 0U; i < len; i++) {
		data[i] = pattern_byte(i);
	}

	prepare(false, 0U);
	test_mount();
	zassert_ok(fs_mkdir(DIR_PATH));
	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, FILE_PATH, FS_O_CREATE | FS_O_WRITE));
	zassert_equal(fs_write(&file, data, len), (ssize_t)len);
	zassert_ok(fs_close(&file));
	zassert_ok(fs_unlink(DIR_PATH));
	test_unmount();

	reset_counts();
}

/*
 * Reads FILE_PATH with the test's own mount, which allows writes, and says what it holds. Each
 * byte is compared at its offset: with the old file's, with the write's, and with the data of
 * the write of another file.
 */
static enum cut_outcome classify_file(const struct cut_case *c)
{
	static uint8_t chunk[SECTOR_SIZE];
	const size_t head = (c->mode == PNP_CARD_APPEND) ? c->old_len : 0U;
	struct fs_dirent entry;
	struct fs_file_t file;
	bool is_old = true;
	bool is_new = true;
	bool is_old_or_data = true;
	bool is_other = true;
	size_t done = 0U;
	ssize_t rc;
	int err;

	test_mount();
	err = fs_stat(FILE_PATH, &entry);
	if (err != 0) {
		zassert_equal(err, -ENOENT, "stat: %d", err);
		test_unmount();
		return CUT_NO_FILE;
	}

	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, FILE_PATH, FS_O_READ));
	do {
		rc = fs_read(&file, chunk, MIN(sizeof(chunk), entry.size - done));
		for (ssize_t i = 0; i < rc; i++) {
			const size_t at = done + (size_t)i;
			const bool old = (at < c->old_len) && (chunk[i] == pattern_byte(at));
			const bool data = (at >= head) && (at < (head + c->len)) &&
					  (chunk[i] == data_byte(at - head));

			is_old = is_old && old;
			is_new = is_new && ((at < head) ? old : data);
			is_old_or_data = is_old_or_data && (old || data);
			is_other = is_other && (chunk[i] == data_byte(OTHER_DATA_AT + at));
		}
		if (rc > 0) {
			done += (size_t)rc;
		}
	} while ((rc > 0) && (done < entry.size));
	zassert_ok(fs_close(&file));
	test_unmount();

	if (rc < 0) {
		return CUT_UNREADABLE;
	}
	if (done < entry.size) {
		return CUT_OTHER;
	}
	if (entry.size == 0U) {
		return CUT_EMPTY;
	}
	if ((entry.size == c->old_len) && is_old) {
		return CUT_OLD;
	}
	if ((entry.size == (head + c->len)) && is_new) {
		return CUT_NEW;
	}
	if (entry.size != c->old_len) {
		return CUT_OTHER;
	}
	/* Not the old file, but every byte the old file's or the write's: some are the write's. */
	if (is_old_or_data) {
		return CUT_OLD_OVER_NEW;
	}

	return is_other ? CUT_OLD_OVER_OTHER : CUT_OTHER;
}

/* Prepares the file of c, then makes its write with every disk write after cut_after lost. */
static void cut_write(const struct cut_case *c, uint32_t cut_after)
{
	struct pnp_card_result res;

	if (c->hole) {
		prepare_hole(c->old_len);
	} else {
		prepare(c->old_len > 0U, c->old_len);
	}
	disk_state.cut_after = cut_after;
	write_card(FILE_PATH, c->len, c->mode, &res);
	disk_state.cut_after = NO_FAILURE;

	/* The disk reported no lost write: the call itself saw no cut. */
	assert_result(&res, PNP_CARD_OK, 0, c->len);
}

/* A write of another file, of one cluster with data of its own, after a cut. */
static void write_other_file(void)
{
	struct pnp_card_result res;

	pnp_card_write(DISK_NAME, MOUNT_POINT, NEW_PATH, &write_data[OTHER_DATA_AT], SECTOR_SIZE,
		       PNP_CARD_REPLACE, K_NO_WAIT, &res);
	assert_result(&res, PNP_CARD_OK, 0, SECTOR_SIZE);
}

/* Checks with the test's own mount that the file of write_other_file() holds its data whole. */
static void assert_other_file_whole(void)
{
	static uint8_t data[SECTOR_SIZE];
	struct fs_dirent entry;
	struct fs_file_t file;

	test_mount();
	zassert_ok(fs_stat(NEW_PATH, &entry));
	zassert_equal(entry.size, SECTOR_SIZE, "size %zu", entry.size);
	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, NEW_PATH, FS_O_READ));
	zassert_equal(fs_read(&file, data, sizeof(data)), (ssize_t)sizeof(data));
	zassert_ok(fs_close(&file));
	test_unmount();

	zassert_mem_equal(data, &write_data[OTHER_DATA_AT], sizeof(data), "the other file differs");
}

ZTEST(card, test_power_cut_of_removal_leaves_file_or_none)
{
	struct pnp_card_result res;
	uint32_t writes;

	/* Uncut, the removal leaves no file: count the disk writes that it takes. */
	prepare(true, 4096U);
	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_OK, 0, 0U);
	writes = disk_state.writes;
	zassert_true(writes > 0U, "the removal wrote nothing");

	for (uint32_t n = 0U; n <= writes; n++) {
		struct fs_dirent entry;
		int err;

		prepare(true, 4096U);
		disk_state.cut_after = n;
		remove_card(FILE_PATH, &res);
		disk_state.cut_after = NO_FAILURE;

		/* The disk reported no lost write: the call itself saw no cut. */
		assert_result(&res, PNP_CARD_OK, 0, 0U);

		test_mount();
		err = fs_stat(FILE_PATH, &entry);
		test_unmount();
		TC_PRINT("a removal, cut after %u of %u writes: %s\n", n, writes,
			 (err == 0) ? "the old file" : "no file");
		if (err == 0) {
			assert_file_holds(FILE_PATH, 4096U, 4096U);
		} else {
			zassert_equal(err, -ENOENT, "stat: %d", err);
		}

		/*
		 * The write of another file takes the first free cluster: a file whose entry stayed
		 * over a freed cluster would change.
		 */
		write_other_file();
		if (err == 0) {
			assert_file_holds(FILE_PATH, 4096U, 4096U);
		} else {
			assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);
		}
		assert_other_file_whole();
	}
}

ZTEST(card, test_power_cut_leaves_stated_outcome)
{
	uint32_t replaced = 0U;
	uint32_t taken = 0U;

	for (size_t i = 0U; i < ARRAY_SIZE(cut_cases); i++) {
		const struct cut_case *c = &cut_cases[i];
		uint32_t left = 0U;
		uint32_t writes;

		/* Uncut, the write leaves the new file: count the disk writes that it takes. */
		cut_write(c, NO_FAILURE);
		writes = disk_state.writes;
		zassert_true(writes > 0U, "%s wrote nothing", c->name);
		zassert_equal(classify_file(c), CUT_NEW, "%s did not write the file", c->name);

		for (uint32_t n = 0U; n <= writes; n++) {
			enum cut_outcome found;

			cut_write(c, n);
			found = classify_file(c);
			TC_PRINT("%s, cut after %u of %u writes: %s\n", c->name, n, writes,
				 cut_outcome_names[found]);
			zassert_true((c->outcomes & BIT(found)) != 0U, "%s, cut after %u: %s",
				     c->name, n, cut_outcome_names[found]);
			left |= BIT(found);

			if (c->hole) {
				write_other_file();
				found = classify_file(c);
				TC_PRINT("%s, cut after %u, then a write of another file: %s\n",
					 c->name, n, cut_outcome_names[found]);
				zassert_true((c->outcomes & BIT(found)) != 0U,
					     "%s, cut after %u, then another write: %s", c->name, n,
					     cut_outcome_names[found]);
				taken |= BIT(found);
			}
		}

		/* Each of the four outcomes of a replace of a file comes about at some cut. */
		if ((c->mode == PNP_CARD_REPLACE) && (c->old_len > 0U)) {
			zassert_equal(left & REPLACE_OUTCOMES, REPLACE_OUTCOMES, "%s: outcomes %#x",
				      c->name, left);
			replaced |= left;
		}
	}

	/* No cut left the old entry over new data or over another file's data. */
	zassert_true((replaced & OLD_ENTRY_OVER_DATA) == 0U,
		     "a cut left the old entry over other data");
	/* Nor did a write of another file after a cut. */
	zassert_true((taken & OLD_ENTRY_OVER_DATA) == 0U,
		     "a write of another file left the old entry over other data");
}

/* A replace of the test file whose write fails at the data's second sector. */
static const struct cut_case failed_replace = {
	.name = "a replace whose write fails",
	.old_len = 4096U,
	.len = 4096U,
	.mode = PNP_CARD_REPLACE,
	.hole = false,
	.outcomes = BIT(CUT_OLD) | BIT(CUT_NO_FILE) | BIT(CUT_EMPTY),
};

/* Prepares the test file, then makes the replace of failed_replace, every write after n lost. */
static void failed_replace_write(uint32_t n, struct pnp_card_result *res)
{
	prepare(true, failed_replace.old_len);
	disk_state.write_fail_from = data_first_sector() + 1U;
	disk_state.cut_after = n;
	write_card(FILE_PATH, failed_replace.len, failed_replace.mode, res);
	disk_state.write_fail_from = NO_FAILURE;
	disk_state.cut_after = NO_FAILURE;
}

ZTEST(card, test_replace_write_error_leaves_no_data)
{
	struct pnp_card_result res;
	uint32_t writes;

	/*
	 * The removal, the new entry and the data's first sector reach the disk; the write of the
	 * second sector fails. The replace then removes the new file.
	 */
	failed_replace_write(NO_FAILURE, &res);
	writes = disk_state.writes;

	assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);

	/*
	 * Cut after each of those writes, the file is as it was, missing or of no byte, and never
	 * holds part of the data: the close records no length after a failed write.
	 */
	for (uint32_t n = 0U; n <= writes; n++) {
		enum cut_outcome found;

		failed_replace_write(n, &res);
		assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);

		found = classify_file(&failed_replace);
		TC_PRINT("%s, cut after %u of %u writes: %s\n", failed_replace.name, n, writes,
			 cut_outcome_names[found]);
		zassert_true((failed_replace.outcomes & BIT(found)) != 0U, "cut after %u: %s", n,
			     cut_outcome_names[found]);
	}
}

/* A replace of the test file at a full volume: the data need more than the removal frees. */
static const struct cut_case full_replace = {
	.name = "a replace at a full volume",
	.old_len = 4096U,
	.len = 2U * FULL_GAP,
	.mode = PNP_CARD_REPLACE,
	.hole = false,
	.outcomes = BIT(CUT_EMPTY),
};

/* Prepares the test file, fills the volume, then makes the replace of full_replace as above. */
static void full_replace_write(uint32_t n, struct pnp_card_result *res)
{
	prepare(true, full_replace.old_len);
	(void)fill_volume(FULL_GAP);
	disk_state.cut_after = n;
	write_card(FILE_PATH, full_replace.len, full_replace.mode, res);
	disk_state.cut_after = NO_FAILURE;
}

ZTEST(card, test_power_cut_of_replace_at_full_volume_leaves_no_data)
{
	struct pnp_card_result res;
	enum cut_outcome found;
	uint32_t writes;

	full_replace_write(NO_FAILURE, &res);
	writes = disk_state.writes;
	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);

	/*
	 * The removal of the new file, which then names no cluster, is the replace's last write.
	 * Cut before it, the entry that the close wrote stays: it names no data only because the
	 * file was emptied before the close.
	 */
	full_replace_write(writes - 1U, &res);
	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);

	found = classify_file(&full_replace);
	TC_PRINT("%s, cut after %u of %u writes: %s\n", full_replace.name, writes - 1U, writes,
		 cut_outcome_names[found]);
	zassert_true((full_replace.outcomes & BIT(found)) != 0U, "cut after %u: %s", writes - 1U,
		     cut_outcome_names[found]);
}

ZTEST(card, test_calls_keep_boot_sector_and_label)
{
	static uint8_t boot[SECTOR_SIZE];
	uint8_t label[DIR_ENTRY_SIZE];
	struct pnp_card_result res;
	size_t at;

	prepare(true, 4096U);
	at = put_label();
	memcpy(boot, disk_image, sizeof(boot));
	memcpy(label, &disk_image[at], sizeof(label));

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_OK, 0, 1001U);
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_OK, 0, 100U);
	write_card(NEW_PATH, 4096U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_OK, 0, 4096U);
	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_OK, 0, 0U);

	zassert_true(disk_state.writes > 0U, "nothing was written");
	zassert_mem_equal(disk_image, boot, sizeof(boot), "the boot sector changed");
	zassert_mem_equal(&disk_image[at], label, sizeof(label), "the label changed");
}

ZTEST(card, test_name_not_8_3_is_refused)
{
	static const char *const paths[] = {
		/* A body of nine characters. */
		MOUNT_POINT "/LONGNAME1.BIN",
		/* An extension of four. */
		MOUNT_POINT "/FILE.BINS",
		/* Two dots. */
		MOUNT_POINT "/FILE.B.N",
		/* No body. */
		MOUNT_POINT "/.BIN",
		/* A dot without an extension. */
		MOUNT_POINT "/FILE.",
		/* A space, at which FatFs would end the name. */
		MOUNT_POINT "/MY FILE.BIN",
		/* A sign that FatFs rejects. */
		MOUNT_POINT "/A+B.BIN",
		/* A backslash, which FatFs reads as a separator. */
		MOUNT_POINT "/A\\B.BIN",
		/* A byte above ASCII. */
		MOUNT_POINT "/CAF\xc3\xa9.BIN",
		/* A long directory name. */
		MOUNT_POINT "/LONGDIRNAME/FILE.BIN",
		/* An empty name between two slashes. */
		MOUNT_POINT "/DIR//FILE.BIN",
		/* A slash at the end. */
		MOUNT_POINT "/FILE.BIN/",
		/* No name at all. */
		MOUNT_POINT "/",
		/* No slash after the mount point. */
		MOUNT_POINT "FILE.BIN",
		/* Another mount point. */
		"/XD:/FILE.BIN",
	};
	struct pnp_card_result res;

	prepare(true, 4096U);

	for (size_t i = 0U; i < ARRAY_SIZE(paths); i++) {
		pnp_card_read(DISK_NAME, MOUNT_POINT, paths[i], &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "read %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

		write_card(paths[i], 16U, PNP_CARD_REPLACE, &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "write %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

		remove_card(paths[i], &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "remove %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);
	}

	/* An unknown mode is refused in the same way. */
	write_card(FILE_PATH, 16U, (enum pnp_card_write_mode)2, &res);
	assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

	/* Refused before the token and the disk: nothing reached the disk. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_8_3_names_are_written)
{
	static const char *const paths[] = {
		/* The longest name. */
		MOUNT_POINT "/ABCDEFGH.BIN",
		/* A name without an extension. */
		MOUNT_POINT "/NOEXT",
		/* Signs that FAT takes in such a name. */
		MOUNT_POINT "/A_B-1~2.$#!",
		/* Small letters, which FAT stores as capitals. */
		MOUNT_POINT "/lower.txt",
		/* A name in a directory. */
		DIR_PATH "/IN.DIR",
	};
	struct pnp_card_result res;

	prepare(false, 0U);
	test_mount();
	zassert_ok(fs_mkdir(DIR_PATH));
	test_unmount();

	for (size_t i = 0U; i < ARRAY_SIZE(paths); i++) {
		reset_counts();
		write_card(paths[i], 100U, PNP_CARD_REPLACE, &res);
		zassert_equal(res.status, PNP_CARD_OK, "%s: status %d, err %d", paths[i],
			      res.status, res.err);
		assert_written(&res, 100U);
		assert_file_holds(paths[i], 0U, 100U);
	}

	/* An 8.3 path whose directory does not exist fails at the open. */
	reset_counts();
	write_card(MOUNT_POINT "/NODIR/FILE.BIN", 100U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_FAILED, -ENOENT, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_device_names_are_refused)
{
	static const char *const paths[] = {
		MOUNT_POINT "/CON",
		MOUNT_POINT "/PRN.TXT",
		MOUNT_POINT "/aux.bin",
		MOUNT_POINT "/Nul.C",
		MOUNT_POINT "/COM1",
		MOUNT_POINT "/com9.log",
		MOUNT_POINT "/LPT1.BIN",
		MOUNT_POINT "/Lpt9",
		/* The name of a directory of the path. */
		MOUNT_POINT "/CON/FILE.BIN",
	};
	static const char *const others[] = {
		/* A longer body, a number past 9, a body without its number. */
		MOUNT_POINT "/CONS.TXT",
		MOUNT_POINT "/COM10.BIN",
		MOUNT_POINT "/LPT.TXT",
		MOUNT_POINT "/NULL",
		/* A number where none belongs, and the name of a device as the extension. */
		MOUNT_POINT "/PRN1",
		MOUNT_POINT "/FILE.AUX",
	};
	struct pnp_card_result res;
	struct fs_file_t file;

	/* FatFs itself takes such a name: the test's own mount creates a file CON. */
	prepare(false, 0U);
	test_mount();
	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, MOUNT_POINT "/CON", FS_O_CREATE | FS_O_WRITE));
	zassert_ok(fs_close(&file));
	test_unmount();
	reset_counts();

	for (size_t i = 0U; i < ARRAY_SIZE(paths); i++) {
		pnp_card_read(DISK_NAME, MOUNT_POINT, paths[i], &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "read %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

		write_card(paths[i], 16U, PNP_CARD_APPEND, &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "write %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

		remove_card(paths[i], &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "remove %s: status %d", paths[i],
			      res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);
	}

	/* Refused before the token and the disk: the file CON is still there. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
	assert_stat(MOUNT_POINT "/CON", 0, FS_DIR_ENTRY_FILE);

	/* Names that only resemble those of devices are written and read. */
	for (size_t i = 0U; i < ARRAY_SIZE(others); i++) {
		reset_counts();
		write_card(others[i], 100U, PNP_CARD_REPLACE, &res);
		zassert_equal(res.status, PNP_CARD_OK, "%s: status %d, err %d", others[i],
			      res.status, res.err);
		assert_written(&res, 100U);

		pnp_card_read(DISK_NAME, MOUNT_POINT, others[i], &res);
		assert_result(&res, PNP_CARD_OK, 0, 100U);
		zassert_mem_equal(pnp_card_data(), write_data, 100U, "%s differs", others[i]);
	}
}

ZTEST(card, test_token_held_makes_calls_busy)
{
	struct pnp_card_result res;
	int64_t start;

	prepare(true, 4096U);
	zassert_ok(pnp_card_take(K_NO_WAIT));
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "the token was taken twice");

	/* A write waits for the token as long as its timeout says. */
	start = k_uptime_get();
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, write_data, 16U, PNP_CARD_REPLACE,
		       K_MSEC(TOKEN_WAIT_MS), &res);
	zassert_true(k_uptime_delta(&start) >= TOKEN_WAIT_MS);
	assert_result(&res, PNP_CARD_BUSY, -EAGAIN, 0U);

	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_BUSY, -EBUSY, 0U);

	/* A read waits as its option says: with the default, not at all. */
	start = k_uptime_get();
	read_card(&res);
	if (CONFIG_PNP_CARD_READ_WAIT_MS == 0) {
		assert_result(&res, PNP_CARD_BUSY, -EBUSY, 0U);
	} else {
		zassert_true(k_uptime_delta(&start) >= CONFIG_PNP_CARD_READ_WAIT_MS);
		assert_result(&res, PNP_CARD_BUSY, -EAGAIN, 0U);
	}

	/* The busy calls neither touched the disk nor gave the token back. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "a busy call gave the token");
	pnp_card_give();
	assert_disk_released(0U);

	/* With the token free, the calls go through. */
	read_card(&res);
	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
}

ZTEST(card, test_write_waits_for_token)
{
	struct pnp_card_result res;
	int64_t start;
	int64_t waited;

	prepare(false, 0U);
	zassert_ok(pnp_card_take(K_NO_WAIT));
	zassert_equal(k_work_schedule(&give_work, K_MSEC(TOKEN_GIVE_MS)), 1);

	start = k_uptime_get();
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, write_data, 1001U, PNP_CARD_REPLACE,
		       K_MSEC(TOKEN_LONG_MS), &res);
	waited = k_uptime_delta(&start);

	/* The write went on when the token came back, long before its timeout. */
	zassert_true((waited >= TOKEN_GIVE_MS) && (waited < TOKEN_LONG_MS), "waited %lld ms",
		     waited);
	assert_written(&res, 1001U);
	assert_file_holds(FILE_PATH, 0U, 1001U);
}

ZTEST(card, test_read_waits_for_token)
{
	struct pnp_card_result res;
	int64_t start;

	/* Only a read that waits longer than the give comes can see it. */
	zassume_true(CONFIG_PNP_CARD_READ_WAIT_MS > TOKEN_GIVE_MS);

	prepare(true, 4096U);
	zassert_ok(pnp_card_take(K_NO_WAIT));
	zassert_equal(k_work_schedule(&give_work, K_MSEC(TOKEN_GIVE_MS)), 1);

	start = k_uptime_get();
	read_card(&res);

	zassert_true(k_uptime_delta(&start) >= TOKEN_GIVE_MS);
	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
}

ZTEST(card, test_calls_hold_token_throughout)
{
	struct pnp_card_result res;

	prepare(true, 4096U);
	disk_state.watch_token = true;

	read_card(&res);
	assert_file_read(&res, 4096U);
	write_card(NEW_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_OK, 0, 1001U);
	write_card(NEW_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_OK, 0, 100U);
	remove_card(FILE_PATH, &res);
	assert_result(&res, PNP_CARD_OK, 0, 0U);

	disk_state.watch_token = false;

	/* Every disk call of the four calls, initialisation to DEINIT, found the token held. */
	zassert_equal(disk_state.inits, 4U, "initialisations: %u", disk_state.inits);
	zassert_true((disk_state.reads > 0U) && (disk_state.writes > 0U), "no read or no write");
	zassert_equal(disk_state.token_free, 0U, "the token was free at %u disk calls",
		      disk_state.token_free);
	assert_released(4U);
}

/* The calls that a timer's interrupt or the system work queue makes, and their results. */
static struct pnp_card_result refused_res[3];
static K_SEM_DEFINE(refused_done, 0, 1);

static void call_refused(void)
{
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, &refused_res[0]);
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, write_data, 16U, PNP_CARD_REPLACE,
		       K_NO_WAIT, &refused_res[1]);
	pnp_card_remove(DISK_NAME, MOUNT_POINT, FILE_PATH, K_NO_WAIT, &refused_res[2]);
	k_sem_give(&refused_done);
}

static void call_from_interrupt(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	call_refused();
}

static void call_from_work(struct k_work *work)
{
	ARG_UNUSED(work);

	call_refused();
}

static K_TIMER_DEFINE(refuse_timer, call_from_interrupt, NULL);
static K_WORK_DEFINE(refuse_work, call_from_work);

/*
 * Prepares the file and holds the token, so that a call that reached the token would report the
 * card busy, not refused.
 */
static void refuse_begin(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(refused_res); i++) {
		refused_res[i] = (struct pnp_card_result){
			.status = PNP_CARD_OK,
			.err = 1,
			.len = 1U,
		};
	}
	k_sem_reset(&refused_done);

	prepare(true, 4096U);
	zassert_ok(pnp_card_take(K_NO_WAIT));
}

/* Each call reported -EPERM, the token stayed the test's, and nothing reached the disk. */
static void refuse_check(void)
{
	zassert_ok(k_sem_take(&refused_done, K_SECONDS(1)), "the calls did not end");
	for (size_t i = 0U; i < ARRAY_SIZE(refused_res); i++) {
		zassert_equal(refused_res[i].status, PNP_CARD_FAILED, "call %zu: status %d", i,
			      refused_res[i].status);
		assert_result(&refused_res[i], PNP_CARD_FAILED, -EPERM, 0U);
	}

	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "a call gave the token");
	pnp_card_give();
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_calls_from_interrupt_are_refused)
{
	refuse_begin();
	k_timer_start(&refuse_timer, K_MSEC(1), K_NO_WAIT);
	refuse_check();
}

ZTEST(card, test_calls_from_system_work_queue_are_refused)
{
	refuse_begin();
	zassert_true(k_work_submit(&refuse_work) >= 0);
	refuse_check();
}

/* One call that a timer's interrupt or the system work queue makes, into refused_res[0]. */
static void (*refused_call)(struct pnp_card_result *res);

static void call_one_refused(void)
{
	refused_call(&refused_res[0]);
	k_sem_give(&refused_done);
}

static void one_from_interrupt(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	call_one_refused();
}

static void one_from_work(struct k_work *work)
{
	ARG_UNUSED(work);

	call_one_refused();
}

static K_TIMER_DEFINE(refuse_one_timer, one_from_interrupt, NULL);
static K_WORK_DEFINE(refuse_one_work, one_from_work);

/* The call reported -EPERM, the token stayed the test's, and nothing reached the disk. */
static void refuse_one_check(void)
{
	zassert_ok(k_sem_take(&refused_done, K_SECONDS(1)), "the call did not end");
	assert_result(&refused_res[0], PNP_CARD_FAILED, -EPERM, 0U);

	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "the call gave the token");
	pnp_card_give();
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

/* Makes call from a timer's interrupt, then from the system work queue: both are refused. */
static void check_call_refused(void (*call)(struct pnp_card_result *res))
{
	refused_call = call;

	refuse_begin();
	k_timer_start(&refuse_one_timer, K_MSEC(1), K_NO_WAIT);
	refuse_one_check();

	refuse_begin();
	zassert_true(k_work_submit(&refuse_one_work) >= 0);
	refuse_one_check();
}

/* The length of the head reads: more than a sector, and not a whole number of sectors. */
#define HEAD_SIZE 600U

/* The bytes of the caller's buffer past those that a head read may write, and what they hold. */
#define HEAD_GUARD  64U
#define HEAD_UNREAD 0xa5U

static uint8_t head_buf[HEAD_SIZE + HEAD_GUARD];

/* A head read of at most size bytes of path into head_buf, filled with HEAD_UNREAD first. */
static void read_head(const char *path, size_t size, struct pnp_card_result *res)
{
	memset(head_buf, HEAD_UNREAD, sizeof(head_buf));
	pnp_card_read_head(DISK_NAME, MOUNT_POINT, path, head_buf, size, res);
}

/* Every byte of head_buf from the given one on holds what it held before the head read. */
static void assert_head_unread(size_t from)
{
	for (size_t i = from; i < sizeof(head_buf); i++) {
		zassert_equal(head_buf[i], HEAD_UNREAD, "byte %zu was written", i);
	}
}

/*
 * What a head read that succeeded leaves: len bytes of the test file's sequence, or of the data
 * with data set, and the rest of the buffer as it was.
 */
static void assert_head_read(const struct pnp_card_result *res, size_t len, bool data)
{
	assert_result(res, PNP_CARD_OK, 0, len);
	for (size_t i = 0U; i < len; i++) {
		zassert_equal(head_buf[i], data ? data_byte(i) : pattern_byte(i),
			      "byte %zu differs", i);
	}
	assert_head_unread(len);
}

ZTEST(card, test_head_of_file_is_read)
{
	/* Shorter than the head, as long as it, and longer. */
	static const size_t lens[] = {100U, HEAD_SIZE, 4096U};
	struct pnp_card_result res;

	for (size_t i = 0U; i < ARRAY_SIZE(lens); i++) {
		prepare(true, lens[i]);
		read_head(FILE_PATH, HEAD_SIZE, &res);

		assert_head_read(&res, MIN(lens[i], HEAD_SIZE), false);
		assert_disk_released(1U);
	}
}

ZTEST(card, test_head_of_empty_file_is_empty)
{
	struct pnp_card_result res;

	prepare(true, 0U);
	read_head(FILE_PATH, HEAD_SIZE, &res);

	assert_head_read(&res, 0U, false);
	assert_disk_released(1U);
}

ZTEST(card, test_head_of_missing_file_is_no_file)
{
	struct pnp_card_result res;

	prepare(false, 0U);
	read_head(FILE_PATH, HEAD_SIZE, &res);

	assert_result(&res, PNP_CARD_NO_FILE, -ENOENT, 0U);
	assert_head_unread(0U);
	assert_disk_released(1U);
}

ZTEST(card, test_head_of_file_over_buffer_is_read)
{
	struct pnp_card_result res;

	/* A whole read refuses this file. */
	prepare(true, BUFFER_SIZE + 1U);
	read_head(FILE_PATH, HEAD_SIZE, &res);

	assert_head_read(&res, HEAD_SIZE, false);
	assert_disk_released(1U);
}

ZTEST(card, test_head_read_keeps_library_buffer)
{
	struct pnp_card_result whole;
	struct pnp_card_result res;

	prepare(true, 4096U);
	write_card(NEW_PATH, 4096U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_OK, 0, 4096U);
	read_card(&whole);
	assert_file_read(&whole, 4096U);

	/* Another file, of other bytes. */
	read_head(NEW_PATH, HEAD_SIZE, &res);
	assert_head_read(&res, HEAD_SIZE, true);

	/* The library's buffer still holds the file of the whole read. */
	assert_file_read(&whole, 4096U);
}

ZTEST(card, test_head_read_reports_as_whole_read)
{
	struct pnp_card_result res;
	uint32_t sector;

	card_absent();
	read_head(FILE_PATH, HEAD_SIZE, &res);
	assert_result(&res, PNP_CARD_NO_CARD, -ENODEV, 0U);
	assert_disk_released(0U);

	/* The disk is all zeros: it holds no FAT volume, and the read makes none. */
	disk_state.init_err = 0;
	read_head(FILE_PATH, HEAD_SIZE, &res);
	assert_result(&res, PNP_CARD_NO_VOLUME, -ENODEV, 0U);
	zassert_true(image_is_zero(), "the disk changed");
	assert_disk_released(1U);

	prepare(true, 4096U);
	sector = file_first_sector();
	zassert_true(sector < SECTOR_COUNT, "the file's data are not on the disk");
	disk_state.fail_from = sector;
	read_head(FILE_PATH, HEAD_SIZE, &res);
	assert_result(&res, PNP_CARD_BAD_FILE, -EIO, 0U);
	assert_disk_released(1U);
}

ZTEST(card, test_head_read_with_token_held_is_busy)
{
	struct pnp_card_result res;
	int64_t start;

	prepare(true, 4096U);
	zassert_ok(pnp_card_take(K_NO_WAIT));

	/* A head read waits as a whole read does: with the default, not at all. */
	start = k_uptime_get();
	read_head(FILE_PATH, HEAD_SIZE, &res);
	if (CONFIG_PNP_CARD_READ_WAIT_MS == 0) {
		assert_result(&res, PNP_CARD_BUSY, -EBUSY, 0U);
	} else {
		zassert_true(k_uptime_delta(&start) >= CONFIG_PNP_CARD_READ_WAIT_MS);
		assert_result(&res, PNP_CARD_BUSY, -EAGAIN, 0U);
	}
	assert_head_unread(0U);

	/* The busy read neither touched the disk nor gave the token back. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "the busy read gave the token");
	pnp_card_give();
	assert_disk_released(0U);

	/* With the token free, the read goes through. */
	read_head(FILE_PATH, HEAD_SIZE, &res);
	assert_head_read(&res, HEAD_SIZE, false);
	assert_disk_released(1U);
}

ZTEST(card, test_head_read_without_buffer_or_size_is_refused)
{
	struct pnp_card_result res;

	prepare(true, 4096U);

	pnp_card_read_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, HEAD_SIZE, &res);
	assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);

	read_head(FILE_PATH, 0U, &res);
	assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);
	assert_head_unread(0U);

	/* Refused before the token and the disk. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_head_read_of_bad_name_is_refused)
{
	static const char *const paths[] = {
		/* A body of nine characters, a sign that FatFs rejects, and a byte above ASCII. */
		MOUNT_POINT "/LONGNAME1.BIN",
		MOUNT_POINT "/A+B.BIN",
		MOUNT_POINT "/CAF\xc3\xa9.BIN",
		/* The name of a device, and another mount point. */
		MOUNT_POINT "/CON",
		"/XD:/FILE.BIN",
	};
	struct pnp_card_result res;

	prepare(true, 4096U);

	for (size_t i = 0U; i < ARRAY_SIZE(paths); i++) {
		read_head(paths[i], HEAD_SIZE, &res);
		zassert_equal(res.status, PNP_CARD_FAILED, "%s: status %d", paths[i], res.status);
		assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);
		assert_head_unread(0U);
	}

	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_head_read_null_argument_changes_nothing)
{
	struct pnp_card_result res = {
		.status = PNP_CARD_BAD_FILE,
		.err = 1,
		.len = 1U,
	};

	/* Only the default run-time checks return on a NULL argument. */
	zassume_true(IS_ENABLED(CONFIG_RUNTIME_ERROR_CHECKS));

	pnp_card_read_head(NULL, MOUNT_POINT, FILE_PATH, head_buf, HEAD_SIZE, &res);
	pnp_card_read_head(DISK_NAME, NULL, FILE_PATH, head_buf, HEAD_SIZE, &res);
	pnp_card_read_head(DISK_NAME, MOUNT_POINT, NULL, head_buf, HEAD_SIZE, &res);
	pnp_card_read_head(DISK_NAME, MOUNT_POINT, FILE_PATH, head_buf, HEAD_SIZE, NULL);

	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(res.status, PNP_CARD_BAD_FILE);
	zassert_equal(res.err, 1);
	zassert_equal(res.len, 1U);
	assert_token_free();
}

static void read_head_refused(struct pnp_card_result *res)
{
	pnp_card_read_head(DISK_NAME, MOUNT_POINT, FILE_PATH, head_buf, HEAD_SIZE, res);
}

ZTEST(card, test_head_read_from_interrupt_or_work_queue_is_refused)
{
	check_call_refused(read_head_refused);
}

/* Where the boot sector keeps the sectors of a cluster, and a directory entry its first cluster. */
#define BPB_SEC_PER_CLUS 13
#define DIR_FST_CLUS_LO  26

/*
 * What both results hold before a call with a head: an error that the call never gives and a
 * length that no case here expects it to give.
 */
static const struct pnp_card_result result_preset = {
	.status = PNP_CARD_OK,
	.err = 1,
	.len = 1U,
};

/*
 * Writes NEW_PATH of the first len bytes of the data with the test's own mount, and clears the
 * counters. On a volume that prepare() made, its data follow those of the test file.
 */
static void put_new_file(size_t len)
{
	struct fs_file_t file;

	test_mount();
	fs_file_t_init(&file);
	zassert_ok(fs_open(&file, NEW_PATH, FS_O_CREATE | FS_O_WRITE));
	zassert_equal(fs_write(&file, write_data, len), (ssize_t)len);
	zassert_ok(fs_close(&file));
	test_unmount();

	reset_counts();
}

/* The first sector of the data of the file whose entry in the root directory has the name. */
static uint32_t entry_first_sector(const char *name)
{
	const uint16_t cluster = sys_get_le16(&disk_image[root_entry(name) + DIR_FST_CLUS_LO]);

	/* The data area begins with cluster 2. */
	zassert_true(cluster >= 2U, "the file %s has no cluster", name);

	return data_first_sector() + ((uint32_t)(cluster - 2U) * disk_image[BPB_SEC_PER_CLUS]);
}

/*
 * Makes every read from the first data sector of NEW_PATH on fail. Written after the test file of
 * 4096 bytes, NEW_PATH has its data past those of the test file, which stays readable.
 */
static void fail_from_new_file(void)
{
	const uint32_t sector = entry_first_sector(NEW_ENTRY);

	zassert_true(sector >= (entry_first_sector(FILE_ENTRY) + (4096U / SECTOR_SIZE)),
		     "the data of %s begin at sector %u", NEW_PATH, sector);
	disk_state.fail_from = sector;
}

/*
 * A read of path whole and of the first size bytes of head_path into head_buf, filled with
 * HEAD_UNREAD first, with both results preset.
 */
static void read_with_head(const char *path, const char *head_path, size_t size,
			   struct pnp_card_result *res, struct pnp_card_result *head_res)
{
	*res = result_preset;
	*head_res = result_preset;
	memset(head_buf, HEAD_UNREAD, sizeof(head_buf));
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, path, head_path, head_buf, size, res,
				head_res);
}

/* Both results of a call that read neither file: the same status and error, and no byte. */
static void assert_both_results(const struct pnp_card_result *res,
				const struct pnp_card_result *head_res, enum pnp_card_status status,
				int err)
{
	assert_result(res, status, err, 0U);
	assert_result(head_res, status, err, 0U);
}

/* What a call with a head leaves after its session: one initialisation and one release. */
static void assert_one_session(void)
{
	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	assert_disk_released(1U);
}

ZTEST(card, test_read_with_head_reads_both_files)
{
	/* The head file shorter than the head, as long as it, and longer. */
	static const size_t lens[] = {100U, HEAD_SIZE, 4096U};
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	for (size_t i = 0U; i < ARRAY_SIZE(lens); i++) {
		prepare(true, 4096U);
		put_new_file(lens[i]);
		read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

		/* The library's buffer holds the whole file; the head went to the caller's. */
		assert_file_read(&res, 4096U);
		assert_head_read(&head_res, MIN(lens[i], HEAD_SIZE), true);
		assert_one_session();
	}
}

ZTEST(card, test_read_with_head_of_empty_head_file_is_empty)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	prepare(true, 4096U);
	put_new_file(0U);
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_file_read(&res, 4096U);
	assert_head_read(&head_res, 0U, true);
	assert_one_session();
}

ZTEST(card, test_read_with_head_of_missing_head_file_is_no_file)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	prepare(true, 4096U);
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_file_read(&res, 4096U);
	assert_result(&head_res, PNP_CARD_NO_FILE, -ENOENT, 0U);
	assert_head_unread(0U);
	assert_one_session();
}

ZTEST(card, test_read_with_head_of_missing_file_reads_head)
{
	struct pnp_card_result whole;
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	prepare(true, 4096U);
	read_card(&whole);
	assert_file_read(&whole, 4096U);
	put_new_file(4096U);

	/* No file has the first name; the head's file has other bytes than the library's buffer. */
	read_with_head(MOUNT_POINT "/NONE.BIN", NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_result(&res, PNP_CARD_NO_FILE, -ENOENT, 0U);
	assert_head_read(&head_res, HEAD_SIZE, true);
	/* The library's buffer is as pnp_card_read() leaves it: it holds the file read before. */
	assert_file_read(&whole, 4096U);
	assert_one_session();
}

ZTEST(card, test_read_with_head_of_missing_files_is_no_file)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	prepare(false, 0U);
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_both_results(&res, &head_res, PNP_CARD_NO_FILE, -ENOENT);
	assert_head_unread(0U);
	assert_one_session();
}

ZTEST(card, test_read_with_head_of_file_over_buffer_reads_head)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	prepare(true, BUFFER_SIZE + 1U);
	put_new_file(4096U);
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_result(&res, PNP_CARD_BAD_FILE, -EFBIG, 0U);
	assert_head_read(&head_res, HEAD_SIZE, true);
	assert_one_session();
}

ZTEST(card, test_read_with_head_error_in_head_keeps_file)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	/* The data of the head's file cannot be read, those of the file read whole can. */
	prepare(true, 4096U);
	put_new_file(4096U);
	fail_from_new_file();

	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_file_read(&res, 4096U);
	assert_result(&head_res, PNP_CARD_BAD_FILE, -EIO, 0U);
	assert_one_session();
}

ZTEST(card, test_read_with_head_error_in_file_keeps_head)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	/* The data of the file read whole cannot be read, those of the head's file can. */
	prepare(true, 4096U);
	put_new_file(4096U);
	fail_from_new_file();

	read_with_head(NEW_PATH, FILE_PATH, HEAD_SIZE, &res, &head_res);

	assert_result(&res, PNP_CARD_BAD_FILE, -EIO, 0U);
	assert_head_read(&head_res, HEAD_SIZE, false);
	assert_one_session();
}

ZTEST(card, test_read_with_head_after_card_failure_skips_head)
{
	struct pnp_card_result whole;
	struct pnp_card_result res;
	struct pnp_card_result head_res;
	uint32_t reads;

	prepare(true, 4096U);
	put_new_file(4096U);
	/* The mount reads the boot sector only; every read from the root directory on fails. */
	disk_state.fail_from = root_dir_sector();

	/* The reads that the whole read makes on its own. */
	read_card(&whole);
	assert_result(&whole, PNP_CARD_NO_CARD, -EIO, 0U);
	reads = disk_state.reads;
	reset_counts();

	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_both_results(&res, &head_res, PNP_CARD_NO_CARD, -EIO);
	/* The look-up asked for the disk's status, which FatFs does only on a mounted volume. */
	zassert_true(disk_state.status_calls > 0U, "the volume was not mounted");
	/* Not one read more than the whole read's: the head was not read. */
	zassert_equal(disk_state.reads, reads, "reads: %u, %u without the head", disk_state.reads,
		      reads);
	assert_head_unread(0U);
	assert_one_session();
}

ZTEST(card, test_read_with_head_refused_before_token)
{
	static const char *const paths[] = {
		/* A body of nine characters, a sign that FatFs rejects, and a byte above ASCII. */
		MOUNT_POINT "/LONGNAME1.BIN",
		MOUNT_POINT "/A+B.BIN",
		MOUNT_POINT "/CAF\xc3\xa9.BIN",
		/* The name of a device, and another mount point. */
		MOUNT_POINT "/CON",
		"/XD:/FILE.BIN",
	};
	struct pnp_card_result res = result_preset;
	struct pnp_card_result head_res = result_preset;

	prepare(true, 4096U);
	put_new_file(4096U);
	/* Another owner holds the token: a call that asked for it would report the card busy. */
	zassert_ok(pnp_card_take(K_NO_WAIT));

	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, NULL, HEAD_SIZE, &res,
				&head_res);
	assert_both_results(&res, &head_res, PNP_CARD_FAILED, -EINVAL);

	read_with_head(FILE_PATH, NEW_PATH, 0U, &res, &head_res);
	assert_both_results(&res, &head_res, PNP_CARD_FAILED, -EINVAL);
	assert_head_unread(0U);

	/* A path of another form, of the file read whole and of the head's file. */
	for (size_t i = 0U; i < ARRAY_SIZE(paths); i++) {
		read_with_head(paths[i], NEW_PATH, HEAD_SIZE, &res, &head_res);
		zassert_equal(res.status, PNP_CARD_FAILED, "%s: status %d", paths[i], res.status);
		assert_both_results(&res, &head_res, PNP_CARD_FAILED, -EINVAL);
		assert_head_unread(0U);

		read_with_head(FILE_PATH, paths[i], HEAD_SIZE, &res, &head_res);
		zassert_equal(res.status, PNP_CARD_FAILED, "head %s: status %d", paths[i],
			      res.status);
		assert_both_results(&res, &head_res, PNP_CARD_FAILED, -EINVAL);
		assert_head_unread(0U);
	}

	/* The token stayed the test's, and nothing reached the disk. */
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "a refused call gave the token");
	pnp_card_give();
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_read_with_head_into_one_result_is_refused)
{
	struct pnp_card_result res = result_preset;
	struct pnp_card_result other = result_preset;

	prepare(true, 4096U);
	put_new_file(4096U);
	/* Another owner holds the token: a call that asked for it would report the card busy. */
	zassert_ok(pnp_card_take(K_NO_WAIT));

	/* One structure for both results reports the refusal. */
	memset(head_buf, HEAD_UNREAD, sizeof(head_buf));
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE,
				&res, &res);
	assert_result(&res, PNP_CARD_FAILED, -EINVAL, 0U);
	assert_head_unread(0U);

	/* A structure that the call did not get stays as it was. */
	assert_result(&other, result_preset.status, result_preset.err, result_preset.len);

	/* The token stayed the test's, and nothing reached the disk. */
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "a refused call gave the token");
	pnp_card_give();
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_disk_released(0U);
}

ZTEST(card, test_read_with_head_null_argument_changes_nothing)
{
	struct pnp_card_result res = {
		.status = PNP_CARD_BAD_FILE,
		.err = 1,
		.len = 1U,
	};
	struct pnp_card_result head_res = res;

	/* Only the default run-time checks return on a NULL argument. */
	zassume_true(IS_ENABLED(CONFIG_RUNTIME_ERROR_CHECKS));

	pnp_card_read_with_head(NULL, MOUNT_POINT, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE, &res,
				&head_res);
	pnp_card_read_with_head(DISK_NAME, NULL, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE, &res,
				&head_res);
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, NULL, NEW_PATH, head_buf, HEAD_SIZE, &res,
				&head_res);
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, head_buf, HEAD_SIZE, &res,
				&head_res);
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE,
				NULL, &head_res);
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE,
				&res, NULL);

	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	assert_result(&res, PNP_CARD_BAD_FILE, 1, 1U);
	assert_result(&head_res, PNP_CARD_BAD_FILE, 1, 1U);
	assert_token_free();
}

ZTEST(card, test_read_with_head_with_token_held_is_busy)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;
	int64_t start;

	prepare(true, 4096U);
	put_new_file(4096U);
	zassert_ok(pnp_card_take(K_NO_WAIT));

	/* The call waits as the other reads do: with the default, not at all. */
	start = k_uptime_get();
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);
	if (CONFIG_PNP_CARD_READ_WAIT_MS == 0) {
		assert_both_results(&res, &head_res, PNP_CARD_BUSY, -EBUSY);
	} else {
		zassert_true(k_uptime_delta(&start) >= CONFIG_PNP_CARD_READ_WAIT_MS);
		assert_both_results(&res, &head_res, PNP_CARD_BUSY, -EAGAIN);
	}
	assert_head_unread(0U);

	/* The busy call neither touched the disk nor gave the token back. */
	zassert_equal(disk_state.inits, 0U, "the disk was initialised");
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "the busy call gave the token");
	pnp_card_give();
	assert_disk_released(0U);

	/* With the token free, the call goes through. */
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);
	assert_file_read(&res, 4096U);
	assert_head_read(&head_res, HEAD_SIZE, true);
	assert_one_session();
}

ZTEST(card, test_read_with_head_without_card_or_volume_reports_both)
{
	struct pnp_card_result res;
	struct pnp_card_result head_res;

	card_absent();
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_both_results(&res, &head_res, PNP_CARD_NO_CARD, -ENODEV);
	assert_head_unread(0U);
	zassert_equal(disk_state.inits, 1U, "initialisations: %u", disk_state.inits);
	assert_disk_released(0U);

	/* The disk is all zeros: it holds no FAT volume, and the call makes none. */
	disk_state.init_err = 0;
	reset_counts();
	read_with_head(FILE_PATH, NEW_PATH, HEAD_SIZE, &res, &head_res);

	assert_both_results(&res, &head_res, PNP_CARD_NO_VOLUME, -ENODEV);
	assert_head_unread(0U);
	zassert_true(image_is_zero(), "the disk changed");
	assert_one_session();
}

/* The call with a head, its head's result in refused_res[1]. */
static void read_with_head_refused(struct pnp_card_result *res)
{
	pnp_card_read_with_head(DISK_NAME, MOUNT_POINT, FILE_PATH, NEW_PATH, head_buf, HEAD_SIZE,
				res, &refused_res[1]);
}

ZTEST(card, test_read_with_head_from_interrupt_or_work_queue_is_refused)
{
	/* As check_call_refused() does, with the second result checked in each context. */
	refused_call = read_with_head_refused;

	refuse_begin();
	k_timer_start(&refuse_one_timer, K_MSEC(1), K_NO_WAIT);
	refuse_one_check();
	assert_result(&refused_res[1], PNP_CARD_FAILED, -EPERM, 0U);

	refuse_begin();
	zassert_true(k_work_submit(&refuse_one_work) >= 0);
	refuse_one_check();
	assert_result(&refused_res[1], PNP_CARD_FAILED, -EPERM, 0U);
}

/*
 * The stack that each kind of call uses, in a preemptible thread as the library's callers are. On
 * mps2/an385 with this test's RAM disk, a read used 400 bytes, a head read 424, a read with a head
 * 440 and a removal 424. On a board the SD stack's frames come on top, below the disk layer:
 * measure there before sizing a thread that calls the library. A write used 448 bytes on
 * mps2/an385.
 */
ZTEST(card, test_stack_use_is_measured)
{
	size_t read_used;
	size_t head_used;
	size_t with_head_used;
	size_t write_used;
	size_t remove_used;

	prepare(true, 4096U);

	read_used = stack_used_by(measure_read);
	assert_file_read(&measure_res[0], 4096U);

	head_used = stack_used_by(measure_read_head);
	assert_result(&measure_res[0], PNP_CARD_OK, 0, SECTOR_SIZE);

	write_used = stack_used_by(measure_writes);
	assert_result(&measure_res[0], PNP_CARD_OK, 0, 4096U);
	assert_result(&measure_res[1], PNP_CARD_OK, 0, 1000U);
	assert_result(&measure_res[2], PNP_CARD_OK, 0, 2048U);

	/*
	 * The writes left NEW_PATH, which the removal then takes, and in measure_res[0] the result
	 * that the whole read gives: both results are preset.
	 */
	measure_res[0] = result_preset;
	measure_res[1] = result_preset;
	with_head_used = stack_used_by(measure_read_with_head);
	assert_file_read(&measure_res[0], 4096U);
	assert_result(&measure_res[1], PNP_CARD_OK, 0, SECTOR_SIZE);

	remove_used = stack_used_by(measure_remove);
	assert_result(&measure_res[0], PNP_CARD_OK, 0, 0U);

	TC_PRINT(
		"stack used: read %zu, head read %zu, read with head %zu, write %zu, remove %zu of "
		"%zu bytes\n",
		read_used, head_used, with_head_used, write_used, remove_used,
		(size_t)measure_thread.stack_info.size);
}

/* Where the boot sector of FAT32 names the sector of its free count, and where that keeps it. */
#define BPB_FS_INFO32  48
#define FSI_FREE_COUNT 488

/* Gives the disk the FAT32 disk's operations, empty, and prepares it as prepare() does. */
static void prepare_fat32(bool with_file, size_t len)
{
	test_disk.ops = &fat32_disk_ops;
	volume_format = &fat32_format;
	fat32_kept_count = 0U;

	prepare(with_file, len);

	test_mount();
	zassert_equal(prep_fat.fs_type, FS_FAT32, "volume of type %u", prep_fat.fs_type);
	test_unmount();
	reset_counts();
}

/*
 * The volume's free count on the FAT32 disk. A write can move the kept sectors: the pointer holds
 * until the next call.
 */
static uint8_t *fat32_free_count(void)
{
	size_t at = fat32_find(0U);
	uint32_t sector;

	zassert_true(at < fat32_kept_count, "no boot sector");
	sector = sys_get_le16(&fat32_kept[at].data[BPB_FS_INFO32]);
	at = fat32_find(sector);
	zassert_true(at < fat32_kept_count, "no sector %u with the free count", sector);

	return &fat32_kept[at].data[FSI_FREE_COUNT];
}

/* Where the boot sector of FAT32 keeps the size of each FAT. */
#define BPB_FAT_SZ32 36

/* The FAT32 disk's copy of a sector that it keeps. The pointer holds until the next write. */
static uint8_t *fat32_sector(uint32_t sector)
{
	const size_t at = fat32_find(sector);

	zassert_true(at < fat32_kept_count, "sector %u is not kept", sector);

	return fat32_kept[at].data;
}

/*
 * The first sector of the data area of the FAT32 volume, past the reserved sectors and the FATs,
 * whose counts the boot sector keeps where FAT12 does. The first cluster, of one sector, holds the
 * root directory, and the first file that the volume gets takes the next.
 */
static uint32_t fat32_data_first_sector(void)
{
	const uint8_t *boot = fat32_sector(0U);

	return sys_get_le16(&boot[BPB_RSVD_SEC_CNT]) +
	       ((uint32_t)boot[BPB_NUM_FATS] * sys_get_le32(&boot[BPB_FAT_SZ32]));
}

ZTEST(card, test_fat32_file_is_read)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	read_card(&res);

	assert_file_read(&res, 4096U);
	assert_disk_released(1U);
}

ZTEST(card, test_fat32_head_of_file_is_read)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	read_head(FILE_PATH, HEAD_SIZE, &res);

	assert_head_read(&res, HEAD_SIZE, false);
	assert_disk_released(1U);
}

ZTEST(card, test_fat32_replace_creates_file)
{
	struct pnp_card_result res;

	prepare_fat32(false, 0U);
	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_written(&res, 1001U);
	assert_file_holds(FILE_PATH, 0U, 1001U);
}

ZTEST(card, test_fat32_replace_writes_existing_file_anew)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_written(&res, 1001U);
	assert_file_holds(FILE_PATH, 0U, 1001U);
}

ZTEST(card, test_fat32_append_creates_file)
{
	struct pnp_card_result res;

	prepare_fat32(false, 0U);
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);

	assert_written(&res, 100U);
	assert_file_holds(LOG_PATH, 0U, 100U);
}

ZTEST(card, test_fat32_append_adds_to_existing_file)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	write_card(FILE_PATH, 1000U, PNP_CARD_APPEND, &res);

	assert_written(&res, 1000U);
	assert_file_holds(FILE_PATH, 4096U, 5096U);
}

ZTEST(card, test_fat32_remove_deletes_file)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	remove_card(FILE_PATH, &res);

	assert_result(&res, PNP_CARD_OK, 0, 0U);
	zassert_true(disk_state.writes > 0U, "nothing was written");
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);
}

ZTEST(card, test_fat32_stale_free_count_is_full)
{
	struct pnp_card_result res;
	uint32_t count;

	prepare_fat32(false, 0U);
	count = sys_get_le32(fat32_free_count());
	zassert_true(count > 0U, "no free cluster");

	/* The volume is empty, but its count says that no cluster is free, and FatFs trusts it. */
	sys_put_le32(0U, fat32_free_count());
	write_card(NEW_PATH, 1001U, PNP_CARD_REPLACE, &res);

	/* The file was created, but no cluster was found for its data: it was removed again. */
	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);
	assert_released(1U);
	assert_stat(NEW_PATH, -ENOENT, FS_DIR_ENTRY_FILE);

	/* A host's check of the volume would write the true count back: then the write fits. */
	sys_put_le32(count, fat32_free_count());
	reset_counts();
	write_card(NEW_PATH, 1001U, PNP_CARD_REPLACE, &res);

	assert_written(&res, 1001U);
	assert_file_holds(NEW_PATH, 0U, 1001U);

	TC_PRINT("FAT32 disk: at most %zu of %u sectors kept so far\n", fat32_kept_peak,
		 FAT32_KEPT_MAX);
}

ZTEST(card, test_fat32_replace_at_zero_free_count_leaves_no_file)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	write_card(LOG_PATH, 100U, PNP_CARD_APPEND, &res);
	assert_result(&res, PNP_CARD_OK, 0, 100U);

	/*
	 * The count says that no cluster is free. The removal frees the file's 4096 bytes, which
	 * count as free again, and the data need more than these.
	 */
	sys_put_le32(0U, fat32_free_count());
	reset_counts();
	write_card(FILE_PATH, 8192U, PNP_CARD_REPLACE, &res);

	assert_result(&res, PNP_CARD_FULL, -ENOSPC, 0U);
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);

	/* The other file is as it was. */
	assert_file_holds(LOG_PATH, 0U, 100U);
}

ZTEST(card, test_fat32_empty_replace_leaves_file_of_no_byte)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, NULL, 0U, PNP_CARD_REPLACE, K_NO_WAIT,
		       &res);

	assert_written(&res, 0U);
	assert_file_holds(FILE_PATH, 0U, 0U);
}

ZTEST(card, test_fat32_replace_of_directory_or_read_only_file_is_refused)
{
	struct pnp_card_result res;
	uint8_t *root;
	size_t at = 0U;

	prepare_fat32(true, 4096U);
	test_mount();
	zassert_ok(fs_mkdir(DIR_PATH));
	test_unmount();

	/* The root directory's first sector holds the entries of the file and of the directory. */
	root = fat32_sector(fat32_data_first_sector());
	while ((at < SECTOR_SIZE) && (memcmp(&root[at], FILE_ENTRY, DIR_NAME_SIZE) != 0)) {
		at += DIR_ENTRY_SIZE;
	}
	zassert_true(at < SECTOR_SIZE, "no entry %s in the root directory", FILE_ENTRY);
	root[at + DIR_ATTR] |= ATTR_READ_ONLY;
	reset_counts();

	write_card(FILE_PATH, 1001U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	write_card(DIR_PATH, 100U, PNP_CARD_REPLACE, &res);
	assert_result(&res, PNP_CARD_FAILED, -EACCES, 0U);

	assert_disk_released(2U);
	assert_file_holds(FILE_PATH, 4096U, 4096U);
	assert_stat(DIR_PATH, 0, FS_DIR_ENTRY_DIR);
}

ZTEST(card, test_fat32_replace_write_error_leaves_no_file)
{
	struct pnp_card_result res;

	prepare_fat32(true, 4096U);
	/*
	 * Every write past the root directory's sector fails: the removal and the new entry reach
	 * the disk, the data do not. The replace then removes the new file.
	 */
	disk_state.write_fail_from = fat32_data_first_sector() + 1U;
	write_card(FILE_PATH, 4096U, PNP_CARD_REPLACE, &res);
	disk_state.write_fail_from = NO_FAILURE;

	assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);
	assert_released(1U);
	assert_stat(FILE_PATH, -ENOENT, FS_DIR_ENTRY_FILE);
}

ZTEST(card, test_fat32_replace_close_error_leaves_file_of_no_byte)
{
	struct pnp_card_result res;
	uint32_t first;

	prepare_fat32(false, 0U);
	/*
	 * The new file takes the cluster after the root directory's, and every write after its
	 * first sector fails. As on the other disk, the write succeeds and the close fails.
	 */
	first = fat32_data_first_sector() + 1U;
	disk_state.write_fail_from = first + 1U;
	write_card(NEW_PATH, 1001U, PNP_CARD_REPLACE, &res);
	disk_state.write_fail_from = NO_FAILURE;

	assert_result(&res, PNP_CARD_FAILED, -EIO, 0U);
	zassert_mem_equal(fat32_sector(first), write_data, SECTOR_SIZE,
			  "the write did not reach the disk");
	assert_released(1U);

	/* The close recorded no length, and the removal of the file failed as the close did. */
	assert_file_holds(NEW_PATH, 0U, 0U);
}
