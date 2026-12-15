/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "bot.h"

/* The two wrappers on the bus, in little-endian fields. */
#define CBW_LEN       31U
#define CBW_SIGNATURE 0x43425355U
#define CBW_TAG       4U
#define CBW_LENGTH    8U
#define CBW_FLAGS     12U
#define CBW_LUN       13U
#define CBW_CB_LENGTH 14U
#define CBW_CB        15U
/* Bit 7 of bmCBWFlags: the data stage goes to the host. */
#define CBW_FLAG_IN   0x80U

#define CSW_LEN       13U
#define CSW_SIGNATURE 0x53425355U
#define CSW_TAG       4U
#define CSW_RESIDUE   8U
#define CSW_STATUS    12U

/* Operation codes, and the length of each command block. */
#define OP_TEST_UNIT_READY        0x00U
#define OP_REQUEST_SENSE          0x03U
#define OP_INQUIRY                0x12U
#define OP_START_STOP_UNIT        0x1BU
#define OP_PREVENT_ALLOW          0x1EU
#define OP_READ_FORMAT_CAPACITIES 0x23U
#define OP_READ_CAPACITY          0x25U
#define OP_READ                   0x28U
#define OP_WRITE                  0x2AU
#define OP_SYNCHRONIZE_CACHE      0x35U
#define CB6_LEN                   6U
#define CB10_LEN                  10U
#define CB12_LEN                  12U

/* Byte 4 of START STOP UNIT, with the power condition 0: LOEJ and START. */
#define SSU_LOAD_EJECT 0x02U
#define SSU_START      0x01U

int bot_send_cbw(struct bot_lun *lun, const uint8_t *cb, size_t cb_len, enum bot_dir dir,
		 uint32_t length)
{
	uint8_t cbw[CBW_LEN] = {0};

	if ((cb_len == 0U) || (cb_len > BOT_CB_MAX)) {
		return -EINVAL;
	}

	lun->tag++;
	sys_put_le32(CBW_SIGNATURE, &cbw[0]);
	sys_put_le32(lun->tag, &cbw[CBW_TAG]);
	sys_put_le32(length, &cbw[CBW_LENGTH]);
	cbw[CBW_FLAGS] = (dir == BOT_DIR_IN) ? CBW_FLAG_IN : 0U;
	cbw[CBW_LUN] = lun->lun;
	cbw[CBW_CB_LENGTH] = (uint8_t)cb_len;
	memcpy(&cbw[CBW_CB], cb, cb_len);

	return lun->pipes->out(lun->ep_out, cbw, sizeof(cbw));
}

int bot_data_in(struct bot_lun *lun, uint8_t *data, size_t len, size_t *moved)
{
	*moved = 0U;

	while (*moved < len) {
		const size_t want = MIN(len - *moved, lun->xfer_max);
		size_t got = 0U;
		int err;

		err = lun->pipes->in(lun->ep_in, &data[*moved], want, &got);
		if (err != 0) {
			return err;
		}

		*moved += got;

		/* The device has no more data for this command. */
		if (got < want) {
			break;
		}
	}

	return 0;
}

int bot_data_out(struct bot_lun *lun, const uint8_t *data, size_t len, size_t *moved)
{
	*moved = 0U;

	while (*moved < len) {
		const size_t chunk = MIN(len - *moved, lun->xfer_max);
		int err;

		err = lun->pipes->out(lun->ep_out, &data[*moved], chunk);
		if (err != 0) {
			return err;
		}

		*moved += chunk;
	}

	return 0;
}

int bot_receive_csw(struct bot_lun *lun, struct bot_result *res)
{
	uint8_t csw[CSW_LEN];
	size_t len = 0U;
	int err;

	err = lun->pipes->in(lun->ep_in, csw, sizeof(csw), &len);
	if (err == -EPIPE) {
		/* The device halted the pipe before its status: clear it and read again. */
		err = lun->pipes->clear_halt(lun->ep_in);
		if (err == 0) {
			err = lun->pipes->in(lun->ep_in, csw, sizeof(csw), &len);
		}
	}

	if (err != 0) {
		return err;
	}

	if ((len != CSW_LEN) || (sys_get_le32(&csw[0]) != CSW_SIGNATURE) ||
	    (sys_get_le32(&csw[CSW_TAG]) != lun->tag)) {
		return -EBADMSG;
	}

	res->residue = sys_get_le32(&csw[CSW_RESIDUE]);
	res->status = csw[CSW_STATUS];

	return 0;
}

