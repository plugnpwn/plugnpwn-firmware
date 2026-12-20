/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What the host asks of the drive, and the data that it moves. The mass
 * storage class hands each command block of the host to its SCSI layer in one
 * call of scsi_cmd(). It moves the data of a READ (10) or WRITE (10) through the
 * same layer in pieces of at most one buffer of the class: it calls
 * scsi_read_data() for each piece that it reads from the disk for the host,
 * and scsi_write_data() for each piece that the host has sent. It makes all
 * three calls from the class's thread and from another object file, so the
 * linker sends each of them to its __wrap_ function below; the class's function
 * stays reachable under its __real_ name.
 *
 * The wrap of scsi_cmd() counts the command block, notes when it came and tells
 * the listener, then calls the class's function unchanged. The wraps of the two
 * data functions call the class's function unchanged, then tell the data
 * listener: the disk's part of the piece is over by then. A piece is work on a
 * command block that has counted already, and counts as nothing. The device's
 * own calls of the disk do not pass through the class, and no wrap sees them.
 *
 * The counts and both listeners change under one lock, so that a reader gets
 * the three values as one command block left them.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_device.h>

/* The class's own header of its SCSI layer: it declares the three wrapped functions. */
#include <usbd_msc_scsi.h>

/*
 * The operation codes of READ (10) and WRITE (10), which the class keeps to
 * itself, and the length of their command blocks. Like the class, the wrap
 * takes a command block for one of them only at that length, which the class
 * has already cut from a block padded to 12 bytes.
 */
#define SCSI_READ_10  0x28U
#define SCSI_WRITE_10 0x2AU
#define SCSI_CB10_LEN 10

/* The class's function, under the name that the linker gives it. */
size_t __real_scsi_cmd(struct scsi_ctx *ctx, const uint8_t *cb, int len,
		       uint8_t data_in_buf[static CONFIG_USBD_MSC_SCSI_BUFFER_SIZE]);

/* What the linker calls instead of it. */
size_t __wrap_scsi_cmd(struct scsi_ctx *ctx, const uint8_t *cb, int len,
		       uint8_t data_in_buf[static CONFIG_USBD_MSC_SCSI_BUFFER_SIZE]);

/* --wrap matches names only: a changed signature in the class must fail the build. */
BUILD_ASSERT(SAME_TYPE(scsi_cmd, __wrap_scsi_cmd) && SAME_TYPE(scsi_cmd, __real_scsi_cmd),
	     "the wrap no longer matches the mass storage class");

/* The class's two functions of the data, under the names that the linker gives them. */
size_t __real_scsi_read_data(struct scsi_ctx *ctx, uint8_t *data_in_buf, size_t length);
size_t __real_scsi_write_data(struct scsi_ctx *ctx, const uint8_t *buf, size_t length);

/* What the linker calls instead of them. */
size_t __wrap_scsi_read_data(struct scsi_ctx *ctx, uint8_t *data_in_buf, size_t length);
size_t __wrap_scsi_write_data(struct scsi_ctx *ctx, const uint8_t *buf, size_t length);

/* Each wrapped signature is pinned the same way. */
BUILD_ASSERT(SAME_TYPE(scsi_read_data, __wrap_scsi_read_data) &&
		     SAME_TYPE(scsi_read_data, __real_scsi_read_data),
	     "the wrap of the reads no longer matches the mass storage class");
BUILD_ASSERT(SAME_TYPE(scsi_write_data, __wrap_scsi_write_data) &&
		     SAME_TYPE(scsi_write_data, __real_scsi_write_data),
	     "the wrap of the writes no longer matches the mass storage class");

/* Guards the state below it: the class's thread writes the counts, any thread the listeners. */
static struct k_spinlock storage_lock;
static struct pnp_usb_device_storage_stats storage_stats;
static void (*storage_listener)(bool read_write);
static void (*storage_data_listener)(void);

size_t __wrap_scsi_cmd(struct scsi_ctx *ctx, const uint8_t *cb, int len,
		       uint8_t data_in_buf[static CONFIG_USBD_MSC_SCSI_BUFFER_SIZE])
{
	const bool read_write =
		(len == SCSI_CB10_LEN) && ((cb[0] == SCSI_READ_10) || (cb[0] == SCSI_WRITE_10));
	/* At least 1, so that 0 means that no command block has come. */
	int64_t now = k_uptime_get();
	void (*listener)(bool read_write);
	k_spinlock_key_t key;

	if (now == 0) {
		now = 1;
	}

	key = k_spin_lock(&storage_lock);
	storage_stats.commands++;
	if (read_write) {
		storage_stats.read_writes++;
	}
	storage_stats.last_ms = now;
	listener = storage_listener;
	k_spin_unlock(&storage_lock, key);

	/*
	 * Outside the lock, so that the listener may read the counts. Before the
	 * class's function, so that the listener hears of the command before the
	 * class calls the disk or answers the host, and nothing runs between the
	 * class's function and the class's own handling of what it returns.
	 */
	if (listener != NULL) {
		listener(read_write);
	}

	return __real_scsi_cmd(ctx, cb, len, data_in_buf);
}

/*
 * Tells the data listener of a piece, in the class's thread. Outside the lock,
 * so that the listener may read the counts.
 */
static void storage_data_done(void)
{
	void (*listener)(void);
	k_spinlock_key_t key;

	key = k_spin_lock(&storage_lock);
	listener = storage_data_listener;
	k_spin_unlock(&storage_lock, key);

	if (listener != NULL) {
		listener();
	}
}

/*
 * Each data wrap tells the listener after the class's function, whatever that
 * returned: the function reads the piece from the disk, or writes it there and
 * after the last piece of a write synchronises the disk, so the disk's part of
 * the piece is over when the listener hears of it.
 */
size_t __wrap_scsi_read_data(struct scsi_ctx *ctx, uint8_t *data_in_buf, size_t length)
{
	const size_t moved = __real_scsi_read_data(ctx, data_in_buf, length);

	storage_data_done();

	return moved;
}

size_t __wrap_scsi_write_data(struct scsi_ctx *ctx, const uint8_t *buf, size_t length)
{
	const size_t moved = __real_scsi_write_data(ctx, buf, length);

	storage_data_done();

	return moved;
}

void pnp_usb_device_storage_stats(struct pnp_usb_device_storage_stats *stats)
{
	k_spinlock_key_t key;

	CHECKIF(stats == NULL) {
		return;
	}

	key = k_spin_lock(&storage_lock);
	*stats = storage_stats;
	k_spin_unlock(&storage_lock, key);
}

void pnp_usb_device_storage_listener(void (*cb)(bool read_write))
{
	k_spinlock_key_t key;

	key = k_spin_lock(&storage_lock);
	storage_listener = cb;
	k_spin_unlock(&storage_lock, key);
}

void pnp_usb_device_storage_data_listener(void (*cb)(void))
{
	k_spinlock_key_t key;

	key = k_spin_lock(&storage_lock);
	storage_data_listener = cb;
	k_spin_unlock(&storage_lock, key);
}
