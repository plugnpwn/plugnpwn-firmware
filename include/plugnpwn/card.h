/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Reading one file whole from the FAT volume of a disk.
 *
 * The library reads one file of a disk, such as the SD card, into a buffer of
 * its own. It never formats the disk and never writes to it, and every read
 * ends by giving the disk back, so that the disk's driver can put the card to
 * rest.
 *
 * The card has one owner at a time, and a token stands for it. Every call of
 * the library takes the token for its whole duration. pnp_card_take() and
 * pnp_card_give() let one owner outside the library hold it across calls. A
 * call that does not get the token within its wait reports @ref PNP_CARD_BUSY
 * and leaves the card alone.
 *
 * The calls block and may take seconds. They are made from preemptible
 * threads: the SD stack waits for a busy card without yielding, which in a
 * cooperative thread would hold the processor for that time.
 *
 * Available with CONFIG_PNP_CARD.
 */

#ifndef PLUGNPWN_CARD_H_
#define PLUGNPWN_CARD_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_card Card file read
 * @{
 */

/** What a read found. */
enum pnp_card_status {
	/** The file was read whole. */
	PNP_CARD_OK = 0,
	/** No card, a card that does not initialise, or a volume or file that cannot be opened. */
	PNP_CARD_NO_CARD,
	/** The disk holds no FAT volume. */
	PNP_CARD_NO_VOLUME,
	/** The volume holds no such file. */
	PNP_CARD_NO_FILE,
	/** A read error, or a file longer than the buffer. */
	PNP_CARD_BAD_FILE,
	/** Another owner held the card for longer than the call waited for it. */
	PNP_CARD_BUSY,
};

/** The result of pnp_card_read(). */
struct pnp_card_result {
	/** What the read found. */
	enum pnp_card_status status;
	/** The error of the step that decided the status; 0 with @ref PNP_CARD_OK. */
	int err;
	/** The length of the file in bytes with @ref PNP_CARD_OK, otherwise 0. */
	size_t len;
};

/**
 * @brief Take the card for an owner outside the library.
 *
 * While the token is taken, every call of the library waits for it as long as
 * that call allows and then reports @ref PNP_CARD_BUSY. There is one token for
 * the library, whichever disk a call names. @p timeout bounds only the wait
 * for the token.
 *
 * The owner gives the token back with pnp_card_give(), once for each take,
 * from the thread that took it or from another. Before that it ends every
 * reference that it took to the disk, so that the library's next call finds
 * the disk unused.
 *
 * @param timeout How long to wait for the token.
 *
 * @retval 0 The caller owns the card.
 * @retval -EBUSY The token was held and @p timeout is K_NO_WAIT.
 * @retval -EAGAIN The token was still held when @p timeout passed.
 */
int pnp_card_take(k_timeout_t timeout);

/**
 * @brief Give the card back after pnp_card_take().
 *
 * Called by the owner that took the token, once for each successful
 * pnp_card_take(), from any thread. A give without a take breaks the contract:
 * it would let two owners at the card.
 */
void pnp_card_give(void);

/**
 * @brief Read one file whole from the FAT volume of a disk.
 *
 * Takes the card's token, waiting for it at most CONFIG_PNP_CARD_READ_WAIT_MS
 * milliseconds. Then initialises @p disk, mounts its FAT volume at
 * @p mount_point read-only and without formatting, and reads the file at
 * @p path into the library's buffer. Once @p disk has initialised, the call
 * undoes a mount that succeeded before it returns, and releases the disk with
 * one forced deinitialisation, which ends every reference to the disk, those
 * that the file system took again during the read included. The disk's driver
 * is therefore deinitialised once, and the next call initialises it again. A
 * disk that did not initialise is not deinitialised. Nothing is written to the
 * disk. The call gives the token back before it returns.
 *
 * The call blocks and may take seconds. The library owns @p disk for the whole
 * call: nothing outside it may hold a reference to the disk meanwhile.
 *
 * The result in @p res:
 * - @ref PNP_CARD_OK, @c err 0: the buffer holds the file, @c len bytes; an
 *   empty file gives @c len 0.
 * - @ref PNP_CARD_BUSY: another owner held the card, @c err -EBUSY when the
 *   read did not wait (CONFIG_PNP_CARD_READ_WAIT_MS is 0) and -EAGAIN when it
 *   waited. The disk was not touched.
 * - @ref PNP_CARD_NO_CARD: the disk did not initialise (@c err as the disk
 *   gave it, -ENODEV without a card), or the volume could not be mounted or
 *   the file opened for another reason than the results below.
 * - @ref PNP_CARD_NO_VOLUME, @c err -ENODEV: the disk holds no FAT volume.
 * - @ref PNP_CARD_NO_FILE, @c err -ENOENT: the volume holds no file at @p path.
 * - @ref PNP_CARD_BAD_FILE: the file is longer than the buffer
 *   (@c err -EFBIG), or a read failed (@c err as the read gave it).
 *
 * A NULL argument breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once and changes
 * nothing.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 * @param mount_point Mount point of the FAT volume of @p disk: a slash, the
 *        volume name of the disk and a colon, such as "/SD:".
 * @param path Absolute path of the file, such as "/SD:/FILE.BIN".
 * @param[out] res The result of the read.
 */
void pnp_card_read(const char *disk, const char *mount_point, const char *path,
		   struct pnp_card_result *res);

/**
 * @brief Get the data of the last read.
 *
 * @return The library's buffer of CONFIG_PNP_CARD_BUFFER_SIZE bytes. After a
 *         read with @ref PNP_CARD_OK its first @c len bytes hold the file,
 *         until the next read.
 */
const uint8_t *pnp_card_data(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_CARD_H_ */
