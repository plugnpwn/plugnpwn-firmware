/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The front disk is a disk of the disk access layer whose operations go to the card's disk while
 * the drive is lent. Each operation holds the I/O lock for its whole duration, and the lend and
 * the withdraw change the state under that lock: a withdraw therefore waits for the host's call
 * in flight, and every later call sees the drive withdrawn. The lend's and the withdraw's own
 * calls of the card run outside the I/O lock, at times when no call of the host can reach the
 * card: before the lend marks the drive lent, and after the withdraw has marked it withdrawn.
 *
 * While lent, the drive holds the card library's owner token and the card's only reference, the
 * one that the lend's initialisation took. The withdraw ends it with a forced DEINIT, as the card
 * library ends its own: the count is 0 afterwards, and the next user initialises the card again.
 *
 * Three locks, taken in this order: the control lock serialises the init, the lend and the
 * withdraw; the I/O lock serialises the operations of the disk and the changes of state; the
 * activity lock guards what the queries and the waits read, so that they never wait for a call
 * of the card.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/check.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>

LOG_MODULE_REGISTER(pnp_drive, CONFIG_PNP_DRIVE_LOG_LEVEL);

#define CARD_DISK CONFIG_PNP_DRIVE_CARD

/* What a call of the host was, for its count and for the waits. */
enum call_kind {
	CALL_STATUS,
	CALL_READ,
	CALL_WRITE,
	CALL_SYNC,
	CALL_CONTROL,
};

static K_MUTEX_DEFINE(ctl_lock);
static K_MUTEX_DEFINE(io_lock);
static K_MUTEX_DEFINE(act_lock);
static K_CONDVAR_DEFINE(act_cond);

/* The front disk is registered; under the control lock. */
static bool registered;

/*
 * The drive is lent. Only the lend and the withdraw write it, holding all three locks, so a read
 * under any one of them is consistent.
 */
static bool lent;

/* The card's sizes, kept at the lend for the host's size queries; under the I/O lock. */
static uint32_t sector_count;
static uint32_t sector_size;

/* The rest is under the activity lock. */
static struct pnp_drive_activity activity;

/* A status call was refused since the last withdraw; true until the first withdraw. */
static bool seen = true;

/* A read or write call is in progress. */
static bool io_busy;

/*
 * Read and write calls that have ended, and sync or status calls that closed a write command:
 * each starts the quiet time again, and a wait notices it by the change of this count.
 */
static uint32_t io_ends;

/*
 * A write call that reached the card has ended, and no sync call or status call has come since:
 * the host may be between two buffers of a write command. The class syncs after the last buffer
 * of a write command and after a failed write, and begins every command that reaches the disk
 * with a status call. A withdraw and a lend leave it as it is, since a slow host can go on with
 * its command after both.
 */
static bool write_open;

/* Every call of the host counts once, as answered or as refused. */
static uint32_t host_calls(void)
{
	return activity.answered + activity.refused;
}

/* Marks the start of a read or write call, under the I/O lock. */
static void io_start(void)
{
	(void)k_mutex_lock(&act_lock, K_FOREVER);
	io_busy = true;
	(void)k_mutex_unlock(&act_lock);
}

/* Counts a call of the host as it ends, under the I/O lock, and wakes the waits. */
static void call_end(enum call_kind kind, bool answered)
{
	(void)k_mutex_lock(&act_lock, K_FOREVER);

	if (answered) {
		activity.answered++;
	} else {
		activity.refused++;
		/* Only a status call tells the host that there is no medium. */
		if (kind == CALL_STATUS) {
			seen = true;
		}
	}

	if ((kind == CALL_READ) || (kind == CALL_WRITE)) {
		io_busy = false;
		io_ends++;
		activity.last_io_ms = k_uptime_get();
	}

	/* Changed under the lock of the call's end, so that a wait sees both at once. */
	if ((kind == CALL_WRITE) && answered) {
		write_open = true;
	} else if ((kind == CALL_SYNC) || (kind == CALL_STATUS)) {
		/*
		 * The call that closes a write command starts the quiet time again: a wait that
		 * only the command held would otherwise end at the very call with which the host
		 * begins its next command. A call that finds none open counts nothing, so that the
		 * host's periodic status calls do not keep the drive from ever being quiet.
		 */
		if (write_open) {
			io_ends++;
		}
		write_open = false;
	} else {
		/* A read, a refused write and the other control calls leave it as it is. */
	}

	(void)k_condvar_broadcast(&act_cond);
	(void)k_mutex_unlock(&act_lock);
}

static int front_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	/* The lend initialises the card: a user's init of the front disk has nothing to do. */
	return 0;
}

static int front_status(struct disk_info *disk)
{
	int status = DISK_STATUS_NOMEDIA;

	ARG_UNUSED(disk);

	(void)k_mutex_lock(&io_lock, K_FOREVER);
	if (lent && (disk_access_status(CARD_DISK) == DISK_STATUS_OK)) {
		status = DISK_STATUS_OK;
	}
	call_end(CALL_STATUS, status == DISK_STATUS_OK);
	(void)k_mutex_unlock(&io_lock);

	return status;
}

