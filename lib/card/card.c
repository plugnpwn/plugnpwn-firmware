/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Every call that reads, writes or removes a file takes the card's owner token, takes the disk,
 * mounts its FAT volume without formatting, does its one file operation, or the two reads of
 * pnp_card_read_with_head(), and gives the disk and the token back. pnp_card_take() and
 * pnp_card_give() hold the token for an owner outside the library, and pnp_card_disk_init()
 * takes the disk for whoever holds the token, these calls included: it takes no token, and the
 * reference of an initialisation that succeeds stays with its caller. The disk layer counts
 * references, and the driver sees a DEINIT only when the last one goes. A call holds the
 * reference of its initialisation, that of the mount's power-on, and one more each time FatFs
 * finds the disk not initialised at a later call and powers it on again. The call therefore ends
 * with one forced DEINIT, which drops them all: the driver's DEINIT runs once, and the next call
 * runs the driver's init again. While a call holds the token nobody else holds a reference: an
 * owner outside the library ends its own before it gives the token back.
 */

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/check.h>

#include <ff.h>

#include <plugnpwn/card.h>

LOG_MODULE_REGISTER(pnp_card, CONFIG_PNP_CARD_LOG_LEVEL);

/* The longest body and extension of a short name. */
#define NAME_BODY_MAX 8U
#define NAME_EXT_MAX  3U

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

/*
 * A character of a short name: printable ASCII, but not the space, at which FatFs ends a name,
 * the slash and the backslash, which separate names, the dot, which is the one separator of
 * body and extension, and the signs that FatFs rejects. A byte above ASCII would be taken in
 * the volume's code page, not as the caller meant it.
 */
static bool is_name_char(char c)
{
	return (c > ' ') && (c < '\x7f') && (strchr("\"*+,./:;<=>?[\\]|", c) == NULL);
}

/*
 * Whether the len characters at body name a device of DOS and Windows: CON, PRN, AUX, NUL, COM1
 * to COM9 or LPT1 to LPT9, in any case. Such a host takes a name with that body for the device,
 * whatever its extension, and cannot open the file. FatFs takes these names as any other.
 */
static bool is_device_name(const char *body, size_t len)
{
	char name[4];

	if ((len != 3U) && (len != 4U)) {
		return false;
	}

	for (size_t i = 0U; i < len; i++) {
		name[i] = (char)toupper((unsigned char)body[i]);
	}

	if (len == 3U) {
		return (memcmp(name, "CON", 3) == 0) || (memcmp(name, "PRN", 3) == 0) ||
		       (memcmp(name, "AUX", 3) == 0) || (memcmp(name, "NUL", 3) == 0);
	}

	return ((memcmp(name, "COM", 3) == 0) || (memcmp(name, "LPT", 3) == 0)) &&
	       (name[3] >= '1') && (name[3] <= '9');
}

/*
 * Whether the len characters at name form a short name: a body of one to eight characters that
 * names no device and, optionally, a dot and an extension of one to three.
 */
static bool is_short_name(const char *name, size_t len)
{
	const char *dot = memchr(name, '.', len);
	size_t body = len;
	size_t ext = 0U;
	bool valid;

	if (dot != NULL) {
		body = (size_t)(dot - name);
		ext = len - body - 1U;
	}

	valid = (body > 0U) && (body <= NAME_BODY_MAX) &&
		((dot == NULL) || ((ext > 0U) && (ext <= NAME_EXT_MAX)));

	for (size_t i = 0U; valid && (i < len); i++) {
		valid = (&name[i] == dot) || is_name_char(name[i]);
	}

	return valid && !is_device_name(name, body);
}

/*
 * Whether path is mount_point followed by one or more short names, each after one slash. FatFs
 * without long names takes no other names, and a path under another mount point is not on the
 * card.
 */
static bool is_short_path(const char *mount_point, const char *path)
{
	const size_t mp_len = strlen(mount_point);
	const char *name;
	size_t len;
	bool valid;

	if ((strncmp(path, mount_point, mp_len) != 0) || (path[mp_len] != '/')) {
		return false;
	}

	/* name points at the slash before each name, and at the path's end after the last. */
	name = &path[mp_len];
	do {
		len = strcspn(&name[1], "/");
		valid = is_short_name(&name[1], len);
		name = &name[1U + len];
	} while (valid && (*name == '/'));

	return valid;
}

