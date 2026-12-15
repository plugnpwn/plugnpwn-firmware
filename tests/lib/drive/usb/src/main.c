/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The front disk under the drive function, with the test as the USB host on
 * Zephyr's virtual controller pair. Below the front disk lies a disk of the
 * test: 16 KiB of RAM registered as the card's disk, which counts the calls of
 * its operations and holds one read or write, on demand, until the test lets it
 * go. The host sends the mass storage class its SCSI commands through the
 * Bulk-Only Transport of the device library's tests, and the cases lend and
 * withdraw the drive between the commands and during one, and remove and
 * present the set. The keyboard function forms the set without the drive and
 * the set of both. The last case checks that the device library counts the
 * host's commands and not the device's own calls of the card.
 *
 * The test thread runs cooperatively at the priority of the class's thread, so
 * the class runs only while a case waits, for a transfer of the host, a
 * semaphore or a sleep, or while the device stack yields: a removal yields
 * after each endpoint that it disables.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/disk.h>
#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/ztest.h>

#include <plugnpwn/card.h>
#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>
#include <plugnpwn/usb_keyboard.h>

#include "bot.h"
#include "host.h"

#define CARD_DISK    CONFIG_PNP_DRIVE_CARD
#define SECTOR_SIZE  512U
#define SECTOR_COUNT 32U

/* The commands of the cases: 16 sectors from sector 8, two buffers of the class. */
#define CMD_LBA     8U
#define CMD_SECTORS 16U
#define CMD_LEN     (CMD_SECTORS * SECTOR_SIZE)
#define CMD_OFFSET  (CMD_LBA * SECTOR_SIZE)
#define BUF_LEN     CONFIG_USBD_MSC_SCSI_BUFFER_SIZE

BUILD_ASSERT(CMD_LEN == (2U * BUF_LEN), "a command is not two buffers of the class");
BUILD_ASSERT((CMD_LBA + CMD_SECTORS) <= SECTOR_COUNT, "a command goes past the disk");

/* The write that a withdraw cuts: 24 sectors from sector 8, three buffers of the class. */
#define CUT_SECTORS 24U
#define CUT_LEN     (CUT_SECTORS * SECTOR_SIZE)

BUILD_ASSERT(CUT_LEN == (3U * BUF_LEN), "the cut write is not three buffers of the class");
BUILD_ASSERT((CMD_LBA + CUT_SECTORS) <= SECTOR_COUNT, "the cut write goes past the disk");

/* The drive alone in its set: interface 0, on bulk IN 0x81 and bulk OUT 0x01. */
#define DRIVE_EP_IN  0x81U
#define DRIVE_EP_OUT 0x01U

/* The set of both: the keyboard, then the drive. */
#define FN_BOTH (PNP_USB_FN_KEYBOARD | PNP_USB_FN_DRIVE)

/* The sense of a write that the disk refused: MEDIUM ERROR, WRITE ERROR. */
#define SENSE_MEDIUM_ERROR 0x03U
#define ASC_WRITE_ERROR    0x0CU

/* When the test lets a held call go, and how long a held call waits at most. */
#define HOLD_MS       100
#define HOLD_LIMIT_MS 5000

/* A sleep in which the class queues its transfer for the next command block wrapper. */
#define SETTLE_MS 10

/* A wait that ends long before this. */
#define LONG_MS 1000

/* A window in which the host would have seen the device go. */
#define GONE_MS 100

/* A test pair of pid.codes, for private, in-house testing only. */
#define TEST_VID 0x1209U
#define TEST_PID 0x0001U

/* A string of the identity, without the terminating NUL. */
#define STR_TEXT(array) {.chars = (array), .len = ARRAY_SIZE(array) - 1U}

static const uint16_t manufacturer[] = u"Test";
static const uint16_t product[] = u"Test drive";
static const uint16_t serial[] = u"D0001";

static const struct pnp_usb_identity identity = {
	.vid = TEST_VID,
	.pid = TEST_PID,
	.manufacturer = STR_TEXT(manufacturer),
	.product = STR_TEXT(product),
	.serial = STR_TEXT(serial),
};

static const struct pnp_usb_drive_texts texts = {
	.vendor = "Test",
	.product = "Front disk",
	.revision = "0001",
};

/* The operations of the test disk, each counted. */
enum disk_op {
	/* The init operation and CTRL_INIT. */
	OP_INIT,
	OP_STATUS,
	OP_READ,
	OP_WRITE,
	/* GET_SECTOR_COUNT and GET_SECTOR_SIZE. */
	OP_SIZE,
	OP_SYNC,
	/* CTRL_DEINIT: the release. */
	OP_DEINIT,
	/* Any other control command. */
	OP_OTHER,
	OP_NUM,
};

/* How the test disk behaves, and what reached it. */
static struct {
	uint32_t calls[OP_NUM];
	bool initialised;
	/* The next read waits until the test lets it go. */
	bool hold_read;
	/* The next write waits until the test lets it go. */
	bool hold_write;
	/* A read or a write waits now. */
	bool holding;
} disk_state;