static int front_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	int err = -ENODEV;

	ARG_UNUSED(disk);

	(void)k_mutex_lock(&io_lock, K_FOREVER);
	io_start();
	if (lent) {
		err = disk_access_read(CARD_DISK, buf, sector, count);
	}
	call_end(CALL_READ, lent);
	(void)k_mutex_unlock(&io_lock);

	return err;
}

static int front_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector, uint32_t count)
{
	int err = -ENODEV;

	ARG_UNUSED(disk);

	(void)k_mutex_lock(&io_lock, K_FOREVER);
	io_start();
	if (lent) {
		err = disk_access_write(CARD_DISK, buf, sector, count);
	}
	/* A write that reached the card counts as answered, whatever the card returned. */
	call_end(CALL_WRITE, lent);
	(void)k_mutex_unlock(&io_lock);

	return err;
}

static int front_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	int err;

	ARG_UNUSED(disk);

	/*
	 * The card's reference belongs to the lend and the withdraw: a user that initialises or
	 * releases the front disk changes nothing at the card.
	 */
	if ((cmd == DISK_IOCTL_CTRL_INIT) || (cmd == DISK_IOCTL_CTRL_DEINIT)) {
		return 0;
	}

	(void)k_mutex_lock(&io_lock, K_FOREVER);
	if (!lent) {
		/* The size queries fail too, so that every query of the medium finds none. */
		err = -ENODEV;
	} else {
		switch (cmd) {
		case DISK_IOCTL_GET_SECTOR_COUNT:
			/* Kept at the lend: the size queries take no lock of the card. */
			*(uint32_t *)buf = sector_count;
			err = 0;
			break;
		case DISK_IOCTL_GET_SECTOR_SIZE:
			*(uint32_t *)buf = sector_size;
			err = 0;
			break;
		case DISK_IOCTL_CTRL_SYNC:
		case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
			err = disk_access_ioctl(CARD_DISK, cmd, buf);
			break;
		default:
			err = -ENOTSUP;
			break;
		}
	}
	call_end((cmd == DISK_IOCTL_CTRL_SYNC) ? CALL_SYNC : CALL_CONTROL, lent);
	(void)k_mutex_unlock(&io_lock);

	return err;
}

static const struct disk_operations front_ops = {
	.init = front_init,
	.status = front_status,
	.read = front_read,
	.write = front_write,
	.ioctl = front_ioctl,
};

static struct disk_info front_disk = {
	.name = CONFIG_PNP_DRIVE_NAME,
	.ops = &front_ops,
};

/*
 * Marks the drive lent, with the card's sizes, or withdrawn; under the control lock. The I/O lock
 * makes the change wait for the host's call in flight, and every later call sees it.
 */
static void set_state(bool now_lent, uint32_t count, uint32_t size)
{
	(void)k_mutex_lock(&io_lock, K_FOREVER);
	sector_count = count;
	sector_size = size;

	(void)k_mutex_lock(&act_lock, K_FOREVER);
	lent = now_lent;
	if (!now_lent) {
		/* The wait for the host to see the medium go counts refusals from here on. */
		seen = false;
	}
	(void)k_mutex_unlock(&act_lock);

	(void)k_mutex_unlock(&io_lock);
}

/*
 * Ends the drive's reference to the card, which with the token held is the card's only one. A
 * forced DEINIT sets the count to 0 and calls the driver's DEINIT once; it returns 0 whatever the
 * driver returns, and fails only when the card's disk has no control operation to call.
 */
static int release_card(void)
{
	bool force = true;
	int err;

	err = disk_access_ioctl(CARD_DISK, DISK_IOCTL_CTRL_DEINIT, &force);
	if (err != 0) {
		LOG_WRN("card release failed (%d)", err);
	}

	return err;
}

/*
 * Takes the token and a reference to the card, and reads the card's sizes. When one of them
 * cannot be had, nothing stays taken.
 */
static int take_card(k_timeout_t take, uint32_t *count, uint32_t *size)
{
	int err;

	err = pnp_card_take(take);
	if (err != 0) {
		return err;
	}

	err = pnp_card_disk_init(CARD_DISK);
	if (err != 0) {
		/* A card that did not initialise holds no reference to end. */
		pnp_card_give();
		return err;
	}

	if (disk_access_status(CARD_DISK) != DISK_STATUS_OK) {
		err = -ENODEV;
	} else {
		err = disk_access_ioctl(CARD_DISK, DISK_IOCTL_GET_SECTOR_COUNT, count);
		if (err == 0) {
			err = disk_access_ioctl(CARD_DISK, DISK_IOCTL_GET_SECTOR_SIZE, size);
		}
	}

	if (err != 0) {
		/* The lend's error is the one to report; a failed release is logged. */
		(void)release_card();
		pnp_card_give();
	}

	return err;
}

