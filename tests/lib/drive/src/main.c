/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The front disk against a disk of the test: 1 MiB of RAM registered as "SD", the card's disk.
 * The test disk counts the calls of each of its operations, records the order in which they end
 * and notes when one begins while another is in progress, when a release comes while the card's
 * owner token is free, and when an initialisation or a size query comes while the drive is lent.
 * On demand each operation fails: the initialisation, the status (it then reports the status that
 * the test sets), the read, the write and each control command, the sync and the release among
 * them; a control command that it does not know it always refuses. One chosen initialisation can
 * end otherwise than the others, and after a delay. After a failed initialisation the status
 * reports not initialised, as a card that is there does, or what the test sets: no medium, or an
 * error of the call. One read can be held until the test lets it go. The tests call the front
 * disk through disk_access_*(), as the mass-storage class does, from the test thread and from
 * threads of their own, and use the card library on the same disk for the cases of the card's
 * owner token.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>

#define DRIVE_NAME   CONFIG_PNP_DRIVE_NAME
#define DISK_NAME    "SD"
#define MOUNT_POINT  "/SD:"
#define FILE_PATH    MOUNT_POINT "/FILE.BIN"
#define NEW_PATH     MOUNT_POINT "/NEW.BIN"
#define SECTOR_SIZE  512U
#define SECTOR_COUNT 2048U
#define FILE_SIZE    1000U

/* The sector that the host's held read asks for. */
#define HELD_SECTOR 7U

/* A wait for the token that runs out, and the give that ends a longer one. */
#define TOKEN_WAIT_MS 100
#define TOKEN_GIVE_MS 50

/* How long a withdraw is seen to wait behind a lend that waits for the token. */
#define BLOCKED_MS 1000

/* The limit of each wait that a call of the test ends long before. */
#define LONG_MS 2000

/* A failed initialisation that lasts past the bound of a second try. */
#define PAST_BOUND_MS (CONFIG_PNP_CARD_INIT_RETRY_MS + 100)

/* A failed initialisation that ends short of that bound. */
#define BELOW_BOUND_MS (CONFIG_PNP_CARD_INIT_RETRY_MS - 100)

/* When the test lets a held read go, and how long a held read waits at most. */
#define HOLD_MS       100
#define HOLD_LIMIT_MS 5000

/* When the host's thread polls the medium, and the limit of a wait that no call ends. */
#define POLL_DELAY_MS 50
#define WAIT_LIMIT_MS 200

/* Steady reads of the host, one every STEP_MS, against a quiet time of QUIET_MS. */
#define STEP_MS        20
#define QUIET_MS       100
#define QUIET_LIMIT_MS 500

/* Lends and withdraws that each of two threads tries at once. */
#define ROUNDS 20

/* The threads of the tests, the host's among them; the test thread runs at -1, cooperative. */
#define HELPERS           2U
#define HELPER_STACK_SIZE 2048
#define HELPER_PRIORITY   K_PRIO_PREEMPT(1)

/* The operations of the test disk, each counted, logged and able to fail. */
enum disk_op {
	/* The init operation and CTRL_INIT. */
	OP_INIT,
	OP_STATUS,
	OP_READ,
	OP_WRITE,
	/* GET_SECTOR_COUNT, GET_SECTOR_SIZE and GET_ERASE_BLOCK_SZ. */
	OP_COUNT,
	OP_SIZE,
	OP_ERASE_BLOCK,
	/* CTRL_SYNC, and CTRL_DEINIT: the release. */
	OP_SYNC,
	OP_DEINIT,
	/* Any other control command. */
	OP_OTHER,
	OP_NUM,
};

#define OP_LOG_SIZE 16U

/* How the disk behaves, and what reached it. */
struct disk_state {
	/*
	 * What each operation returns instead of its result; for the status operation, the status
	 * that it reports.
	 */
	int fail[OP_NUM];
	/*
	 * The initialisation, counted from 1 since the counts were cleared, that returns
	 * init_at_err after init_at_delay_ms instead; 0 for none.
	 */
	uint32_t init_at;
	int init_at_err;
	int32_t init_at_delay_ms;
	/*
	 * The status after a failed initialisation, unless 0: no medium, or an error of the call.
	 * With 0 the status is not initialised, a card that is there.
	 */
	int failed_status;
	/* The latest initialisation failed. */
	bool init_failed;
	/* The next read waits until the test lets it go. */
	bool hold_read;
	bool initialised;
	uint32_t calls[OP_NUM];
	/* The first operations in the order in which they ended. */
	enum disk_op log[OP_LOG_SIZE];
	size_t log_len;
	/* An operation began while another was in progress. */
	bool overlap;
	/* A release came while the card's owner token was free. */
	bool released_unowned;
	/* An initialisation or a size query came while the drive was lent. */
	bool asked_while_lent;
};

static struct disk_state disk_state;
static atomic_t disk_active;
static uint8_t disk_image[SECTOR_COUNT * SECTOR_SIZE];
static uint8_t file_data[FILE_SIZE];

/* A held read says that it waits, and waits until the test lets it go. */
static K_SEM_DEFINE(read_held, 0, 1);
static K_SEM_DEFINE(read_release, 0, 1);

/* What the front disk did before and right after its registration, recorded by the setup. */
static struct {
	int lend;
	int withdraw;
	bool lent;
	int seen;
	uint32_t card_calls;
	int init;
	int init_again;
	/* Right after the registration. */
	int status;
	bool lent_after;
	uint16_t refcnt_after;
	int take_after;
	uint32_t card_calls_after;
} early;

static void op_begin(enum disk_op op)
{
	if (atomic_inc(&disk_active) != 0) {
		disk_state.overlap = true;
	}
	disk_state.calls[op]++;
}

static int op_end(enum disk_op op, int ret)
{
	if (disk_state.log_len < OP_LOG_SIZE) {
		disk_state.log[disk_state.log_len] = op;
		disk_state.log_len++;
	}
	(void)atomic_dec(&disk_active);

	return ret;
}

static bool in_disk(uint32_t sector, uint32_t count)
{
	return (sector < SECTOR_COUNT) && (count <= (SECTOR_COUNT - sector));
}

/*
 * Only a lend and the card library initialise the card or ask its sizes, both while the drive is
 * withdrawn: the front disk answers the host's size queries from the values that it kept.
 */
static void note_if_lent(void)
{
	if (pnp_drive_is_lent()) {
		disk_state.asked_while_lent = true;
	}
}

static int test_disk_init(struct disk_info *disk)
{
	int ret = disk_state.fail[OP_INIT];

	ARG_UNUSED(disk);

	op_begin(OP_INIT);
	note_if_lent();
	if (disk_state.calls[OP_INIT] == disk_state.init_at) {
		ret = disk_state.init_at_err;
		if (disk_state.init_at_delay_ms > 0) {
			(void)k_msleep(disk_state.init_at_delay_ms);
		}
	}
	disk_state.init_failed = (ret != 0);
	if (ret == 0) {
		disk_state.initialised = true;
	}

	return op_end(OP_INIT, ret);
}