static uint8_t disk_image[SECTOR_COUNT * SECTOR_SIZE];

/* A held call says that it waits, and waits until the test lets it go. */
static K_SEM_DEFINE(call_held, 0, 1);
static K_SEM_DEFINE(call_release, 0, 1);

/* The data stage of the host's commands. */
static uint8_t host_data[CUT_LEN];

/* The drive's one logical unit; its tag runs on from command to command. */
static struct bot_lun drive_lun = {
	.pipes = &host_pipes,
	.xfer_max = HOST_XFER_MAX,
	.ep_in = DRIVE_EP_IN,
	.ep_out = DRIVE_EP_OUT,
	.lun = 0U,
};

static bool in_disk(uint32_t sector, uint32_t count)
{
	return (sector < SECTOR_COUNT) && (count <= (SECTOR_COUNT - sector));
}

static int test_disk_init(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	disk_state.calls[OP_INIT]++;
	disk_state.initialised = true;

	return 0;
}

static int test_disk_status(struct disk_info *disk)
{
	ARG_UNUSED(disk);

	disk_state.calls[OP_STATUS]++;

	return disk_state.initialised ? DISK_STATUS_OK : DISK_STATUS_UNINIT;
}

/* Holds a read or a write until the test lets it go: 0, or -ETIMEDOUT at the limit. */
static int hold_call(void)
{
	int ret = 0;

	disk_state.holding = true;
	k_sem_give(&call_held);
	if (k_sem_take(&call_release, K_MSEC(HOLD_LIMIT_MS)) != 0) {
		ret = -ETIMEDOUT;
	}
	disk_state.holding = false;

	return ret;
}

static int test_disk_read(struct disk_info *disk, uint8_t *buf, uint32_t sector, uint32_t count)
{
	int ret = 0;

	ARG_UNUSED(disk);

	disk_state.calls[OP_READ]++;
	if (disk_state.hold_read) {
		disk_state.hold_read = false;
		ret = hold_call();
	}

	if ((ret == 0) && !in_disk(sector, count)) {
		ret = -EIO;
	}

	if (ret == 0) {
		memcpy(buf, &disk_image[sector * SECTOR_SIZE], count * SECTOR_SIZE);
	}

	return ret;
}

static int test_disk_write(struct disk_info *disk, const uint8_t *buf, uint32_t sector,
			   uint32_t count)
{
	int ret = 0;

	ARG_UNUSED(disk);

	disk_state.calls[OP_WRITE]++;
	if (disk_state.hold_write) {
		disk_state.hold_write = false;
		ret = hold_call();
	}

	if ((ret == 0) && !in_disk(sector, count)) {
		ret = -EIO;
	}

	if (ret == 0) {
		memcpy(&disk_image[sector * SECTOR_SIZE], buf, count * SECTOR_SIZE);
	}

	return ret;
}

static int test_disk_ioctl(struct disk_info *disk, uint8_t cmd, void *buf)
{
	int ret = 0;

	switch (cmd) {
	case DISK_IOCTL_CTRL_INIT:
		ret = test_disk_init(disk);
		break;
	case DISK_IOCTL_CTRL_DEINIT:
		disk_state.calls[OP_DEINIT]++;
		disk_state.initialised = false;
		break;
	case DISK_IOCTL_CTRL_SYNC:
		disk_state.calls[OP_SYNC]++;
		break;
	case DISK_IOCTL_GET_SECTOR_COUNT:
		disk_state.calls[OP_SIZE]++;
		*(uint32_t *)buf = SECTOR_COUNT;
		break;
	case DISK_IOCTL_GET_SECTOR_SIZE:
		disk_state.calls[OP_SIZE]++;
		*(uint32_t *)buf = SECTOR_SIZE;
		break;
	default:
		disk_state.calls[OP_OTHER]++;
		ret = -ENOTSUP;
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
	.name = CARD_DISK,
	.ops = &test_disk_ops,
};

/* Fills the disk with a sequence that starts at @p seed. */
static void disk_fill(uint8_t seed)
{
	for (size_t i = 0U; i < sizeof(disk_image); i++) {
		disk_image[i] = (uint8_t)(seed + (i * 7U));
	}
}

/* The calls of @p op that reached the test disk. */
static unsigned int calls(enum disk_op op)
{
	return disk_state.calls[op];
}

/* All the calls that reached the test disk. */
static unsigned int card_calls(void)
{
	unsigned int sum = 0U;

	for (size_t i = 0U; i < OP_NUM; i++) {
		sum += disk_state.calls[i];
	}

	return sum;
}

/* Clears what reached the test disk, before the calls under test. */
static void reset_counts(void)
{
	memset(disk_state.calls, 0, sizeof(disk_state.calls));
}

/* Lends the drive and clears what the lend did at the test disk. */
static void lend(void)
{
	zassert_ok(pnp_drive_lend(K_NO_WAIT), "the drive was not lent");
	reset_counts();
}

/* Presents the set @p functions; the host enumerates it and selects its configuration. */
static void set_up_functions(uint32_t functions)
{
	struct usb_device_descriptor desc;

	host_events_reset();
	zassert_ok(pnp_usb_device_present(functions, &identity, &texts));
	host_enumerate(&desc);
	zassert_equal(sys_le16_to_cpu(desc.idVendor), TEST_VID);
	zassert_equal(sys_le16_to_cpu(desc.idProduct), TEST_PID);
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
}

/* Presents the drive set. */
static void set_up(void)
{
	set_up_functions(PNP_USB_FN_DRIVE);
}

/* Removes the set; nothing of the host is queued, and the host sees the device go. */
static void set_down(void)
{
	zassert_false(host_busy(), "a transfer is queued before the removal");
	host_events_reset();
	zassert_ok(pnp_usb_device_remove(), "the set was not removed");
	zassert_ok(host_wait_removed(K_MSEC(LONG_MS)), "the host did not see the device go");
}

/* TEST UNIT READY, which has no data stage; returns bCSWStatus. */
static uint8_t test_unit_ready(void)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_test_unit_ready(cb);

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_NONE, NULL, 0U, &res),
		   "TEST UNIT READY: no valid status");
	zassert_equal(res.residue, 0U, "TEST UNIT READY: residue %u", (unsigned int)res.residue);

	return res.status;
}