/*
 * Reads at most size bytes from the start of the file at path into buf. A whole read refuses a
 * file longer than size; a read of the head takes the first size bytes of any file.
 */
static void read_file(const char *path, uint8_t *buf, size_t size, bool whole,
		      struct pnp_card_result *res)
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
	if (whole && (entry.size > size)) {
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
		rc = fs_read(&file, &buf[len], size - len);
		if (rc > 0) {
			len += (size_t)rc;
		}
	} while ((rc > 0) && (len < size));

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
 * Removes the file at path, which a replace then creates anew. Emptied in place, the file would
 * give its clusters away while its entry on the card still named them, and a restart could leave
 * that entry over the new data or over another file's. A removal takes the entry off the card
 * before it frees the clusters. A directory at path is left to the open, which refuses it.
 */
static int remove_replaced(const char *path)
{
	struct fs_dirent entry;
	int err;

	/* fs_stat() reports a missing entry without the error log of fs_unlink(). */
	err = fs_stat(path, &entry);
	if (err == -ENOENT) {
		/* Nothing to remove. A missing directory of the path fails at the open. */
		return 0;
	}
	if ((err == 0) && (entry.type == FS_DIR_ENTRY_FILE)) {
		err = fs_unlink(path);
	}

	return err;
}

/*
 * Writes the data at the end of the file in one write. A replace removes the file first and
 * creates it anew; when the data cannot be written whole, it removes the new file again, so that
 * no part of them stays at the path.
 */
static void write_file(const char *path, const void *data, size_t len,
		       enum pnp_card_write_mode mode, struct pnp_card_result *res)
{
	const fs_mode_t flags =
		FS_O_CREATE | FS_O_WRITE | ((mode == PNP_CARD_APPEND) ? FS_O_APPEND : 0);
	const bool replace = (mode == PNP_CARD_REPLACE);
	struct fs_file_t file;
	ssize_t rc = 0;
	int err = 0;

	if (replace) {
		err = remove_replaced(path);
	}
	if (err == 0) {
		fs_file_t_init(&file);
		err = fs_open(&file, path, flags);
	}
	if (err != 0) {
		res->status = PNP_CARD_FAILED;
		res->err = err;
		return;
	}

	/*
	 * A replace puts the new file's entry on the card at once, with no cluster and no length.
	 * The sync also clears the file system's mark that the file changed, which only a write
	 * that succeeds or stops short sets again. The close records the cluster and the length
	 * only with the mark set: after a failed write the entry keeps no byte of the data.
	 */
	if (replace) {
		rc = fs_sync(&file);
	}
	if (rc == 0) {
		rc = fs_write(&file, data, len);
	}

	if (rc < 0) {
		res->status = PNP_CARD_FAILED;
		res->err = (int)rc;
	} else if ((size_t)rc < len) {
		/* At a full volume FatFs stops and reports the bytes written, not an error. */
		res->status = PNP_CARD_FULL;
		res->err = -ENOSPC;
		res->len = replace ? 0U : (size_t)rc;
	} else {
		res->status = PNP_CARD_OK;
		res->err = 0;
		res->len = len;
	}

	if (replace && (res->status == PNP_CARD_FULL)) {
		/*
		 * Emptied before the close, the file has no length for the close to record. The
		 * file system sets its cluster and length to none even when freeing the clusters
		 * fails, which then only loses space.
		 */
		err = fs_truncate(&file, 0);
		if (err != 0) {
			LOG_WRN("emptying failed (%d)", err);
		}
	}

	/*
	 * The close writes the directory entry and the FAT and syncs the disk: until it succeeds
	 * the data are not on the card. The file system frees the file even when the close fails,
	 * so a failed close is not repeated.
	 */
	err = fs_close(&file);
	if ((err != 0) && (res->status != PNP_CARD_FAILED)) {
		res->status = PNP_CARD_FAILED;
		res->err = err;
		res->len = 0U;
	}

