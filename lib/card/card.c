/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A read takes the card's owner token and the disk, mounts its FAT volume read-only and without
 * formatting, reads the file whole and gives the disk and the token back. The disk layer counts
 * references, and the driver sees a DEINIT only when the last one goes. The read holds the
 * reference of its initialisation, that of the mount's power-on, and one more each time FatFs
 * finds the disk not initialised at a later call and powers it on again. The read therefore ends
 * with one forced DEINIT, which drops them all: the driver's DEINIT runs once, and the next read
 * runs the driver's init again. While a read holds the token nobody else holds a reference: an
 * owner outside the library ends its own before it gives the token back.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/check.h>

#include <ff.h>

#include <plugnpwn/card.h>

LOG_MODULE_REGISTER(pnp_card, CONFIG_PNP_CARD_LOG_LEVEL);

/*
 * The card's owner token. A semaphore has no owner thread and no priority inheritance, so the
 * owner outside the library may give it back from another thread than the one that took it.
 */
static K_SEM_DEFINE(card_token, 1, 1);

static uint8_t card_buf[CONFIG_PNP_CARD_BUFFER_SIZE];

/* FatFs's state of the volume while it is mounted. */
static FATFS card_fat;

static struct fs_mount_t card_mnt = {
	.type = FS_FATFS,
	.fs_data = &card_fat,
};

static void read_file(const char *path, struct pnp_card_result *res)
{
	struct fs_dirent entry;
	struct fs_file_t file;
	size_t len = 0U;
	ssize_t rc;
	int err;

	/* fs_stat() reports a missing file without the error log of fs_open(). */
	err = fs_stat(path, &entry);
	if (err != 0) {
		res->status = (err == -ENOENT) ? PNP_CARD_NO_FILE : PNP_CARD_NO_CARD;
		res->err = err;
		return;
	}

	/* The length is checked before any byte is read. */
	if (entry.size > sizeof(card_buf)) {
		res->status = PNP_CARD_BAD_FILE;
		res->err = -EFBIG;
		return;
	}

	fs_file_t_init(&file);
	err = fs_open(&file, path, FS_O_READ);
	if (err != 0) {
		res->status = (err == -ENOENT) ? PNP_CARD_NO_FILE : PNP_CARD_NO_CARD;
		res->err = err;
		return;
	}

	do {
		rc = fs_read(&file, &card_buf[len], sizeof(card_buf) - len);
		if (rc > 0) {
			len += (size_t)rc;
		}
	} while ((rc > 0) && (len < sizeof(card_buf)));

	if (rc < 0) {
		res->status = PNP_CARD_BAD_FILE;
		res->err = (int)rc;
	} else {
		res->status = PNP_CARD_OK;
		res->err = 0;
		res->len = len;
	}

	/* The file was only read: a failed close loses nothing and goes to the log only. */
	err = fs_close(&file);
	if (err != 0) {
		LOG_WRN("close failed (%d)", err);
	}
}

/*
 * Gives back every reference that the read holds, after the unmount of a mount that succeeded.
 * An error here is logged and leaves the result as it is.
 */
static void release_disk(const char *disk, bool mounted)
{
	bool force = true;
	int err;

	if (mounted) {
		/*
		 * It fails only if something else dropped the disk's references during the read,
		 * which the library's contract forbids.
		 */
		err = fs_unmount(&card_mnt);
		if (err != 0) {
			LOG_WRN("unmount failed (%d)", err);
		}
	}

	/*
	 * A mount that failed keeps the reference of its power-on and cannot be unmounted, and
	 * FatFs may have taken the disk again during the read. A forced DEINIT sets the count to 0
	 * and calls the driver's DEINIT once. It returns 0 whatever the driver returns, and fails
	 * only when the disk layer has no ioctl op of the disk to call.
	 */
	err = disk_access_ioctl(disk, DISK_IOCTL_CTRL_DEINIT, &force);
	if (err != 0) {
		LOG_WRN("disk release failed (%d)", err);
	}
}

/* Gives back the volume, every reference to the disk and the token. */
static void card_end(const char *disk, bool mounted)
{
	release_disk(disk, mounted);
	k_sem_give(&card_token);
}

/*
 * Takes the token, the disk and its volume. When one of them cannot be had, the result says
 * why and nothing stays taken.
 */
static bool card_begin(const char *disk, const char *mount_point, uint8_t mount_flags,
		       k_timeout_t timeout, struct pnp_card_result *res)
{
	int err;

	err = k_sem_take(&card_token, timeout);
	if (err != 0) {
		res->status = PNP_CARD_BUSY;
		res->err = err;
		return false;
	}

	err = disk_access_init(disk);
	if (err != 0) {
		/* A disk that did not initialise holds no reference to give back. */
		res->status = PNP_CARD_NO_CARD;
		res->err = err;
		k_sem_give(&card_token);
		return false;
	}

	card_mnt.mnt_point = mount_point;
	card_mnt.flags = mount_flags;

	err = fs_mount(&card_mnt);
	if (err != 0) {
		res->status = (err == -ENODEV) ? PNP_CARD_NO_VOLUME : PNP_CARD_NO_CARD;
		res->err = err;
		card_end(disk, false);
		return false;
	}

	return true;
}

int pnp_card_take(k_timeout_t timeout)
{
	return k_sem_take(&card_token, timeout);
}

void pnp_card_give(void)
{
	k_sem_give(&card_token);
}

void pnp_card_read(const char *disk, const char *mount_point, const char *path,
		   struct pnp_card_result *res)
{
	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) || (res == NULL)) {
		return;
	}

	res->len = 0U;

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT | FS_MOUNT_FLAG_READ_ONLY,
		       K_MSEC(CONFIG_PNP_CARD_READ_WAIT_MS), res)) {
		read_file(path, res);
		card_end(disk, true);
	}
}

const uint8_t *pnp_card_data(void)
{
	return card_buf;
}