/* REQUEST SENSE: the sense key, the additional sense code and its qualifier. */
static void check_sense(uint8_t key, uint8_t asc, uint8_t ascq)
{
	uint8_t sense[BOT_SENSE_LEN];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_request_sense(cb, BOT_SENSE_LEN);

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_IN, sense, BOT_SENSE_LEN, &res),
		   "REQUEST SENSE: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "REQUEST SENSE: status %u", res.status);
	zassert_equal(res.moved, BOT_SENSE_LEN, "REQUEST SENSE: %zu bytes", res.moved);
	zassert_equal(sense[BOT_SENSE_RESPONSE], BOT_SENSE_CURRENT, "sense response code 0x%02x",
		      sense[BOT_SENSE_RESPONSE]);
	zassert_equal(sense[BOT_SENSE_KEY] & BOT_SENSE_KEY_MASK, key, "sense key 0x%02x",
		      sense[BOT_SENSE_KEY]);
	zassert_equal(sense[BOT_SENSE_ASC], asc, "ASC 0x%02x", sense[BOT_SENSE_ASC]);
	zassert_equal(sense[BOT_SENSE_ASCQ], ascq, "ASCQ 0x%02x", sense[BOT_SENSE_ASCQ]);
}

/* READ (10) of the command's sectors into host_data: it passes and moves every byte. */
static void read_sectors(void)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read(cb, CMD_LBA, CMD_SECTORS);

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_IN, host_data, CMD_LEN, &res),
		   "READ (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ (10): status %u", res.status);
	zassert_equal(res.moved, CMD_LEN, "READ (10): %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "READ (10): residue %u", (unsigned int)res.residue);
}

/* WRITE (10) of host_data over the command's sectors: it passes and moves every byte. */
static void write_sectors(void)
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_write(cb, CMD_LBA, CMD_SECTORS);

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_OUT, host_data, CMD_LEN, &res),
		   "WRITE (10): no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "WRITE (10): status %u", res.status);
	zassert_equal(res.moved, CMD_LEN, "WRITE (10): %zu bytes", res.moved);
	zassert_equal(res.residue, 0U, "WRITE (10): residue %u", (unsigned int)res.residue);
}

/* A command without a data stage, the @p cb_len bytes of @p cb; returns bCSWStatus. */
static uint8_t command_without_data(const uint8_t *cb, size_t cb_len)
{
	struct bot_result res;

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_NONE, NULL, 0U, &res),
		   "command 0x%02x: no valid status", cb[0]);
	zassert_equal(res.residue, 0U, "command 0x%02x: residue %u", cb[0],
		      (unsigned int)res.residue);

	return res.status;
}

/*
 * READ FORMAT CAPACITIES into @p data: it passes and moves the header and one
 * descriptor. The block length that the class sends is not checked: the class
 * fills that field wrongly.
 */
static void read_format_capacities(uint8_t data[BOT_FORMAT_CAPACITIES_LEN])
{
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	const size_t cb_len = bot_cb_read_format_capacities(cb, BOT_FORMAT_CAPACITIES_LEN);

	zassert_ok(bot_command(&drive_lun, cb, cb_len, BOT_DIR_IN, data, BOT_FORMAT_CAPACITIES_LEN,
			       &res),
		   "READ FORMAT CAPACITIES: no valid status");
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ FORMAT CAPACITIES: status %u",
		      res.status);
	zassert_equal(res.moved, BOT_FORMAT_CAPACITIES_LEN, "READ FORMAT CAPACITIES: %zu bytes",
		      res.moved);
	zassert_equal(res.residue, 0U, "READ FORMAT CAPACITIES: residue %u",
		      (unsigned int)res.residue);
	/* One descriptor of eight bytes. */
	zassert_equal(data[BOT_FORMAT_LIST_LEN], 8U, "capacity list of %u bytes",
		      data[BOT_FORMAT_LIST_LEN]);
}