static int test_disk_status(struct disk_info *disk)
{
	int status = disk_state.fail[OP_STATUS];

	ARG_UNUSED(disk);

	op_begin(OP_STATUS);
	if ((status == DISK_STATUS_OK) && disk_state.init_failed) {
		status = disk_state.failed_status;
	}
	if (status == DISK_STATUS_OK) {
		status = disk_state.initialised ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
	}

	return op_end(OP_STATUS, status);
}

static int test_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	int ret = disk_state.fail[OP_READ];

	ARG_UNUSED(disk);

	op_begin(OP_READ);
	if (disk_state.hold_read) {
		disk_state.hold_read = false;
		k_sem_give(&read_held);
		if (k_sem_take(&read_release, K_MSEC(HOLD_LIMIT_MS)) != 0) {
			ret = -ETIMEDOUT;
		}
	}
	if ((ret == 0) && !in_disk(sector, count)) {
		ret = -EIO;
	}
	if (ret == 0) {
		memcpy(buf, &disk_image[sector * SECTOR_SIZE], count * SECTOR_SIZE);
	}

	return op_end(OP_READ, ret);
}

static int test_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			   uint32_t count)
{
	int ret = disk_state.fail[OP_WRITE];

	ARG_UNUSED(disk);

	op_begin(OP_WRITE);
	if ((ret == 0) && !in_disk(sector, count)) {
		ret = -EIO;
	}
	if (ret == 0) {
		memcpy(&disk_image[sector * SECTOR_SIZE], buf, count * SECTOR_SIZE);
	}

	return op_end(OP_WRITE, ret);
}

/* A size query: on success it writes value to buf. */
static int query(enum disk_op op, void *buf, uint32_t value)
{
	int ret = disk_state.fail[op];

	op_begin(op);
	if (ret == 0) {
		*(uint32_t *)buf = value;
	}

	return op_end(op, ret);
}

/* The sync or the release. */
static int control(enum disk_op op)
{
	op_begin(op);
	if (op == OP_DEINIT) {
		/* As the SD disk does: not initialised after a release, whatever it returns. */
		disk_state.initialised = false;
		/* The card's owner ends its reference before it gives the token back. */
		if (pnp_card_take(K_NO_WAIT) == 0) {
			pnp_card_give();
			disk_state.released_unowned = true;
		}
	}

	return op_end(op, disk_state.fail[op]);
}

static int test_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	int ret;

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
		ret = test_disk_init(disk);
		break;
	case DISK_IOCTL_CTRL_DEINIT:
		ret = control(OP_DEINIT);
		break;
	case DISK_IOCTL_CTRL_SYNC:
		ret = control(OP_SYNC);
		break;
	case DISK_IOCTL_GET_SECTOR_COUNT:
		note_if_lent();
		ret = query(OP_COUNT, buf, SECTOR_COUNT);
		break;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		note_if_lent();
		ret = query(OP_SIZE, buf, SECTOR_SIZE);
		break;
	case DISK_IOCTL_GET_ERASE_BLOCK_SZ:
		ret = query(OP_ERASE_BLOCK, buf, 1U);
		break;
	default:
		/* Counted, so that a command that the front disk must not forward is seen. */
		op_begin(OP_OTHER);
		ret = op_end(OP_OTHER, -ENOTSUP);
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

/* Byte i of the disk image: a sequence that no FAT structure holds. */
static uint8_t pattern_byte(size_t i)
{
	return (uint8_t)((((uint32_t)i + 1U) * 2654435761U) >> 24);
}

/* All the calls that reached the test disk. */
static uint32_t card_calls(void)
{
	uint32_t sum = 0U;

	for (size_t i = 0U; i < OP_NUM; i++) {
		sum += disk_state.calls[i];
	}

	return sum;
}

/* Clears what reached the test disk, before the calls under test. */
static void reset_counts(void)
{
	memset(disk_state.calls, 0, sizeof(disk_state.calls));
	disk_state.log_len = 0U;
	disk_state.released_unowned = false;
}

/* Lends the drive and clears what the lend did at the test disk. */
static void lend(void)
{
	zassert_ok(pnp_drive_lend(K_NO_WAIT));
	reset_counts();
}

static void assert_token_free(void)
{
	zassert_ok(pnp_card_take(K_NO_WAIT), "the token is held");
	pnp_card_give();
}

static void assert_token_held(void)
{
	zassert_equal(pnp_card_take(K_NO_WAIT), -EBUSY, "the token is free");
}

/* What a lend that failed and every withdraw leave: the drive withdrawn and the card free. */
static void assert_card_free(void)
{
	zassert_false(pnp_drive_is_lent(), "the drive is lent");
	zassert_equal(test_disk.refcnt, 0U, "references: %u", (unsigned int)test_disk.refcnt);
	assert_token_free();
	zassert_false(disk_state.overlap, "two calls of the card overlapped");
	zassert_false(disk_state.released_unowned, "a release came while the token was free");
	zassert_false(disk_state.asked_while_lent,
		      "the card was initialised or asked its size while the drive was lent");
}

/* A poll of the medium as the class makes it: the status, then both sizes. No medium. */
static void assert_no_medium(void)
{
	uint32_t value = 0U;

	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_NOMEDIA);
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &value), -ENODEV);
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &value), -ENODEV);
	zassert_equal(value, 0U, "a refused query gave a size");
}

/* Formats the card's disk and writes FILE_PATH through the card library. */
static void prepare_volume(void)
{
	struct pnp_card_result res;

	zassert_ok(fs_mkfs(FS_FATFS, (uintptr_t)DISK_NAME ":", NULL, 0));
	/* fs_mkfs() powered the disk on and kept that reference. */
	zassert_ok(disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_equal(test_disk.refcnt, 0U);

	pnp_card_write(DISK_NAME, MOUNT_POINT, FILE_PATH, file_data, FILE_SIZE, PNP_CARD_REPLACE,
		       K_NO_WAIT, &res);
	zassert_equal(res.status, PNP_CARD_OK, "status %d, err %d", res.status, res.err);
	reset_counts();
}

/* The threads of the tests. */
static K_THREAD_STACK_ARRAY_DEFINE(helper_stacks, HELPERS, HELPER_STACK_SIZE);
static struct k_thread helpers[HELPERS];
static bool helper_running[HELPERS];

/* Starts entry in thread i. It runs once the test thread waits. */
static void helper_start(size_t i, k_thread_entry_t entry)
{
	(void)k_thread_create(&helpers[i], helper_stacks[i],
			      K_THREAD_STACK_SIZEOF(helper_stacks[i]), entry, NULL, NULL, NULL,
			      HELPER_PRIORITY, 0, K_NO_WAIT);
	helper_running[i] = true;
}

static void helper_join(size_t i)
{
	zassert_ok(k_thread_join(&helpers[i], K_MSEC(HOLD_LIMIT_MS)), "thread %zu did not end", i);
	helper_running[i] = false;
}

/* The host's side: what its calls returned. */
static uint8_t host_buf[SECTOR_SIZE];
static int host_err;
static int polled_status;

/* Ends the steady reads. */
static K_SEM_DEFINE(steady_stop, 0, 1);
static uint32_t steady_reads;
static int steady_err;

/* The lend and withdraw threads: their results. */
static int helper_err;
static int waiting_lend_err;
static uint32_t lends;
static uint32_t withdraws;
static int odd_err;

/* The host reads one sector. */
static void read_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	host_err = disk_access_read(DRIVE_NAME, host_buf, HELD_SECTOR, 1U);
}

