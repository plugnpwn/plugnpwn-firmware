/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The host's side of the USB mass storage Bulk-Only Transport: the command
 * block wrapper with its tag, the data stage in transfers of a bounded size,
 * and the command status wrapper with its tag and residue. It runs over bulk
 * pipes that the suite provides, so that any suite with a host can use it.
 * The command blocks of the SCSI commands that a test needs are built here
 * too.
 */

#ifndef TEST_LIB_USB_DEVICE_BOT_H_
#define TEST_LIB_USB_DEVICE_BOT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* bCSWStatus. */
#define BOT_STATUS_PASSED      0x00U
#define BOT_STATUS_FAILED      0x01U
#define BOT_STATUS_PHASE_ERROR 0x02U

/* The longest command block that a command block wrapper carries. */
#define BOT_CB_MAX 16U

/* Standard INQUIRY data: its length and where each text starts. */
#define BOT_INQUIRY_LEN      36U
#define BOT_INQUIRY_VENDOR   8U
#define BOT_INQUIRY_PRODUCT  16U
#define BOT_INQUIRY_REVISION 32U

/* Fixed-format sense data: its length and its fields. */
#define BOT_SENSE_LEN       18U
#define BOT_SENSE_RESPONSE  0U
#define BOT_SENSE_KEY       2U
#define BOT_SENSE_ASC       12U
#define BOT_SENSE_ASCQ      13U
#define BOT_SENSE_KEY_MASK  0x0FU
#define BOT_SENSE_CURRENT   0x70U
#define BOT_SENSE_NOT_READY 0x02U
#define BOT_ASC_NO_MEDIUM   0x3AU

/* READ CAPACITY (10) data: the last logical block address, then the block length. */
#define BOT_CAPACITY_LEN 8U

/*
 * READ FORMAT CAPACITIES data: a header whose last byte is the length of the
 * capacity list, then the current capacity descriptor, with the number of
 * blocks, the descriptor type in bits 0 and 1 of the next byte, and the block
 * length in the last three bytes.
 */
#define BOT_FORMAT_CAPACITIES_LEN 12U
#define BOT_FORMAT_LIST_LEN       3U
#define BOT_FORMAT_BLOCKS         4U
#define BOT_FORMAT_TYPE           8U
#define BOT_FORMAT_TYPE_MASK      0x03U
#define BOT_FORMAT_FORMATTED      0x02U
#define BOT_FORMAT_NO_MEDIUM      0x03U

/* The direction of a command's data stage. */
enum bot_dir {
	BOT_DIR_NONE,
	/* From the device to the host. */
	BOT_DIR_IN,
	/* From the host to the device. */
	BOT_DIR_OUT,
};

/*
 * The host's bulk pipes, provided by the suite. Each returns 0 or a negative
 * errno, and -EPIPE when the endpoint answered with a stall.
 */
struct bot_pipes {
	/* Sends the @p len bytes at @p data to the bulk OUT endpoint @p ep in one transfer. */
	int (*out)(uint8_t ep, const uint8_t *data, size_t len);
	/*
	 * Receives at most @p size bytes from the bulk IN endpoint @p ep into
	 * @p data in one transfer, which a short packet ends, and stores their
	 * number in @p len.
	 */
	int (*in)(uint8_t ep, uint8_t *data, size_t size, size_t *len);
	/* Clears the halt of the endpoint @p ep with CLEAR_FEATURE(ENDPOINT_HALT). */
	int (*clear_halt)(uint8_t ep);
};

/* A logical unit as the host sees it, and the tag of its last command. */
struct bot_lun {
	const struct bot_pipes *pipes;
	/*
	 * The longest transfer of the host. A multiple of the bulk endpoints'
	 * packet size, so that only the last transfer of a data stage can end
	 * in a short packet.
	 */
	size_t xfer_max;
	uint8_t ep_in;
	uint8_t ep_out;
	uint8_t lun;
	/* The tag of the last command block wrapper; the next one takes the next value. */
	uint32_t tag;
};