/*
 * A command with a data stage of @p length bytes that finds no medium: it
 * fails, the class halts the pipe of the data stage before a byte moves, and
 * the sense tells why.
 */
static void check_no_medium(const char *name, const uint8_t *cb, size_t cb_len, enum bot_dir dir,
			    uint32_t length)
{
	struct bot_result res;

	zassert_ok(bot_command(&drive_lun, cb, cb_len, dir, host_data, length, &res),
		   "%s: no valid status", name);
	zassert_equal(res.status, BOT_STATUS_FAILED, "%s: status %u", name, res.status);
	zassert_true(res.stalled, "%s: the data stage was not halted", name);
	zassert_equal(res.moved, 0U, "%s: %zu bytes", name, res.moved);
	zassert_equal(res.residue, length, "%s: residue %u", name, (unsigned int)res.residue);
	check_sense(BOT_SENSE_NOT_READY, BOT_ASC_NO_MEDIUM, 0x00U);
}

/* Whether the drive was still lent when the test let the held call go. */
static bool lent_at_release;

/* Lets the held call go, from the system work queue, while the test thread is in a withdraw. */
static void release_call(struct k_work *work)
{
	ARG_UNUSED(work);

	lent_at_release = pnp_drive_is_lent();
	k_sem_give(&call_release);
}

static K_WORK_DELAYABLE_DEFINE(release_work, release_call);

ZTEST(drive_usb, test_01_read_write)
{
	uint8_t capacity[BOT_CAPACITY_LEN];
	struct bot_result res;
	uint8_t cb[BOT_CB_MAX];
	size_t cb_len;

	disk_fill(0x11U);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/* The capacity is the card's: the last block's address and the block length. */
	cb_len = bot_cb_read_capacity(cb);
	zassert_ok(
		bot_command(&drive_lun, cb, cb_len, BOT_DIR_IN, capacity, sizeof(capacity), &res));
	zassert_equal(res.status, BOT_STATUS_PASSED, "READ CAPACITY (10): status %u", res.status);
	zassert_equal(sys_get_be32(&capacity[0]), SECTOR_COUNT - 1U);
	zassert_equal(sys_get_be32(&capacity[4]), SECTOR_SIZE);

	/* One disk call per buffer of the class, after the status of the medium. */
	reset_counts();
	read_sectors();
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], CMD_LEN);
	zassert_equal(calls(OP_STATUS), 1U, "%u status calls", calls(OP_STATUS));
	zassert_equal(calls(OP_READ), 2U, "%u reads", calls(OP_READ));

	/* And one sync after the last write of the command. */
	for (size_t i = 0U; i < CMD_LEN; i++) {
		host_data[i] = (uint8_t)~disk_image[CMD_OFFSET + i];
	}

	reset_counts();
	write_sectors();
	zassert_mem_equal(&disk_image[CMD_OFFSET], host_data, CMD_LEN);
	zassert_equal(calls(OP_WRITE), 2U, "%u writes", calls(OP_WRITE));
	zassert_equal(calls(OP_SYNC), 1U, "%u syncs", calls(OP_SYNC));

	/* What the host wrote, it reads back. */
	memset(host_data, 0, sizeof(host_data));
	read_sectors();
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], CMD_LEN);

	zassert_ok(pnp_drive_withdraw());
	set_down();
}

ZTEST(drive_usb, test_02_withdraw_between_commands)
{
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/* Until the host polls, it has not seen the medium go. */
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(pnp_drive_wait_seen(K_NO_WAIT), -EAGAIN, "seen before the host polled");
	reset_counts();

	/* The host finds no medium, and the drive sees that it did. */
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready while withdrawn");
	check_sense(BOT_SENSE_NOT_READY, BOT_ASC_NO_MEDIUM, 0x00U);
	zassert_ok(pnp_drive_wait_seen(K_NO_WAIT), "the host's poll was not seen");

	/* Nothing of the host reached the card. */
	zassert_equal(card_calls(), 0U, "the card was called while withdrawn");

	set_down();
}