/* The host polls the medium once, after a while, as the class does at TEST UNIT READY. */
static void poll_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_msleep(POLL_DELAY_MS);
	polled_status = disk_access_status(DRIVE_NAME);
}

/* The host reads a sector every STEP_MS until the test stops it. */
static void steady_entry(void *p1, void *p2, void *p3)
{
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	do {
		err = disk_access_read(DRIVE_NAME, host_buf, 0U, 1U);
		if (err != 0) {
			steady_err = err;
		}
		steady_reads++;
	} while (k_sem_take(&steady_stop, K_MSEC(STEP_MS)) != 0);
}

static void lend_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	helper_err = pnp_drive_lend(K_NO_WAIT);
}

static void withdraw_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	helper_err = pnp_drive_withdraw();
}

/* A lend that waits for the token as long as another owner holds it. */
static void waiting_lend_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	waiting_lend_err = pnp_drive_lend(K_FOREVER);
}

/* Lends again and again; a lend refuses only while the drive is lent. */
static void lend_rounds(void *p1, void *p2, void *p3)
{
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int i = 0; i < ROUNDS; i++) {
		err = pnp_drive_lend(K_MSEC(LONG_MS));
		if (err == 0) {
			lends++;
		} else if (err != -EALREADY) {
			odd_err = err;
		} else {
			/* Lent already: the other thread has not withdrawn it yet. */
		}
		k_msleep(1);
	}
}

/* Withdraws again and again; a withdraw refuses only while the drive is withdrawn. */
static void withdraw_rounds(void *p1, void *p2, void *p3)
{
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (int i = 0; i < ROUNDS; i++) {
		err = pnp_drive_withdraw();
		if (err == 0) {
			withdraws++;
		} else if (err != -EALREADY) {
			odd_err = err;
		} else {
			/* Withdrawn already: the other thread has not lent it yet. */
		}
		k_msleep(1);
	}
}

/* A quiet wait in a thread of its own: its result, and when it ended. */
static int quiet_err;
static int64_t quiet_end_ms;

static void quiet_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	quiet_err = pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(LONG_MS));
	quiet_end_ms = k_uptime_get();
}

/* What the withdraw had done when the test let the host's held read go. */
static bool lent_at_release;
static uint32_t syncs_at_release;

/* Lets the held read go, from the system work queue, while the test thread is in a withdraw. */
static void release_read(struct k_work *work)
{
	ARG_UNUSED(work);

	lent_at_release = pnp_drive_is_lent();
	syncs_at_release = disk_state.calls[OP_SYNC];
	k_sem_give(&read_release);
}

static K_WORK_DELAYABLE_DEFINE(release_work, release_read);

/*
 * A caller of the lend and the withdraw in a preemptible thread, as the drive requires: it lends,
 * then withdraws once the host's read waits in the card, which the system work queue lets go later.
 */
static void lend_withdraw_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	helper_err = pnp_drive_lend(K_NO_WAIT);
	if (helper_err != 0) {
		return;
	}

	if (k_sem_take(&read_held, K_MSEC(HOLD_LIMIT_MS)) != 0) {
		helper_err = -ETIMEDOUT;
		return;
	}

	(void)k_work_schedule(&release_work, K_MSEC(HOLD_MS));
	helper_err = pnp_drive_withdraw();
}

/* What the host found while the lend waited for the token. */
static bool lent_at_give;
static int status_at_give;
static int read_at_give;
static uint32_t card_calls_at_give;

/*
 * Gives the token back from the system work queue, while the test thread waits in a lend. First
 * the host polls the medium and reads, as it may while a lend waits.
 */
static void give_token(struct k_work *work)
{
	ARG_UNUSED(work);

	lent_at_give = pnp_drive_is_lent();
	status_at_give = disk_access_status(DRIVE_NAME);
	read_at_give = disk_access_read(DRIVE_NAME, host_buf, 0U, 1U);
	card_calls_at_give = card_calls();
	pnp_card_give();
}

static K_WORK_DELAYABLE_DEFINE(give_work, give_token);

static void *drive_suite_setup(void)
{
	for (size_t i = 0U; i < sizeof(file_data); i++) {
		file_data[i] = pattern_byte(i) ^ 0x5aU;
	}

	zassert_ok(disk_access_register(&test_disk));

	/*
	 * Before and right after the front disk is registered. Every case runs after
	 * drive_suite_before(), which withdraws the drive and clears the test disk's records, so
	 * test_init_registers_once() checks these values instead of the state at its start.
	 */
	early.lend = pnp_drive_lend(K_NO_WAIT);
	early.withdraw = pnp_drive_withdraw();
	early.lent = pnp_drive_is_lent();
	early.seen = pnp_drive_wait_seen(K_NO_WAIT);
	early.card_calls = card_calls();
	early.init = pnp_drive_init();
	early.init_again = pnp_drive_init();
	early.status = disk_access_status(DRIVE_NAME);
	early.lent_after = pnp_drive_is_lent();
	early.refcnt_after = test_disk.refcnt;
	early.take_after = pnp_card_take(K_NO_WAIT);
	if (early.take_after == 0) {
		pnp_card_give();
	}
	early.card_calls_after = card_calls();

	return NULL;
}

static void drive_suite_before(void *fixture)
{
	bool force = true;

	ARG_UNUSED(fixture);

	/*
	 * A test that stopped half-way leaves no thread, no pending work, no lend, no token held
	 * and no reference to the card: a held read is let go, the steady reads end, and the
	 * threads with them. Errors here concern that earlier test only.
	 */
	disk_state.hold_read = false;
	k_sem_give(&read_release);
	k_sem_give(&steady_stop);
	for (size_t i = 0U; i < HELPERS; i++) {
		if (helper_running[i] && (k_thread_join(&helpers[i], K_MSEC(HOLD_LIMIT_MS)) != 0)) {
			k_thread_abort(&helpers[i]);
		}
		helper_running[i] = false;
	}
	(void)k_work_cancel_delayable(&release_work);
	(void)k_work_cancel_delayable(&give_work);

	memset(disk_state.fail, 0, sizeof(disk_state.fail));
	(void)pnp_drive_withdraw();
	(void)pnp_card_take(K_NO_WAIT);
	pnp_card_give();
	if (test_disk.refcnt != 0U) {
		(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, &force);
	}

	k_sem_reset(&read_held);
	k_sem_reset(&read_release);
	k_sem_reset(&steady_stop);
	(void)atomic_clear(&disk_active);

	for (size_t i = 0U; i < sizeof(disk_image); i++) {
		disk_image[i] = pattern_byte(i);
	}
	memset(&disk_state, 0, sizeof(disk_state));
}