int bot_command(struct bot_lun *lun, const uint8_t *cb, size_t cb_len, enum bot_dir dir,
		uint8_t *data, uint32_t length, struct bot_result *res)
{
	int err;

	res->moved = 0U;
	res->stalled = false;

	err = bot_send_cbw(lun, cb, cb_len, dir, length);
	if (err != 0) {
		return err;
	}

	if ((dir != BOT_DIR_NONE) && (length > 0U)) {
		const uint8_t ep = (dir == BOT_DIR_IN) ? lun->ep_in : lun->ep_out;

		if (dir == BOT_DIR_IN) {
			err = bot_data_in(lun, data, length, &res->moved);
		} else {
			err = bot_data_out(lun, data, length, &res->moved);
		}

		/* A stall ends the data stage; the status comes once the host has cleared it. */
		if (err == -EPIPE) {
			res->stalled = true;
			err = lun->pipes->clear_halt(ep);
		}

		if (err != 0) {
			return err;
		}
	}

	return bot_receive_csw(lun, res);
}

size_t bot_cb_test_unit_ready(uint8_t cb[BOT_CB_MAX])
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_TEST_UNIT_READY;

	return CB6_LEN;
}

size_t bot_cb_request_sense(uint8_t cb[BOT_CB_MAX], uint8_t length)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_REQUEST_SENSE;
	cb[4] = length;

	return CB6_LEN;
}

size_t bot_cb_inquiry(uint8_t cb[BOT_CB_MAX], uint16_t length)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_INQUIRY;
	sys_put_be16(length, &cb[3]);

	return CB6_LEN;
}

size_t bot_cb_start_stop_unit(uint8_t cb[BOT_CB_MAX], bool load)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_START_STOP_UNIT;
	cb[4] = load ? (SSU_LOAD_EJECT | SSU_START) : SSU_LOAD_EJECT;

	return CB6_LEN;
}

size_t bot_cb_prevent_allow(uint8_t cb[BOT_CB_MAX], bool prevent)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_PREVENT_ALLOW;
	cb[4] = prevent ? 1U : 0U;

	return CB6_LEN;
}

size_t bot_cb_read_format_capacities(uint8_t cb[BOT_CB_MAX], uint16_t length)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_READ_FORMAT_CAPACITIES;
	sys_put_be16(length, &cb[7]);

	return CB10_LEN;
}

size_t bot_cb_read_capacity(uint8_t cb[BOT_CB_MAX])
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_READ_CAPACITY;

	return CB10_LEN;
}

/* READ (10) and WRITE (10): the address in bytes 2 to 5, the number of blocks in 7 and 8. */
static size_t cb_rw(uint8_t cb[BOT_CB_MAX], uint8_t op, uint32_t lba, uint16_t blocks)
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = op;
	sys_put_be32(lba, &cb[2]);
	sys_put_be16(blocks, &cb[7]);

	return CB10_LEN;
}

size_t bot_cb_read(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks)
{
	return cb_rw(cb, OP_READ, lba, blocks);
}

size_t bot_cb_write(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks)
{
	return cb_rw(cb, OP_WRITE, lba, blocks);
}

size_t bot_cb_read_padded(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks)
{
	/* cb_rw() cleared the whole block, so bytes 10 and 11 are the padding's zeros. */
	(void)cb_rw(cb, OP_READ, lba, blocks);

	return CB12_LEN;
}

size_t bot_cb_read_cut(uint8_t cb[BOT_CB_MAX])
{
	(void)cb_rw(cb, OP_READ, 0U, 0U);

	return CB6_LEN;
}

size_t bot_cb_synchronize_cache(uint8_t cb[BOT_CB_MAX])
{
	memset(cb, 0, BOT_CB_MAX);
	cb[0] = OP_SYNCHRONIZE_CACHE;

	return CB10_LEN;
}