ZTEST(drive_usb, test_03_withdraw_during_read)
{
	struct bot_result res = {0};
	uint8_t cb[BOT_CB_MAX];
	uint32_t stalls;
	size_t cb_len;

	disk_fill(0x22U);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");
	reset_counts();

	/* The command's first disk call waits in the test disk. */
	disk_state.hold_read = true;
	cb_len = bot_cb_read(cb, CMD_LBA, CMD_SECTORS);
	zassert_ok(bot_send_cbw(&drive_lun, cb, cb_len, BOT_DIR_IN, CMD_LEN));
	zassert_ok(k_sem_take(&call_held, K_MSEC(LONG_MS)), "the class did not read the card");

	/* The class is in a call of the card: the set is not removed. */
	zassert_equal(pnp_usb_device_remove(), -EBUSY, "removed during a call of the card");

	/* The withdraw waits for that call, which the system work queue lets go. */
	lent_at_release = false;
	zassert_equal(k_work_schedule(&release_work, K_MSEC(HOLD_MS)), 1);
	zassert_ok(pnp_drive_withdraw());
	zassert_true(lent_at_release, "the withdraw did not wait for the call of the card");

	/* The host reads what the class has of the command, then its status. */
	zassert_ok(bot_data_in(&drive_lun, host_data, CMD_LEN, &res.moved));
	stalls = host_stalls();
	zassert_ok(bot_receive_csw(&drive_lun, &res), "READ (10): no valid status");
	res.stalled = host_stalls() != stalls;
	TC_PRINT("withdrawn during READ (10): %zu of %u bytes, status %u, residue %u, %s\n",
		 res.moved, CMD_LEN, res.status, (unsigned int)res.residue,
		 res.stalled ? "stall before the status" : "no stall");

	/*
	 * The data of the held call, then a short end: the second buffer's read
	 * found the drive withdrawn. The command passes with the rest as its
	 * residue, and the pipe is halted before the status.
	 */
	zassert_equal(res.moved, BUF_LEN, "%zu bytes", res.moved);
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], BUF_LEN);
	zassert_equal(res.status, BOT_STATUS_PASSED, "status %u", res.status);
	zassert_equal(res.residue, CMD_LEN - BUF_LEN, "residue %u", (unsigned int)res.residue);
	zassert_true(res.stalled, "the pipe was not halted before the status");

	/* Without sense data. */
	check_sense(0x00U, 0x00U, 0x00U);

	/* The card saw the held read, then only the withdraw's sync and release. */
	zassert_equal(calls(OP_READ), 1U, "%u reads", calls(OP_READ));
	zassert_equal(calls(OP_WRITE), 0U, "%u writes", calls(OP_WRITE));
	zassert_equal(calls(OP_SYNC), 1U, "%u syncs", calls(OP_SYNC));
	zassert_equal(calls(OP_DEINIT), 1U, "%u releases", calls(OP_DEINIT));

	set_down();
}

ZTEST(drive_usb, test_04_lend_again)
{
	disk_fill(0x33U);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/* Withdrawn, the host sees the medium go. */
	zassert_ok(pnp_drive_withdraw());
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready while withdrawn");
	zassert_ok(pnp_drive_wait_seen(K_NO_WAIT), "the host's poll was not seen");

	/* The card changes while the drive has it not. */
	disk_fill(0x44U);

	/* Lent again, the medium is back, with what the card holds now. */
	lend();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready, lent again");
	read_sectors();
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], CMD_LEN);

	zassert_ok(pnp_drive_withdraw());
	set_down();
}

ZTEST(drive_usb, test_05_remove_and_present_at_once)
{
	struct usb_device_descriptor desc;

	zassert_equal(k_thread_priority_get(k_current_get()), CONFIG_SYSTEM_WORKQUEUE_PRIORITY,
		      "the ztest thread runs at priority %d",
		      k_thread_priority_get(k_current_get()));

	disk_fill(0x55U);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/* Once its status has gone, the class queues its transfer for the next CBW. */
	k_msleep(SETTLE_MS);
	zassert_ok(pnp_drive_withdraw());
	reset_counts();

	/*
	 * The removal cancels that transfer on the bulk OUT endpoint, and the
	 * class's thread takes it back while the removal goes on to the bulk IN
	 * endpoint, whose disable yields. So the presentation that comes at once
	 * after the removal finds the class idle. A transfer still on its way to
	 * the class when the removal returns, one on the bulk IN endpoint, is
	 * covered by the device library's tests.
	 */
	host_events_reset();
	zassert_ok(pnp_usb_device_remove());
	zassert_ok(pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity, &texts));
	zassert_ok(host_wait_removed(K_MSEC(LONG_MS)), "the host did not see the set go");

	/* The new set enumerates, and nothing reached the card meanwhile. */
	host_enumerate(&desc);
	zassert_true(pnp_usb_device_configured(), "not configured after Set Configuration");
	zassert_equal(card_calls(), 0U, "the card was called while withdrawn");

	/* Lent again, the drive answers and reads. */
	lend();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready, lent again");
	read_sectors();
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], CMD_LEN);

	zassert_ok(pnp_drive_withdraw());
	set_down();
}

ZTEST(drive_usb, test_06_remove_refused_while_lent)
{
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/* While the drive is lent, the set stays presented and the drive answers. */
	host_events_reset();
	zassert_equal(pnp_usb_device_remove(), -EBUSY);
	zassert_equal(pnp_usb_device_functions(), PNP_USB_FN_DRIVE);
	zassert_true(pnp_usb_device_configured(), "not configured after the refusal");
	zassert_true(pnp_drive_is_lent(), "the refusal withdrew the drive");
	zassert_equal(host_wait_removed(K_MSEC(GONE_MS)), -EAGAIN, "the device left the bus");
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready after the refusal");

	/* Withdrawn, the set is removed. */
	zassert_ok(pnp_drive_withdraw());
	set_down();
	zassert_equal(pnp_usb_device_remove(), -EALREADY);
}