	/*
	 * At best no file stays. Where the card refuses the removal, the path keeps a file of no
	 * byte or, after a failed close, possibly the whole file.
	 */
	if (replace && (res->status != PNP_CARD_OK)) {
		err = fs_unlink(path);
		if (err != 0) {
			LOG_WRN("removal of the unfinished file failed (%d)", err);
		}
	}
}

static void remove_file(const char *path, struct pnp_card_result *res)
{
	struct fs_dirent entry;
	int err;

	/* fs_stat() reports a missing entry without the error log of fs_unlink(). */
	err = fs_stat(path, &entry);
	if (err != 0) {
		res->status = (err == -ENOENT) ? PNP_CARD_NO_FILE : PNP_CARD_FAILED;
		res->err = err;
	} else if (entry.type == FS_DIR_ENTRY_DIR) {
		/* fs_unlink() would remove an empty directory: the library removes files only. */
		res->status = PNP_CARD_FAILED;
		res->err = -EISDIR;
	} else {
		err = fs_unlink(path);
		res->status = (err == 0) ? PNP_CARD_OK : PNP_CARD_FAILED;
		res->err = err;
	}
}

/*
 * Gives back every reference that the call holds, after the unmount of a mount that succeeded.
 * An error here is logged and leaves the result as it is.
 */
static void release_disk(const char *disk, bool mounted)
{
	bool force = true;
	int err;

	if (mounted) {
		/*
		 * The call's own reference keeps the disk initialised, so the unmount only drops
		 * the mount's. It fails only if something else dropped the disk's references during
		 * the call, which the library's contract forbids.
		 */
		err = fs_unmount(&card_mnt);
		if (err != 0) {
			LOG_WRN("unmount failed (%d)", err);
		}
	}

	/*
	 * A mount that failed keeps the reference of its power-on and cannot be unmounted, and
	 * FatFs may have taken the disk again during the call. A forced DEINIT sets the count to 0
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
 * why and nothing stays taken. A caller in an interrupt or on the system work queue gets none.
 */
static bool card_begin(const char *disk, const char *mount_point, uint8_t mount_flags,
		       k_timeout_t timeout, struct pnp_card_result *res)
{
	int err;

	/*
	 * The call blocks: an interrupt cannot, and the system work queue would hold back its
	 * other work, such as a give of the token, for the whole call.
	 */
	if (k_is_in_isr() || (k_current_get() == k_work_queue_thread_get(&k_sys_work_q))) {
		res->status = PNP_CARD_FAILED;
		res->err = -EPERM;
		return false;
	}

	err = k_sem_take(&card_token, timeout);
	if (err != 0) {
		res->status = PNP_CARD_BUSY;
		res->err = err;
		return false;
	}

	err = pnp_card_disk_init(disk);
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

int pnp_card_disk_init(const char *disk)
{
	int64_t start;
	int64_t took;
	int err;

	CHECKIF(disk == NULL) {
		return -EINVAL;
	}

	start = k_uptime_get();
	err = disk_access_init(disk);
	if (err == 0) {
		return 0;
	}

	/*
	 * A failure that took the bound or longer is a card that never became ready; no medium or
	 * a failed status call is no card. Neither gets a second try.
	 */
	took = k_uptime_get() - start;
	if ((took >= CONFIG_PNP_CARD_INIT_RETRY_MS) ||
	    (disk_access_status(disk) != DISK_STATUS_UNINIT)) {
		return err;
	}

	LOG_WRN("%s: initialisation failed (%d) after %d ms, once more", disk, err, (int)took);

	return disk_access_init(disk);
}

void pnp_card_read(const char *disk, const char *mount_point, const char *path,
		   struct pnp_card_result *res)
{
	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) || (res == NULL)) {
		return;
	}

	res->len = 0U;

	/* Checked before the token: a refused call touches nothing. */
	if (!is_short_path(mount_point, path)) {
		res->status = PNP_CARD_FAILED;
		res->err = -EINVAL;
		return;
	}

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT | FS_MOUNT_FLAG_READ_ONLY,
		       K_MSEC(CONFIG_PNP_CARD_READ_WAIT_MS), res)) {
		read_file(path, card_buf, sizeof(card_buf), true, res);
		card_end(disk, true);
	}
}