/* What the device answered to a command. */
struct bot_result {
	/* bCSWStatus. */
	uint8_t status;
	/* dCSWDataResidue: what the device did not move of the host's length. */
	uint32_t residue;
	/* The bytes that the data stage moved. */
	size_t moved;
	/* The device halted the data stage's pipe, and the host cleared it. */
	bool stalled;
};

/*
 * Sends a command block wrapper with the next tag, @p length bytes expected
 * in direction @p dir, and the @p cb_len bytes of @p cb. -EINVAL for a
 * command block of no byte or of more than BOT_CB_MAX.
 */
int bot_send_cbw(struct bot_lun *lun, const uint8_t *cb, size_t cb_len, enum bot_dir dir,
		 uint32_t length);

/*
 * Receives up to @p len bytes of a data stage into @p data, in transfers of at
 * most xfer_max bytes, and stores the number received in @p moved. A short
 * packet ends the data stage early. -EPIPE when the device halted the pipe.
 */
int bot_data_in(struct bot_lun *lun, uint8_t *data, size_t len, size_t *moved);

/*
 * Sends the @p len bytes of a data stage at @p data, in transfers of at most
 * xfer_max bytes, and stores the number sent in @p moved. -EPIPE when the
 * device halted the pipe.
 */
int bot_data_out(struct bot_lun *lun, const uint8_t *data, size_t len, size_t *moved);

/*
 * Receives the command status wrapper into the status and residue of @p res.
 * A stall before it is cleared, and the wrapper read once more. -EBADMSG for a
 * wrapper that is not valid: not 13 bytes, without the signature, or with
 * another tag than the last command block wrapper's.
 */
int bot_receive_csw(struct bot_lun *lun, struct bot_result *res);

/*
 * Runs one command: the wrapper, a data stage of @p length bytes in direction
 * @p dir to or from @p data, and the status. A stall in the data stage ends
 * it: the host clears the halt and reads the status, as the transport
 * prescribes. Returns 0 once a valid status came, whatever the status.
 */
int bot_command(struct bot_lun *lun, const uint8_t *cb, size_t cb_len, enum bot_dir dir,
		uint8_t *data, uint32_t length, struct bot_result *res);

/* The command blocks; each function fills @p cb and returns the block's length. */
size_t bot_cb_test_unit_ready(uint8_t cb[BOT_CB_MAX]);
size_t bot_cb_request_sense(uint8_t cb[BOT_CB_MAX], uint8_t length);
size_t bot_cb_inquiry(uint8_t cb[BOT_CB_MAX], uint16_t length);
/* START STOP UNIT that loads the medium, or with @p load false ejects it. */
size_t bot_cb_start_stop_unit(uint8_t cb[BOT_CB_MAX], bool load);
/* PREVENT ALLOW MEDIUM REMOVAL that prevents the removal, or with @p prevent false allows it. */
size_t bot_cb_prevent_allow(uint8_t cb[BOT_CB_MAX], bool prevent);
size_t bot_cb_read_format_capacities(uint8_t cb[BOT_CB_MAX], uint16_t length);
size_t bot_cb_read_capacity(uint8_t cb[BOT_CB_MAX]);
size_t bot_cb_read(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks);
size_t bot_cb_write(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks);
/* READ (10) padded with zeros to 12 bytes, which the mass storage class takes as well. */
size_t bot_cb_read_padded(uint8_t cb[BOT_CB_MAX], uint32_t lba, uint16_t blocks);
/* The first 6 bytes of READ (10) of block 0: the mass storage class takes no READ (10) so short. */
size_t bot_cb_read_cut(uint8_t cb[BOT_CB_MAX]);
/* SYNCHRONIZE CACHE (10), which the mass storage class does not take. */
size_t bot_cb_synchronize_cache(uint8_t cb[BOT_CB_MAX]);

#endif /* TEST_LIB_USB_DEVICE_BOT_H_ */