ZTEST(drive_usb, test_07_refusal_only_with_the_drive)
{
	lend();

	/* A set without the drive is removed while the front disk is lent. */
	set_up_functions(PNP_USB_FN_KEYBOARD);
	set_down();
	zassert_true(pnp_drive_is_lent(), "the removal withdrew the drive");

	/* The set of both holds the drive: it stays presented. */
	set_up_functions(FN_BOTH);
	host_events_reset();
	zassert_equal(pnp_usb_device_remove(), -EBUSY);
	zassert_equal(pnp_usb_device_functions(), FN_BOTH);
	zassert_equal(host_wait_removed(K_MSEC(GONE_MS)), -EAGAIN, "the device left the bus");

	/* Withdrawn, it is removed. */
	zassert_ok(pnp_drive_withdraw());
	set_down();
}

ZTEST(drive_usb, test_08_withdraw_during_write)
{
	struct bot_result res = {0};
	uint8_t cb[BOT_CB_MAX];
	uint32_t stalls;
	size_t first;
	size_t rest;
	size_t cb_len;
	int err;

	disk_fill(0x88U);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");
	reset_counts();

	/* The new data: the complement of what the command's sectors hold. */
	for (size_t i = 0U; i < CUT_LEN; i++) {
		host_data[i] = (uint8_t)~disk_image[CMD_OFFSET + i];
	}

	/* A write of three buffers; the disk call of its first buffer waits in the test disk. */
	disk_state.hold_write = true;
	cb_len = bot_cb_write(cb, CMD_LBA, CUT_SECTORS);
	zassert_ok(bot_send_cbw(&drive_lun, cb, cb_len, BOT_DIR_OUT, CUT_LEN));
	zassert_ok(bot_data_out(&drive_lun, host_data, BUF_LEN, &first));
	zassert_ok(k_sem_take(&call_held, K_MSEC(LONG_MS)), "the class did not write the card");

	/* The class is in a call of the card: the set is not removed. */
	zassert_equal(pnp_usb_device_remove(), -EBUSY, "removed during a call of the card");

	/* The withdraw waits for that call, which the system work queue lets go. */
	lent_at_release = false;
	zassert_equal(k_work_schedule(&release_work, K_MSEC(HOLD_MS)), 1);
	zassert_ok(pnp_drive_withdraw());
	zassert_true(lent_at_release, "the withdraw did not wait for the call of the card");

	/*
	 * The host sends the rest of the data. A halt of the bulk OUT pipe ends the
	 * data stage: the host clears it, as the transport prescribes, and reads the
	 * command's status.
	 */
	stalls = host_stalls();
	err = bot_data_out(&drive_lun, &host_data[BUF_LEN], CUT_LEN - BUF_LEN, &rest);
	res.moved = first + rest;
	res.stalled = err == -EPIPE;
	if (res.stalled) {
		zassert_ok(drive_lun.pipes->clear_halt(drive_lun.ep_out));
	}
	zassert_ok(bot_receive_csw(&drive_lun, &res), "WRITE (10): no valid status");
	TC_PRINT("withdrawn during WRITE (10): %zu of %u bytes, status %u, residue %u, %s\n",
		 res.moved, CUT_LEN, res.status, (unsigned int)res.residue,
		 res.stalled ? "bulk OUT halted" : "no halt");

	/*
	 * The second buffer's write found the drive withdrawn: the front disk
	 * refused it, and the sync that the class makes after a failed write as
	 * well. The class takes no more data: it halts the bulk OUT pipe before the
	 * third buffer, and the command fails with the second and the third as its
	 * residue.
	 */
	zassert_true((err == 0) || res.stalled, "data stage: %d", err);
	zassert_equal(res.moved, 2U * BUF_LEN, "%zu bytes", res.moved);
	zassert_equal(res.status, BOT_STATUS_FAILED, "status %u", res.status);
	zassert_equal(res.residue, CUT_LEN - BUF_LEN, "residue %u", (unsigned int)res.residue);
	zassert_true(res.stalled, "the bulk OUT pipe was not halted");
	zassert_equal(host_stalls() - stalls, 1U, "%u stalls", host_stalls() - stalls);

	/* With the sense of a failed write. */
	check_sense(SENSE_MEDIUM_ERROR, ASC_WRITE_ERROR, 0x00U);

	/* The card saw the held write, then only the withdraw's sync and release. */
	zassert_equal(calls(OP_WRITE), 1U, "%u writes", calls(OP_WRITE));
	zassert_equal(calls(OP_READ), 0U, "%u reads", calls(OP_READ));
	zassert_equal(calls(OP_SYNC), 1U, "%u syncs", calls(OP_SYNC));
	zassert_equal(calls(OP_DEINIT), 1U, "%u releases", calls(OP_DEINIT));

	/*
	 * The first buffer stays written, and the second, which the front disk refused, left
	 * its sectors as they were. The third never left the host.
	 */
	zassert_mem_equal(&disk_image[CMD_OFFSET], host_data, BUF_LEN);
	for (size_t i = BUF_LEN; i < CMD_LEN; i++) {
		/* The old data is the complement of the new. */
		host_data[i] = (uint8_t)~host_data[i];
	}
	zassert_mem_equal(&disk_image[CMD_OFFSET + BUF_LEN], &host_data[BUF_LEN],
			  CMD_LEN - BUF_LEN);

	set_down();
}