const uint8_t *pnp_card_data(void)
{
	return card_buf;
}

void pnp_card_read_head(const char *disk, const char *mount_point, const char *path, void *buf,
			size_t size, struct pnp_card_result *res)
{
	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) || (res == NULL)) {
		return;
	}

	res->len = 0U;

	/* Checked before the token: a refused call touches nothing. */
	if ((buf == NULL) || (size == 0U) || !is_short_path(mount_point, path)) {
		res->status = PNP_CARD_FAILED;
		res->err = -EINVAL;
		return;
	}

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT | FS_MOUNT_FLAG_READ_ONLY,
		       K_MSEC(CONFIG_PNP_CARD_READ_WAIT_MS), res)) {
		read_file(path, buf, size, false, res);
		card_end(disk, true);
	}
}

void pnp_card_read_with_head(const char *disk, const char *mount_point, const char *path,
			     const char *head_path, void *head_buf, size_t head_size,
			     struct pnp_card_result *res, struct pnp_card_result *head_res)
{
	bool head_read = false;

	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) || (head_path == NULL) ||
		(res == NULL) || (head_res == NULL)) {
		return;
	}

	head_res->len = 0U;
	res->len = 0U;

	/*
	 * Checked before the token: a refused call touches nothing. One structure given for both
	 * results could not report both reads.
	 */
	if ((head_buf == NULL) || (head_size == 0U) || (res == head_res) ||
	    !is_short_path(mount_point, path) || !is_short_path(mount_point, head_path)) {
		res->status = PNP_CARD_FAILED;
		res->err = -EINVAL;
		head_res->status = PNP_CARD_FAILED;
		head_res->err = -EINVAL;
		return;
	}

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT | FS_MOUNT_FLAG_READ_ONLY,
		       K_MSEC(CONFIG_PNP_CARD_READ_WAIT_MS), res)) {
		read_file(path, card_buf, sizeof(card_buf), true, res);
		/*
		 * After the card or its file system failed in the first read, a second read would
		 * only wait out the card's time-outs once more.
		 */
		head_read = (res->status != PNP_CARD_NO_CARD);
		if (head_read) {
			read_file(head_path, head_buf, head_size, false, head_res);
		}
		card_end(disk, true);
	}

	/* A head that was not read reports what stopped it: the session or the first read. */
	if (!head_read) {
		head_res->status = res->status;
		head_res->err = res->err;
	}
}

void pnp_card_write(const char *disk, const char *mount_point, const char *path, const void *data,
		    size_t len, enum pnp_card_write_mode mode, k_timeout_t timeout,
		    struct pnp_card_result *res)
{
	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) ||
		((data == NULL) && (len != 0U)) || (res == NULL)) {
		return;
	}

	res->len = 0U;

	/* Checked before the token: a refused call touches nothing. */
	if (((mode != PNP_CARD_REPLACE) && (mode != PNP_CARD_APPEND)) ||
	    !is_short_path(mount_point, path)) {
		res->status = PNP_CARD_FAILED;
		res->err = -EINVAL;
		return;
	}

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT, timeout, res)) {
		write_file(path, data, len, mode, res);
		card_end(disk, true);
	}
}

void pnp_card_remove(const char *disk, const char *mount_point, const char *path,
		     k_timeout_t timeout, struct pnp_card_result *res)
{
	CHECKIF((disk == NULL) || (mount_point == NULL) || (path == NULL) || (res == NULL)) {
		return;
	}

	res->len = 0U;

	/* Checked before the token: a refused call touches nothing. */
	if (!is_short_path(mount_point, path)) {
		res->status = PNP_CARD_FAILED;
		res->err = -EINVAL;
		return;
	}

	if (card_begin(disk, mount_point, FS_MOUNT_FLAG_NO_FORMAT, timeout, res)) {
		remove_file(path, res);
		card_end(disk, true);
	}
}