int pnp_drive_init(void)
{
	int err;

	(void)k_mutex_lock(&ctl_lock, K_FOREVER);

	if (registered) {
		err = -EALREADY;
	} else {
		err = disk_access_register(&front_disk);
		registered = (err == 0);
	}

	(void)k_mutex_unlock(&ctl_lock);

	return err;
}

int pnp_drive_lend(k_timeout_t take)
{
	uint32_t count = 0U;
	uint32_t size = 0U;
	int err;

	(void)k_mutex_lock(&ctl_lock, K_FOREVER);

	if (!registered) {
		err = -EPERM;
	} else if (lent) {
		err = -EALREADY;
	} else {
		err = take_card(take, &count, &size);
		if (err == 0) {
			set_state(true, count, size);
			LOG_DBG("lent: %u sectors of %u bytes", count, size);
		}
	}

	(void)k_mutex_unlock(&ctl_lock);

	return err;
}

int pnp_drive_withdraw(void)
{
	int err;
	int ret;

	(void)k_mutex_lock(&ctl_lock, K_FOREVER);

	if (!lent) {
		ret = -EALREADY;
	} else {
		set_state(false, 0U, 0U);

		/* From here on no call of the host reaches the card. */
		ret = disk_access_ioctl(CARD_DISK, DISK_IOCTL_CTRL_SYNC, NULL);
		if (ret != 0) {
			LOG_WRN("card sync failed (%d)", ret);
		}

		err = release_card();
		if (ret == 0) {
			ret = err;
		}

		pnp_card_give();
		LOG_DBG("withdrawn");
	}

	(void)k_mutex_unlock(&ctl_lock);

	return ret;
}

int pnp_drive_wait_quiet(k_timeout_t quiet, k_timeout_t limit)
{
	const k_timepoint_t end = sys_timepoint_calc(limit);
	k_timepoint_t quiet_end;
	k_timepoint_t next;
	uint32_t ends;
	int ret = -EINPROGRESS;

	(void)k_mutex_lock(&act_lock, K_FOREVER);

	ends = io_ends;
	quiet_end = sys_timepoint_calc(quiet);

	while (ret == -EINPROGRESS) {
		if (io_ends != ends) {
			/*
			 * A read or write call ended, or a sync or status call closed a write
			 * command: the quiet time starts again.
			 */
			ends = io_ends;
			quiet_end = sys_timepoint_calc(quiet);
		}

		if (!io_busy && !write_open && sys_timepoint_expired(quiet_end)) {
			ret = 0;
		} else if (sys_timepoint_expired(end)) {
			ret = -EAGAIN;
		} else {
			/*
			 * A call in progress wakes the wait as it ends, an open write command as
			 * the next sync or status call ends; otherwise the end of the quiet time
			 * does.
			 */
			next = end;
			if (!io_busy && !write_open && (sys_timepoint_cmp(quiet_end, end) < 0)) {
				next = quiet_end;
			}

			/* The loop tests the state and the time again, whatever woke it. */
			(void)k_condvar_wait(&act_cond, &act_lock, sys_timepoint_timeout(next));
		}
	}

	(void)k_mutex_unlock(&act_lock);

	return ret;
}

int pnp_drive_wait_seen(k_timeout_t limit)
{
	const k_timepoint_t end = sys_timepoint_calc(limit);
	int ret;

	(void)k_mutex_lock(&act_lock, K_FOREVER);

	while (!seen && !sys_timepoint_expired(end)) {
		/* The loop tests the state and the time again, whatever woke it. */
		(void)k_condvar_wait(&act_cond, &act_lock, sys_timepoint_timeout(end));
	}
	ret = seen ? 0 : -EAGAIN;

	(void)k_mutex_unlock(&act_lock);

	return ret;
}

bool pnp_drive_is_lent(void)
{
	bool ret;

	(void)k_mutex_lock(&act_lock, K_FOREVER);
	ret = lent;
	(void)k_mutex_unlock(&act_lock);

	return ret;
}

void pnp_drive_activity(struct pnp_drive_activity *out)
{
	CHECKIF(out == NULL) {
		return;
	}

	(void)k_mutex_lock(&act_lock, K_FOREVER);
	*out = activity;
	(void)k_mutex_unlock(&act_lock);
}

int pnp_drive_wait_activity(k_timeout_t timeout)
{
	const k_timepoint_t end = sys_timepoint_calc(timeout);
	uint32_t calls;
	int ret;

	(void)k_mutex_lock(&act_lock, K_FOREVER);

	calls = host_calls();
	while ((host_calls() == calls) && !sys_timepoint_expired(end)) {
		/* The loop tests the count and the time again, whatever woke it. */
		(void)k_condvar_wait(&act_cond, &act_lock, sys_timepoint_timeout(end));
	}
	ret = (host_calls() != calls) ? 0 : -EAGAIN;

	(void)k_mutex_unlock(&act_lock);

	return ret;
}