ZTEST(drive_usb, test_09_withdrawn_answers)
{
	uint8_t data[BOT_FORMAT_CAPACITIES_LEN];
	uint8_t cb[BOT_CB_MAX];
	size_t cb_len;

	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");
	zassert_ok(pnp_drive_withdraw());
	reset_counts();

	/* The commands that need the medium fail with "no medium". */
	cb_len = bot_cb_read_capacity(cb);
	check_no_medium("READ CAPACITY (10)", cb, cb_len, BOT_DIR_IN, BOT_CAPACITY_LEN);
	cb_len = bot_cb_read(cb, CMD_LBA, CMD_SECTORS);
	check_no_medium("READ (10)", cb, cb_len, BOT_DIR_IN, CMD_LEN);
	cb_len = bot_cb_write(cb, CMD_LBA, CMD_SECTORS);
	check_no_medium("WRITE (10)", cb, cb_len, BOT_DIR_OUT, CMD_LEN);

	/* READ FORMAT CAPACITIES passes, with a descriptor of no medium. */
	read_format_capacities(data);
	zassert_equal(sys_get_be32(&data[BOT_FORMAT_BLOCKS]), UINT32_MAX, "%u blocks",
		      sys_get_be32(&data[BOT_FORMAT_BLOCKS]));
	zassert_equal(data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK, BOT_FORMAT_NO_MEDIUM,
		      "descriptor type %u", data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK);

	/* Nothing of the host reached the card. */
	zassert_equal(card_calls(), 0U, "the card was called while withdrawn");

	set_down();
}

ZTEST(drive_usb, test_10_host_ejects)
{
	uint8_t data[BOT_FORMAT_CAPACITIES_LEN];
	struct pnp_drive_activity before;
	struct pnp_drive_activity after;
	uint8_t cb[BOT_CB_MAX];
	size_t cb_len;

	disk_fill(0xAAU);
	lend();
	set_up();
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready while lent");

	/*
	 * The host allows the removal and ejects the medium. From then on the class
	 * answers TEST UNIT READY with "no medium" itself: none of it reaches the
	 * front disk.
	 */
	pnp_drive_activity(&before);
	cb_len = bot_cb_prevent_allow(cb, false);
	zassert_equal(command_without_data(cb, cb_len), BOT_STATUS_PASSED,
		      "the removal was not allowed");
	cb_len = bot_cb_start_stop_unit(cb, false);
	zassert_equal(command_without_data(cb, cb_len), BOT_STATUS_PASSED, "the eject failed");
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready after the eject");
	check_sense(BOT_SENSE_NOT_READY, BOT_ASC_NO_MEDIUM, 0x00U);
	pnp_drive_activity(&after);
	zassert_equal(after.answered + after.refused, before.answered + before.refused,
		      "the front disk saw a call");

	/* Withdrawn, the host's polls still do not reach it: it has not seen the medium go. */
	zassert_ok(pnp_drive_withdraw());
	reset_counts();
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready while withdrawn");
	zassert_equal(pnp_drive_wait_seen(K_NO_WAIT), -EAGAIN, "seen without a status call");

	/* Only READ FORMAT CAPACITIES reaches it, through the status call, which it refuses. */
	read_format_capacities(data);
	zassert_equal(data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK, BOT_FORMAT_NO_MEDIUM,
		      "descriptor type %u", data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK);
	zassert_ok(pnp_drive_wait_seen(K_NO_WAIT), "the refused status call was not seen");
	zassert_equal(card_calls(), 0U, "the card was called while withdrawn");

	/* Lent again, the class answers "no medium" itself until the host loads the medium. */
	lend();
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready before the host loaded it");
	zassert_equal(card_calls(), 0U, "the poll reached the card");
	read_format_capacities(data);
	zassert_equal(sys_get_be32(&data[BOT_FORMAT_BLOCKS]), SECTOR_COUNT, "%u blocks",
		      sys_get_be32(&data[BOT_FORMAT_BLOCKS]));
	zassert_equal(data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK, BOT_FORMAT_FORMATTED,
		      "descriptor type %u", data[BOT_FORMAT_TYPE] & BOT_FORMAT_TYPE_MASK);

	/* The host loads the medium: it is back, with what the card holds. */
	cb_len = bot_cb_start_stop_unit(cb, true);
	zassert_equal(command_without_data(cb, cb_len), BOT_STATUS_PASSED, "the load failed");
	zassert_equal(test_unit_ready(), BOT_STATUS_PASSED, "not ready after the load");
	read_sectors();
	zassert_mem_equal(host_data, &disk_image[CMD_OFFSET], CMD_LEN);

	zassert_ok(pnp_drive_withdraw());
	set_down();
}