ZTEST_SUITE(drive, NULL, drive_suite_setup, drive_suite_before, NULL, NULL);

ZTEST(drive, test_init_registers_once)
{
	zassert_equal(early.lend, -EPERM, "lend: %d", early.lend);
	zassert_equal(early.withdraw, -EALREADY, "withdraw: %d", early.withdraw);
	zassert_false(early.lent);
	/* A drive that was never withdrawn has nothing for a host to see go. */
	zassert_ok(early.seen);
	zassert_equal(early.card_calls, 0U, "the card was called");
	zassert_ok(early.init);
	zassert_equal(early.init_again, -EALREADY, "second init: %d", early.init_again);

	/* Registered, it started withdrawn: no medium, no reference to the card, the token free. */
	zassert_equal(early.status, DISK_STATUS_NOMEDIA, "status: %d", early.status);
	zassert_false(early.lent_after, "the drive started lent");
	zassert_equal(early.refcnt_after, 0U, "references: %u", (unsigned int)early.refcnt_after);
	zassert_ok(early.take_after, "the token was held: %d", early.take_after);
	zassert_equal(early.card_calls_after, 0U, "the card was called");
}

ZTEST(drive, test_withdrawn_drive_has_no_medium)
{
	uint32_t cid[4] = {0U};
	uint32_t value = 0U;

	assert_no_medium();
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_ERASE_BLOCK_SZ, &value),
		      -ENODEV);
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_SYNC, NULL), -ENODEV);
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_CARD_CID, cid), -ENODEV);
	zassert_equal(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	zassert_equal(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	zassert_equal(value, 0U, "a refused query gave a value");

	/* A user that initialises and releases the front disk succeeds and changes nothing. */
	zassert_ok(disk_access_init(DRIVE_NAME));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_INIT, NULL));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	assert_no_medium();

	zassert_equal(card_calls(), 0U, "the card was called");
	assert_card_free();
}

ZTEST(drive, test_lend_takes_card_and_passes_data)
{
	static uint8_t buf[2U * SECTOR_SIZE];
	uint32_t cid[4] = {0U};
	uint32_t value = 0U;

	zassert_ok(pnp_drive_lend(K_NO_WAIT));

	/* One initialisation of the card, its one reference, and the token. */
	zassert_true(pnp_drive_is_lent());
	zassert_equal(disk_state.calls[OP_INIT], 1U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(disk_state.calls[OP_COUNT], 1U);
	zassert_equal(disk_state.calls[OP_SIZE], 1U);
	zassert_equal(test_disk.refcnt, 1U, "references: %u", (unsigned int)test_disk.refcnt);
	assert_token_held();

	/* The sizes are those kept at the lend: the queries do not reach the card. */
	reset_counts();
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &value));
	zassert_equal(value, SECTOR_COUNT);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &value));
	zassert_equal(value, SECTOR_SIZE);
	zassert_equal(card_calls(), 0U, "a size query reached the card");

	/* A control command that the front disk does not serve is refused at the front disk. */
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_CARD_CID, cid), -ENOTSUP);
	zassert_equal(card_calls(), 0U, "the command reached the card");

	/* The status, the erase block size and the sync go to the card. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_ERASE_BLOCK_SZ, &value));
	zassert_equal(value, 1U);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_SYNC, NULL));
	zassert_equal(disk_state.calls[OP_STATUS], 1U);
	zassert_equal(disk_state.calls[OP_ERASE_BLOCK], 1U);
	zassert_equal(disk_state.calls[OP_SYNC], 1U);

	/* The host reads the card's sectors as they are, and writes them where it says. */
	zassert_ok(disk_access_read(DRIVE_NAME, buf, 3U, 2U));
	zassert_mem_equal(buf, &disk_image[3U * SECTOR_SIZE], sizeof(buf));
	for (size_t i = 0U; i < sizeof(buf); i++) {
		buf[i] = (uint8_t)~pattern_byte(i);
	}
	zassert_ok(disk_access_write(DRIVE_NAME, buf, 10U, 2U));
	zassert_mem_equal(&disk_image[10U * SECTOR_SIZE], buf, sizeof(buf));
	zassert_equal(disk_state.calls[OP_READ], 1U);
	zassert_equal(disk_state.calls[OP_WRITE], 1U);

	/* The card's own errors reach the host as they are. */
	disk_state.fail[OP_READ] = -EIO;
	zassert_equal(disk_access_read(DRIVE_NAME, buf, 0U, 1U), -EIO);
	disk_state.fail[OP_WRITE] = -EIO;
	zassert_equal(disk_access_write(DRIVE_NAME, buf, 0U, 1U), -EIO);

	/* The front disk erases nothing: the class never asks it to. */
	zassert_equal(disk_access_erase(DRIVE_NAME, 0U, 1U, DISK_ACCESS_ERASE_PHYSICAL), -EINVAL);

	/* A second lend changes nothing. */
	reset_counts();
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -EALREADY);
	zassert_equal(card_calls(), 0U, "the second lend reached the card");
	zassert_equal(test_disk.refcnt, 1U);

	/* The withdraw syncs the card and releases it once. */
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(disk_state.calls[OP_SYNC], 1U);
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();

	/* A second withdraw changes nothing. */
	reset_counts();
	zassert_equal(pnp_drive_withdraw(), -EALREADY);
	zassert_equal(card_calls(), 0U, "the second withdraw reached the card");
}

