/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What the host asks of the drive. The mass storage class hands each command
 * block of the host to its SCSI layer in one call of scsi_cmd(), from the
 * class's thread and from another object file, so the linker sends that call to
 * __wrap_scsi_cmd() below; the class's function stays reachable as
 * __real_scsi_cmd(). The wrap counts the command block, notes when it came and
 * tells the listener, then calls the class's function unchanged. The device's
 * own calls of the disk do not pass through the class, and the wrap never sees
 * them.
 *
 * The counts and the listener change under one lock, so that a reader gets the
 * three values as one command block left them.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/check.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/usb_device.h>

/* The class's own header of its SCSI layer: it declares scsi_cmd(). */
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

/* Guards the state below it: the class's thread writes the counts, any thread the listener. */
static struct k_spinlock storage_lock;
static struct pnp_usb_device_storage_stats storage_stats;
static void (*storage_listener)(bool read_write);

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