ZTEST(drive_usb, test_11_storage_counts_only_the_host)
{
	struct pnp_usb_device_storage_stats before;
	struct pnp_usb_device_storage_stats after;
	int err_deinit;
	int err_write;
	int err_init;
	int err_read;

	disk_fill(0x3CU);
	lend();
	set_up();

	/* The host's READ (10) and WRITE (10) reach the card through the class, and count. */
	pnp_usb_device_storage_stats(&before);
	read_sectors();
	write_sectors();
	pnp_usb_device_storage_stats(&after);
	zassert_equal(after.commands - before.commands, 2U, "%u command blocks",
		      (unsigned int)(after.commands - before.commands));
	zassert_equal(after.read_writes - before.read_writes, 2U, "%u reads and writes",
		      (unsigned int)(after.read_writes - before.read_writes));

	/*
	 * The device's own calls reach the card, through the front disk while it
	 * is lent and with the card's token once the drive is withdrawn, but not
	 * through the class: none of them counts. The sector goes through
	 * host_data, as the test's stack is small.
	 */
	before = after;
	reset_counts();
	zassert_ok(disk_access_read(CONFIG_PNP_DRIVE_NAME, host_data, CMD_LBA, 1U));
	zassert_ok(disk_access_write(CONFIG_PNP_DRIVE_NAME, host_data, CMD_LBA, 1U));
	zassert_ok(pnp_drive_withdraw());
	zassert_ok(pnp_card_take(K_NO_WAIT), "the card's token is held after the withdraw");
	err_init = disk_access_init(CARD_DISK);
	err_read = disk_access_read(CARD_DISK, host_data, CMD_LBA, 1U);
	err_write = disk_access_write(CARD_DISK, host_data, CMD_LBA, 1U);
	err_deinit = disk_access_ioctl(CARD_DISK, DISK_IOCTL_CTRL_DEINIT, NULL);
	pnp_card_give();
	zassert_ok(err_init, "the card did not initialise: %d", err_init);
	zassert_ok(err_read, "the card's read failed: %d", err_read);
	zassert_ok(err_write, "the card's write failed: %d", err_write);
	zassert_ok(err_deinit, "the card's reference did not end: %d", err_deinit);
	zassert_equal(calls(OP_READ), 2U, "%u reads of the card", calls(OP_READ));
	zassert_equal(calls(OP_WRITE), 2U, "%u writes of the card", calls(OP_WRITE));
	pnp_usb_device_storage_stats(&after);
	zassert_equal(after.commands, before.commands, "the device's calls counted");
	zassert_equal(after.read_writes, before.read_writes, "the device's calls counted");
	zassert_equal(after.last_ms, before.last_ms, "the device's calls moved the uptime");

	/* Withdrawn, the host's TEST UNIT READY still counts, as a command without data. */
	zassert_equal(test_unit_ready(), BOT_STATUS_FAILED, "ready while withdrawn");
	pnp_usb_device_storage_stats(&after);
	zassert_equal(after.commands - before.commands, 1U, "%u command blocks",
		      (unsigned int)(after.commands - before.commands));
	zassert_equal(after.read_writes, before.read_writes, "a read or write counted");

	set_down();
}

/* The host controller is on before any connect: before uhc_init() it drops the connect event. */
static void *drive_usb_setup(void)
{
	/* The drive function's disk is the front disk. */
	zassert_str_equal(CONFIG_PNP_USB_DEVICE_DISK, CONFIG_PNP_DRIVE_NAME);

	zassert_ok(disk_access_register(&test_disk));
	zassert_ok(pnp_drive_init());
	zassert_ok(host_init());
	zassert_ok(pnp_usb_device_init());
	zassert_ok(pnp_usb_keyboard_init());

	return NULL;
}

static void drive_usb_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sem_reset(&call_held);
	k_sem_reset(&call_release);
	disk_state.hold_read = false;
	disk_state.hold_write = false;
	reset_counts();
}

/*
 * After every case. A case that failed may have left a read or a write held,
 * the drive lent, a transfer queued or the set presented. Nothing here asserts:
 * after a case, ztest takes a failed assertion for a critical error and stops
 * the run.
 */
static void drive_usb_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* A held call goes on, so that the withdraw does not wait for it. */
	disk_state.hold_read = false;
	disk_state.hold_write = false;
	(void)k_work_cancel_delayable(&release_work);
	if (disk_state.holding) {
		k_sem_give(&call_release);
	}

	/* -EALREADY when the case withdrew the drive itself. */
	(void)pnp_drive_withdraw();
	host_recover();

	/* Only a case that failed leaves the set presented: -EALREADY otherwise. */
	if (pnp_usb_device_remove() == 0) {
		(void)host_wait_removed(K_MSEC(LONG_MS));
	}
}

ZTEST_SUITE(drive_usb, NULL, drive_usb_setup, drive_usb_before, drive_usb_after, NULL);