ZTEST(drive, test_user_init_and_release_leave_lent_card)
{
	bool force = true;

	lend();

	/* A user that releases and initialises the lent front disk does not reach the card. */
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, &force));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_INIT, NULL));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_ok(disk_access_init(DRIVE_NAME));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	zassert_equal(card_calls(), 0U, "the card was called");

	/* The drive is still lent, with the card's one reference and the token. */
	zassert_true(pnp_drive_is_lent());
	zassert_equal(test_disk.refcnt, 1U, "references: %u", (unsigned int)test_disk.refcnt);
	assert_token_held();
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_lend_waits_for_token)
{
	int64_t start;
	int64_t waited;

	/* Another owner holds the card: the lend reports it and leaves the card alone. */
	zassert_ok(pnp_card_take(K_NO_WAIT));
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -EBUSY);
	start = k_uptime_get();
	zassert_equal(pnp_drive_lend(K_MSEC(TOKEN_WAIT_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= TOKEN_WAIT_MS);
	zassert_false(pnp_drive_is_lent());
	zassert_equal(card_calls(), 0U, "the lend reached the card");

	/* The other owner gives the card back during the wait: the lend goes on then. */
	zassert_equal(k_work_schedule(&give_work, K_MSEC(TOKEN_GIVE_MS)), 1);
	start = k_uptime_get();
	zassert_ok(pnp_drive_lend(K_MSEC(LONG_MS)));
	waited = k_uptime_delta(&start);
	zassert_true((waited >= TOKEN_GIVE_MS) && (waited < LONG_MS), "waited %lld ms", waited);
	zassert_true(pnp_drive_is_lent());
	assert_token_held();

	/* While the lend waited, the drive was withdrawn: the host's calls stayed off the card. */
	zassert_false(lent_at_give, "lent before the token was had");
	zassert_equal(status_at_give, DISK_STATUS_NOMEDIA, "status %d", status_at_give);
	zassert_equal(read_at_give, -ENODEV, "read: %d", read_at_give);
	zassert_equal(card_calls_at_give, 0U, "the host's calls reached the card");

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_failed_init_leaves_card_free)
{
	/* No card: the status reports no medium, and the lend tries once. */
	disk_state.fail[OP_INIT] = -ENODEV;
	disk_state.failed_status = DISK_STATUS_NOMEDIA;
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -ENODEV);
	assert_card_free();
	zassert_equal(disk_state.calls[OP_INIT], 1U);

	/* A card that is there and does not initialise, at either of the lend's two tries. */
	disk_state.fail[OP_INIT] = -EIO;
	disk_state.failed_status = 0;
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -EIO);
	assert_card_free();

	/* A card that did not initialise holds no reference: nothing was released. */
	zassert_equal(disk_state.calls[OP_INIT], 3U);
	zassert_equal(disk_state.calls[OP_DEINIT], 0U);
	assert_no_medium();
}

/*
 * A card that is there and fails its first initialisation at once, as after a command that
 * failed its check: the lend's second try initialises it, and the drive is lent.
 */
ZTEST(drive, test_lend_tries_failed_init_again)
{
	int64_t start;

	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	start = k_uptime_get();
	zassert_ok(pnp_drive_lend(K_NO_WAIT));
	TC_PRINT("a failed initialisation and a second try: the lend took %lld ms\n",
		 k_uptime_delta(&start));

	/* Two initialisations, the second's one reference, and the token. */
	zassert_true(pnp_drive_is_lent());
	zassert_equal(disk_state.calls[OP_INIT], 2U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(test_disk.refcnt, 1U, "references: %u", (unsigned int)test_disk.refcnt);
	assert_token_held();
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);

	zassert_ok(pnp_drive_withdraw());
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();
}

/* A card that is there and fails both tries: the lend reports the error of the last. */
ZTEST(drive, test_lend_fails_after_two_failed_inits)
{
	int64_t start;

	disk_state.fail[OP_INIT] = -ENOTSUP;
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	start = k_uptime_get();
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -ENOTSUP);
	TC_PRINT("two failed initialisations: the lend took %lld ms\n", k_uptime_delta(&start));

	zassert_equal(disk_state.calls[OP_INIT], 2U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(disk_state.calls[OP_DEINIT], 0U);
	assert_card_free();
	assert_no_medium();
}

/* A failed initialisation after which the card reports no medium: the lend tries once. */
ZTEST(drive, test_lend_without_medium_tries_once)
{
	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.failed_status = DISK_STATUS_NOMEDIA;
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -EIO);

	zassert_equal(disk_state.calls[OP_INIT], 1U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(disk_state.calls[OP_DEINIT], 0U);
	assert_card_free();
	assert_no_medium();
}

/* A failed initialisation after which the status call fails itself: the lend tries once. */
ZTEST(drive, test_lend_with_failing_status_tries_once)
{
	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.failed_status = -EIO;
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -EIO);

	zassert_equal(disk_state.calls[OP_INIT], 1U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(disk_state.calls[OP_DEINIT], 0U);
	assert_card_free();
	assert_no_medium();
}

/*
 * A card that is there and fails its initialisation shortly before the bound: the failure still
 * counts as quick, and the lend's second try initialises the card.
 */
ZTEST(drive, test_lend_tries_init_failed_below_bound_again)
{
	int64_t start;
	int64_t took;

	disk_state.init_at = 1U;
	disk_state.init_at_err = -EIO;
	disk_state.init_at_delay_ms = BELOW_BOUND_MS;
	start = k_uptime_get();
	zassert_ok(pnp_drive_lend(K_NO_WAIT));
	took = k_uptime_delta(&start);
	TC_PRINT("a failed initialisation after %d ms and a second try: the lend took %lld ms\n",
		 BELOW_BOUND_MS, took);

	zassert_true(pnp_drive_is_lent());
	zassert_equal(disk_state.calls[OP_INIT], 2U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	/* Kernel time against kernel time: the sleep of the initialisation is never shorter. */
	zassert_true(took >= BELOW_BOUND_MS, "the lend took %lld ms", took);
	assert_token_held();

	zassert_ok(pnp_drive_withdraw());
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();
}

/*
 * A card that is there and fails its initialisation only after the bound, as one that never
 * leaves its busy state does: the lend tries once, as a second try would double the wait.
 */
ZTEST(drive, test_lend_after_slow_failed_init_tries_once)
{
	int64_t start;
	int64_t took;

	/* A second try would succeed. */
	disk_state.init_at = 1U;
	disk_state.init_at_err = -ENOTSUP;
	disk_state.init_at_delay_ms = PAST_BOUND_MS;
	start = k_uptime_get();
	zassert_equal(pnp_drive_lend(K_NO_WAIT), -ENOTSUP);
	took = k_uptime_delta(&start);
	TC_PRINT("an initialisation that failed after %d ms: the lend took %lld ms\n",
		 PAST_BOUND_MS, took);

	zassert_equal(disk_state.calls[OP_INIT], 1U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_true(took >= PAST_BOUND_MS, "the lend took %lld ms", took);
	zassert_equal(disk_state.calls[OP_DEINIT], 0U);
	assert_card_free();
	assert_no_medium();
}

ZTEST(drive, test_card_not_ready_leaves_card_free)
{
	static const int statuses[] = {DISK_STATUS_NOMEDIA, DISK_STATUS_UNINIT};

	for (size_t i = 0U; i < ARRAY_SIZE(statuses); i++) {
		reset_counts();
		disk_state.fail[OP_STATUS] = statuses[i];
		zassert_equal(pnp_drive_lend(K_NO_WAIT), -ENODEV, "status %d", statuses[i]);

		/* The initialisation's reference ended with one release; no size was asked. */
		zassert_equal(disk_state.calls[OP_INIT], 1U);
		zassert_equal(disk_state.calls[OP_DEINIT], 1U);
		zassert_equal(disk_state.calls[OP_COUNT] + disk_state.calls[OP_SIZE], 0U);
		assert_card_free();
	}

	assert_no_medium();
}

ZTEST(drive, test_failed_size_query_leaves_card_free)
{
	static const enum disk_op queries[] = {OP_COUNT, OP_SIZE};

	for (size_t i = 0U; i < ARRAY_SIZE(queries); i++) {
		reset_counts();
		memset(disk_state.fail, 0, sizeof(disk_state.fail));
		disk_state.fail[queries[i]] = -EIO;
		zassert_equal(pnp_drive_lend(K_NO_WAIT), -EIO, "query %d", (int)queries[i]);

		/* The initialisation's reference ended with one release. */
		zassert_equal(disk_state.calls[OP_INIT], 1U);
		zassert_equal(disk_state.calls[OP_DEINIT], 1U);
		assert_card_free();
	}

	assert_no_medium();
}

ZTEST(drive, test_withdraw_waits_for_held_read)
{
	lend();
	disk_state.hold_read = true;
	helper_start(0U, read_entry);

	/* The host's read is in the card when the withdraw begins; the test lets it go later. */
	zassert_ok(k_sem_take(&read_held, K_MSEC(HOLD_LIMIT_MS)));
	zassert_equal(k_work_schedule(&release_work, K_MSEC(HOLD_MS)), 1);
	zassert_ok(pnp_drive_withdraw());

	/* While the read was in the card, the drive was lent and the card not synced. */
	zassert_true(lent_at_release, "withdrawn during the host's read");
	zassert_equal(syncs_at_release, 0U, "synced during the host's read");

	/* The read ended with its data; then the withdraw synced the card and released it. */
	helper_join(0U);
	zassert_ok(host_err);
	zassert_mem_equal(host_buf, &disk_image[HELD_SECTOR * SECTOR_SIZE], SECTOR_SIZE);
	zassert_equal(disk_state.log_len, 3U, "%zu operations", disk_state.log_len);
	zassert_equal(disk_state.log[0], OP_READ);
	zassert_equal(disk_state.log[1], OP_SYNC);
	zassert_equal(disk_state.log[2], OP_DEINIT);
	assert_card_free();

	/* The host's next read is refused. */
	zassert_equal(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
}

ZTEST(drive, test_withdraw_in_preemptible_thread_waits_for_cooperative_read)
{
	static uint8_t next_buf[SECTOR_SIZE];
	int first;
	int next;

	/*
	 * The product's relation: the class's thread, cooperative as the test thread, calls the
	 * disk, and a preemptible thread lends and withdraws.
	 */
	zassert_true(k_thread_priority_get(k_current_get()) < 0, "the test thread is preemptible");
	disk_state.hold_read = true;
	helper_start(0U, lend_withdraw_entry);
	zassert_true(WAIT_FOR(pnp_drive_is_lent(), LONG_MS * USEC_PER_MSEC, k_msleep(1)),
		     "the drive was not lent");
	reset_counts();

	/*
	 * The read waits in the card while the withdraw begins, and the withdraw waits for it.
	 * The next call follows without a yield, as the class's sync follows its last write: the
	 * withdraw took the drive as the read let it go, so the call finds it withdrawn.
	 */
	first = disk_access_read(DRIVE_NAME, host_buf, HELD_SECTOR, 1U);
	next = disk_access_read(DRIVE_NAME, next_buf, 0U, 1U);

	helper_join(0U);
	zassert_ok(helper_err, "lend or withdraw: %d", helper_err);
	zassert_ok(first, "read: %d", first);
	zassert_mem_equal(host_buf, &disk_image[HELD_SECTOR * SECTOR_SIZE], SECTOR_SIZE);
	zassert_equal(next, -ENODEV, "the next call: %d", next);

	/* While the read was in the card, the drive was lent and the card not synced. */
	zassert_true(lent_at_release, "withdrawn during the host's read");
	zassert_equal(syncs_at_release, 0U, "synced during the host's read");

	/* The card saw the read, then the withdraw's sync and release. */
	zassert_equal(disk_state.log_len, 3U, "%zu operations", disk_state.log_len);
	zassert_equal(disk_state.log[0], OP_READ);
	zassert_equal(disk_state.log[1], OP_SYNC);
	zassert_equal(disk_state.log[2], OP_DEINIT);
	assert_card_free();
}

ZTEST(drive, test_failed_sync_or_release_still_withdraws)
{
	/* A sync that fails: its error, and the card free all the same. */
	disk_state.fail[OP_SYNC] = -EIO;
	lend();
	zassert_equal(pnp_drive_withdraw(), -EIO);
	zassert_equal(disk_state.calls[OP_SYNC], 1U);
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();
	assert_no_medium();

	/*
	 * A release that fails: the disk layer reports no error of the driver for a forced
	 * release, and sets the count to 0 all the same.
	 */
	disk_state.fail[OP_SYNC] = 0;
	disk_state.fail[OP_DEINIT] = -EIO;
	lend();
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();

	/* Both: the sync's error comes first. */
	disk_state.fail[OP_SYNC] = -ETIMEDOUT;
	lend();
	zassert_equal(pnp_drive_withdraw(), -ETIMEDOUT);
	zassert_equal(disk_state.calls[OP_SYNC], 1U);
	zassert_equal(disk_state.calls[OP_DEINIT], 1U);
	assert_card_free();
	assert_no_medium();

	/* The next lend initialises the card afresh. */
	memset(disk_state.fail, 0, sizeof(disk_state.fail));
	reset_counts();
	zassert_ok(pnp_drive_lend(K_NO_WAIT));
	zassert_equal(disk_state.calls[OP_INIT], 1U);
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_lend_and_withdraw_from_two_threads)
{
	/* Lent in a thread of its own, withdrawn in the test's. */
	helper_start(1U, lend_entry);
	helper_join(1U);
	zassert_ok(helper_err);
	zassert_true(pnp_drive_is_lent());
	assert_token_held();
	zassert_ok(pnp_drive_withdraw());
	assert_card_free();

	/* Lent in the test's thread, withdrawn in another. */
	zassert_ok(pnp_drive_lend(K_NO_WAIT));
	helper_start(1U, withdraw_entry);
	helper_join(1U);
	zassert_ok(helper_err);
	assert_card_free();

	/* Two threads at once, round after round: each withdraw that succeeds ends one lend. */
	reset_counts();
	lends = 0U;
	withdraws = 0U;
	odd_err = 0;
	helper_start(0U, lend_rounds);
	helper_start(1U, withdraw_rounds);
	helper_join(0U);
	helper_join(1U);
	if (pnp_drive_is_lent()) {
		zassert_ok(pnp_drive_withdraw());
		withdraws++;
	}

	zassert_ok(odd_err, "error %d", odd_err);
	zassert_true(lends > 0U, "no lend succeeded");
	zassert_equal(lends, withdraws, "%u lends, %u withdraws", lends, withdraws);
	zassert_equal(disk_state.calls[OP_INIT], lends);
	zassert_equal(disk_state.calls[OP_DEINIT], withdraws);
	assert_card_free();
}

ZTEST(drive, test_withdraw_waits_for_lend_waiting_for_token)
{
	uint32_t calls_while_held;
	bool lent_while_held;
	int lend_join;
	int withdraw_join;

	/*
	 * Another owner holds the card: a lend in one thread waits for the token, and holds the
	 * drive while it waits.
	 */
	zassert_ok(pnp_card_take(K_NO_WAIT));
	helper_start(0U, waiting_lend_entry);
	k_msleep(TOKEN_GIVE_MS);

	/* A withdraw in another thread waits for that lend. */
	helper_start(1U, withdraw_entry);
	withdraw_join = k_thread_join(&helpers[1], K_MSEC(BLOCKED_MS));
	lend_join = k_thread_join(&helpers[0], K_NO_WAIT);
	calls_while_held = card_calls();
	lent_while_held = pnp_drive_is_lent();

	/* The token goes back before the checks: a failed check leaves no thread waiting for it. */
	pnp_card_give();

	zassert_equal(withdraw_join, -EAGAIN, "the withdraw ended during the lend's wait: %d",
		      withdraw_join);
	zassert_equal(lend_join, -EBUSY, "the lend ended without the token: %d", lend_join);
	zassert_equal(calls_while_held, 0U, "a call reached the card during the lend's wait");
	zassert_false(lent_while_held, "lent before the token was had");

	/* With the token the lend lends the card; then the withdraw withdraws it. */
	helper_join(0U);
	helper_join(1U);
	zassert_ok(waiting_lend_err, "lend: %d", waiting_lend_err);
	zassert_ok(helper_err, "withdraw: %d", helper_err);
	zassert_equal(disk_state.calls[OP_INIT], 1U, "initialisations: %u",
		      disk_state.calls[OP_INIT]);
	zassert_equal(disk_state.calls[OP_SYNC], 1U, "syncs: %u", disk_state.calls[OP_SYNC]);
	zassert_equal(disk_state.calls[OP_DEINIT], 1U, "releases: %u", disk_state.calls[OP_DEINIT]);
	assert_card_free();
}

ZTEST(drive, test_card_library_is_busy_while_lent)
{
	struct pnp_card_result res;
	const uint8_t *data = pnp_card_data();

	prepare_volume();
	lend();

	/* The host has the card: every call of the card library finds it busy and leaves it. */
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, &res);
	zassert_equal(res.status, PNP_CARD_BUSY, "read: status %d", res.status);
	pnp_card_write(DISK_NAME, MOUNT_POINT, NEW_PATH, file_data, FILE_SIZE, PNP_CARD_REPLACE,
		       K_NO_WAIT, &res);
	zassert_equal(res.status, PNP_CARD_BUSY, "write: status %d", res.status);
	pnp_card_remove(DISK_NAME, MOUNT_POINT, FILE_PATH, K_NO_WAIT, &res);
	zassert_equal(res.status, PNP_CARD_BUSY, "remove: status %d", res.status);
	zassert_equal(card_calls(), 0U, "the card library reached the card");
	zassert_equal(test_disk.refcnt, 1U);
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();

	/* After the withdraw the card library reads and writes the card. */
	pnp_card_read(DISK_NAME, MOUNT_POINT, FILE_PATH, &res);
	zassert_equal(res.status, PNP_CARD_OK, "read: status %d, err %d", res.status, res.err);
	zassert_equal(res.len, FILE_SIZE);
	zassert_mem_equal(data, file_data, FILE_SIZE);
	pnp_card_write(DISK_NAME, MOUNT_POINT, NEW_PATH, file_data, FILE_SIZE, PNP_CARD_REPLACE,
		       K_NO_WAIT, &res);
	zassert_equal(res.status, PNP_CARD_OK, "write: status %d, err %d", res.status, res.err);
	assert_card_free();
}

ZTEST(drive, test_wait_seen_ends_on_refused_status)
{
	int64_t start;
	int64_t waited;

	lend();
	zassert_ok(pnp_drive_withdraw());

	/* Refused reads, writes and control calls do not tell the host that the medium is gone. */
	zassert_equal(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	zassert_equal(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	zassert_equal(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_SYNC, NULL), -ENODEV);
	zassert_equal(pnp_drive_wait_seen(K_NO_WAIT), -EAGAIN);

	/* The host polls from its own thread: the wait ends then, long before its limit. */
	helper_start(0U, poll_entry);
	start = k_uptime_get();
	zassert_ok(pnp_drive_wait_seen(K_MSEC(LONG_MS)));
	waited = k_uptime_delta(&start);
	helper_join(0U);
	zassert_equal(polled_status, DISK_STATUS_NOMEDIA);
	zassert_true((waited >= POLL_DELAY_MS) && (waited < LONG_MS), "waited %lld ms", waited);

	/* It stays seen until the next withdraw. */
	zassert_ok(pnp_drive_wait_seen(K_NO_WAIT));
	lend();
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(pnp_drive_wait_seen(K_NO_WAIT), -EAGAIN);
	assert_card_free();
}

ZTEST(drive, test_wait_seen_ends_at_limit_without_status)
{
	int64_t start;

	lend();
	zassert_ok(pnp_drive_withdraw());

	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_seen(K_MSEC(WAIT_LIMIT_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= WAIT_LIMIT_MS);
	assert_card_free();
}

ZTEST(drive, test_wait_seen_ignores_answered_calls)
{
	uint32_t value = 0U;

	/* Withdrawn, then lent again before the host polled. */
	lend();
	zassert_ok(pnp_drive_withdraw());
	lend();

	/* Calls that the lent drive answers do not tell the host that the medium went. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &value));
	zassert_ok(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U));
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U));
	zassert_equal(pnp_drive_wait_seen(K_NO_WAIT), -EAGAIN);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_wait_quiet_ends_at_limit_under_steady_reads)
{
	int64_t start;
	int64_t waited;

	lend();

	/* As the class begins a command: a status call, which ends a write command left open. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	helper_start(0U, steady_entry);

	/* A read every STEP_MS: the host is never quiet for QUIET_MS. */
	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(QUIET_LIMIT_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= QUIET_LIMIT_MS);

	k_sem_give(&steady_stop);
	helper_join(0U);
	zassert_ok(steady_err);
	zassert_true(steady_reads > (QUIET_LIMIT_MS / QUIET_MS), "%u reads", steady_reads);

	/* With the host quiet, the wait ends after the quiet time. */
	start = k_uptime_get();
	zassert_ok(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(QUIET_LIMIT_MS)));
	waited = k_uptime_delta(&start);
	zassert_true((waited >= QUIET_MS) && (waited < QUIET_LIMIT_MS), "waited %lld ms", waited);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_wait_quiet_waits_for_read_in_progress)
{
	int64_t start;

	lend();

	/* As the class begins a command: a status call, which ends a write command left open. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	disk_state.hold_read = true;
	helper_start(0U, read_entry);
	zassert_ok(k_sem_take(&read_held, K_MSEC(HOLD_LIMIT_MS)));

	/* The read stays in the card for longer than the quiet time: the host is not quiet. */
	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(3 * QUIET_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= (3 * QUIET_MS));

	k_sem_give(&read_release);
	helper_join(0U);
	zassert_ok(host_err);

	/* Once it has ended, the wait ends after the quiet time. */
	zassert_ok(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(QUIET_LIMIT_MS)));

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_wait_quiet_waits_for_sync_of_write)
{
	int64_t synced_ms;
	int64_t start;
	uint32_t value;

	lend();

	/* A WRITE(10) of two buffers, as the class makes it: the status and the sizes first. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &value));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &value));
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U));

	/* Between the two buffers the host makes no call for longer than the quiet time. */
	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(3 * QUIET_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= (3 * QUIET_MS));

	/* After the second buffer too, the wait goes on past the quiet time until the sync. */
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 1U, 1U));
	helper_start(0U, quiet_entry);
	k_msleep(3 * QUIET_MS);
	zassert_equal(k_thread_join(&helpers[0], K_NO_WAIT), -EBUSY,
		      "the wait ended before the sync");

	synced_ms = k_uptime_get();
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_SYNC, NULL));
	helper_join(0U);
	zassert_ok(quiet_err, "wait: %d", quiet_err);
	zassert_true((quiet_end_ms >= synced_ms) && (quiet_end_ms < (synced_ms + LONG_MS)),
		     "the wait ended at %lld ms, the sync came at %lld ms", quiet_end_ms,
		     synced_ms);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_wait_quiet_ends_after_status_of_cut_write)
{
	int64_t start;
	int64_t waited;

	lend();

	/* The first buffer of a WRITE(10) whose host goes no further: no sync comes. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U));
	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(3 * QUIET_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= (3 * QUIET_MS));

	/* A withdraw cuts the command, and leaves it open until the host ends it. */
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(3 * QUIET_MS)), -EAGAIN);

	/* The host's next command begins with a status call: the wait ends after the quiet time. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_NOMEDIA);
	start = k_uptime_get();
	zassert_ok(pnp_drive_wait_quiet(K_MSEC(QUIET_MS), K_MSEC(QUIET_LIMIT_MS)));
	waited = k_uptime_delta(&start);
	zassert_true((waited >= QUIET_MS) && (waited < QUIET_LIMIT_MS), "waited %lld ms", waited);

	assert_card_free();
}

ZTEST(drive, test_wait_quiet_starts_again_at_close_of_write)
{
	int64_t status_ms;
	int64_t waited;

	lend();

	/* The first buffer of a WRITE(10) whose host goes no further: no sync comes. */
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U));

	/* Only the open command holds a wait of its own thread, long past its quiet time. */
	helper_start(0U, quiet_entry);
	k_msleep(3 * QUIET_MS);
	zassert_equal(k_thread_join(&helpers[0], K_NO_WAIT), -EBUSY,
		      "the wait ended before the status call");

	/*
	 * The host's next command begins with a status call, which closes the write command and
	 * starts the quiet time again: the wait ends one quiet time later, not at that call.
	 */
	status_ms = k_uptime_get();
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	helper_join(0U);
	zassert_ok(quiet_err, "wait: %d", quiet_err);
	waited = quiet_end_ms - status_ms;
	zassert_true((waited >= QUIET_MS) && (waited < QUIET_LIMIT_MS),
		     "the wait ended %lld ms after the status call", waited);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_activity_counts_calls)
{
	struct pnp_drive_activity before;
	struct pnp_drive_activity after;
	uint32_t value;
	int64_t start;

	/* Given NULL, the call returns at once; a write through NULL would fault here. */
	if (IS_ENABLED(CONFIG_RUNTIME_ERROR_CHECKS)) {
		pnp_drive_activity(NULL);
	}

	/* Withdrawn: a poll of the medium, a read and a write, all refused. */
	pnp_drive_activity(&before);
	start = k_uptime_get();
	assert_no_medium();
	zassert_equal(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	zassert_equal(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U), -ENODEV);
	pnp_drive_activity(&after);
	zassert_equal(after.refused - before.refused, 5U, "refused: %u", after.refused);
	zassert_equal(after.answered, before.answered, "answered: %u", after.answered);
	zassert_true((after.last_io_ms >= start) && (after.last_io_ms <= k_uptime_get()),
		     "last read or write at %lld ms", after.last_io_ms);

	/* A user's initialisation and release of the front disk are not calls of the host. */
	before = after;
	zassert_ok(disk_access_init(DRIVE_NAME));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_DEINIT, NULL));
	pnp_drive_activity(&after);
	zassert_equal(after.refused, before.refused);
	zassert_equal(after.answered, before.answered);

	/* Lent: a poll of the medium, a sync, a read and a write, all answered. */
	lend();
	pnp_drive_activity(&before);
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_OK);
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &value));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &value));
	zassert_ok(disk_access_ioctl(DRIVE_NAME, DISK_IOCTL_CTRL_SYNC, NULL));
	k_msleep(20);
	start = k_uptime_get();
	zassert_ok(disk_access_read(DRIVE_NAME, host_buf, 0U, 1U));
	zassert_ok(disk_access_write(DRIVE_NAME, host_buf, 0U, 1U));
	pnp_drive_activity(&after);
	zassert_equal(after.answered - before.answered, 6U, "answered: %u", after.answered);
	zassert_equal(after.refused, before.refused, "refused: %u", after.refused);
	zassert_true(after.last_io_ms >= start, "last read or write at %lld ms", after.last_io_ms);

	/* Lent, with a card that reports itself not ready: the status call is refused. */
	before = after;
	disk_state.fail[OP_STATUS] = DISK_STATUS_UNINIT;
	zassert_equal(disk_access_status(DRIVE_NAME), DISK_STATUS_NOMEDIA);
	pnp_drive_activity(&after);
	zassert_equal(after.refused - before.refused, 1U);
	zassert_equal(after.answered, before.answered);

	disk_state.fail[OP_STATUS] = DISK_STATUS_OK;
	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}

ZTEST(drive, test_wait_activity_ends_at_next_call)
{
	int64_t start;
	int64_t waited;

	/* No call of the host: the limit. */
	start = k_uptime_get();
	zassert_equal(pnp_drive_wait_activity(K_MSEC(WAIT_LIMIT_MS)), -EAGAIN);
	zassert_true(k_uptime_delta(&start) >= WAIT_LIMIT_MS);

	/* The host polls from its own thread and is refused: the wait ends then. */
	helper_start(0U, poll_entry);
	start = k_uptime_get();
	zassert_ok(pnp_drive_wait_activity(K_MSEC(LONG_MS)));
	waited = k_uptime_delta(&start);
	helper_join(0U);
	zassert_equal(polled_status, DISK_STATUS_NOMEDIA);
	zassert_true((waited >= POLL_DELAY_MS) && (waited < LONG_MS), "waited %lld ms", waited);

	/* Lent, the host's poll is answered: the wait ends then too. */
	lend();
	helper_start(0U, poll_entry);
	start = k_uptime_get();
	zassert_ok(pnp_drive_wait_activity(K_MSEC(LONG_MS)));
	waited = k_uptime_delta(&start);
	helper_join(0U);
	zassert_equal(polled_status, DISK_STATUS_OK);
	zassert_true((waited >= POLL_DELAY_MS) && (waited < LONG_MS), "waited %lld ms", waited);

	zassert_ok(pnp_drive_withdraw());
	assert_card_free();
}
