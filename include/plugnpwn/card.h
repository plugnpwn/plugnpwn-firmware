/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Files on the FAT volume of a disk: read, written, removed.
 *
 * The library reads one file of a disk, such as the SD card, whole into a
 * buffer of its own, or the first bytes of a file into the caller's buffer
 * with pnp_card_read_head(), or one file whole and the first bytes of another
 * in one call with pnp_card_read_with_head(), writes a file whole or adds to
 * its end, and removes a file. It writes files only: it never formats the disk
 * and never sets the volume's label. Names are 8.3: without long file names,
 * FAT keeps a name of at most eight characters, a dot and three more. Every
 * call that reads, writes or removes a file ends by giving the disk back, so
 * that the disk's driver can put the card to rest.
 *
 * The card has one owner at a time, and a token stands for it. Each of those
 * calls takes the token for its whole duration. pnp_card_take() and
 * pnp_card_give() let one owner outside the library hold it across calls, and
 * pnp_card_disk_init() initialises the disk for the owner that holds it: it
 * takes no token, returns an error number in place of a result, and leaves
 * the reference to the disk that a success takes with its caller. A call that
 * does not get the token within its wait reports @ref PNP_CARD_BUSY and leaves
 * the card alone.
 *
 * The calls block and may take seconds. They are made from preemptible
 * threads: the SD stack waits for a busy card without yielding, which in a
 * cooperative thread would hold the processor for that time. A call from an
 * interrupt, which cannot block, or from the system work queue, whose other
 * work would wait behind it, is refused before it takes the token: it reports
 * @ref PNP_CARD_FAILED, @c err -EPERM. A call from another cooperative thread
 * is not detected. pnp_card_disk_init() blocks for as long as the card's
 * initialisation takes; it is for the thread that holds the token, and it
 * makes no such check of its own.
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
 * @defgroup pnp_card Card files
 * @{
 */

/** What a call of the library found. */
enum pnp_card_status {
	/** The call did what it was asked: the file was read, written or removed. */
	PNP_CARD_OK = 0,
	/**
	 * No card, a card that does not initialise, at a second try either where the card gets
	 * one, a volume that cannot be mounted, or a file that a read cannot open.
	 */
	PNP_CARD_NO_CARD,
	/** The disk holds no FAT volume. */
	PNP_CARD_NO_VOLUME,
	/** The volume holds no such file. */
	PNP_CARD_NO_FILE,
	/** A read error, or for a whole read a file longer than the library's buffer. */
	PNP_CARD_BAD_FILE,
	/** Another owner held the card for longer than the call waited for it. */
	PNP_CARD_BUSY,
	/**
	 * The volume filled up during a write, or an append took the file to the largest size of
	 * FAT. An append leaves the bytes that fitted in the file. A replace leaves no file, or a
	 * file of no byte where the card refuses its removal.
	 */
	PNP_CARD_FULL,
	/** Any other error, which @c err gives, such as a name that is not 8.3. */
	PNP_CARD_FAILED,
};

/** What pnp_card_write() does with the file at its path. */
enum pnp_card_write_mode {
	/** Remove the file if it exists, create it anew, then write the data. */
	PNP_CARD_REPLACE = 0,
	/** Create the file if it is missing, then add the data at its end. */
	PNP_CARD_APPEND,
};

/** The result of a call of the library. */
struct pnp_card_result {
	/** What the call found. */
	enum pnp_card_status status;
	/** The error of the step that decided the status; 0 with @ref PNP_CARD_OK. */
	int err;
	/**
	 * With @ref PNP_CARD_OK the number of bytes read or written, which for a whole read is
	 * the length of the file; with @ref PNP_CARD_FULL the number of bytes of the data that
	 * the file kept; otherwise 0.
	 */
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
 * @brief Initialise a disk, and try a card that is there once more after a quick failure.
 *
 * Calls disk_access_init() for @p disk. When that fails in less than
 * CONFIG_PNP_CARD_INIT_RETRY_MS milliseconds and the disk's status then reads
 * DISK_STATUS_UNINIT, a card that is there and did not initialise, the call
 * logs a warning and calls disk_access_init() once more, which for the SD card
 * runs the whole initialisation again from the card's reset command. A disk
 * that reports no medium, a status call that fails and a failed try that took
 * the bound or longer end the call with the first error. With
 * CONFIG_PNP_CARD_INIT_RETRY_MS at 0 there is no second try.
 *
 * A command that fails its check and a card that never becomes ready reach
 * the caller as the same error, so only the time tells them apart. A command
 * that fails its check, unless it is one that the SD stack repeats itself,
 * ends the initialisation at once: that is the fault that the second try is
 * for. A card that never becomes ready holds the call for the SD stack's
 * whole wait, about ten seconds, and a second try would double it. The cost:
 * a card that is there and fails quickly takes the time of two tries before
 * the call reports it. A second try comes only after a first that failed in
 * less than the bound, so the longest wait for the call grows by less than
 * the bound.
 *
 * The caller holds the card's token: the library's own calls do, and so does
 * an owner outside the library from pnp_card_take() to pnp_card_give().
 * Nothing else may hold a reference to @p disk meanwhile.
 *
 * A NULL @p disk breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns -EINVAL at once.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 *
 * @retval 0 The disk initialised, at the first try or at the second; the
 *         caller holds a reference to it.
 * @retval -EINVAL @p disk is NULL, or no disk has that name.
 * @retval -errno The error of the last try, as disk_access_init() gave it:
 *         -ENODEV for the SD card when there is none. The disk holds no
 *         reference from the call.
 */
int pnp_card_disk_init(const char *disk);

/**
 * @brief Read one file whole from the FAT volume of a disk.
 *
 * Checks @p path first, as pnp_card_write() does: a path of another form is
 * refused before the card is touched.
 *
 * Takes the card's token, waiting for it at most CONFIG_PNP_CARD_READ_WAIT_MS
 * milliseconds. Then initialises @p disk with pnp_card_disk_init(), which
 * tries a card that is there once more when its initialisation failed
 * quickly, mounts its FAT volume at @p mount_point read-only and without
 * formatting, and reads the file at @p path into the library's buffer. Once
 * @p disk has initialised, the call undoes a mount that succeeded before it
 * returns, and releases the disk with one forced deinitialisation, which ends
 * every reference to the disk, those that the file system took again during
 * the read included. The disk's driver is therefore deinitialised once, and
 * the next call initialises it again. A disk that did not initialise is not
 * deinitialised. Nothing is written to the disk. The call gives the token back
 * before it returns.
 *
 * The call blocks and may take seconds. The library owns @p disk for the whole
 * call: nothing outside it may hold a reference to the disk meanwhile.
 *
 * A call from an interrupt or from the system work queue is refused before it
 * takes the token: it reports @ref PNP_CARD_FAILED, @c err -EPERM, and the
 * disk is not touched.
 *
 * The result in @p res:
 * - @ref PNP_CARD_OK, @c err 0: the buffer holds the file, @c len bytes; an
 *   empty file gives @c len 0.
 * - @ref PNP_CARD_BUSY: another owner held the card, @c err -EBUSY when the
 *   read did not wait (CONFIG_PNP_CARD_READ_WAIT_MS is 0) and -EAGAIN when it
 *   waited. The disk was not touched.
 * - @ref PNP_CARD_NO_CARD: the disk did not initialise, at a second try
 *   either where it got one (@c err as the disk gave it at the last try,
 *   -ENODEV without a card), or the volume could not be mounted or the file
 *   opened for another reason than the results below.
 * - @ref PNP_CARD_NO_VOLUME, @c err -ENODEV: the disk holds no FAT volume.
 * - @ref PNP_CARD_NO_FILE, @c err -ENOENT: the volume holds no file at @p path.
 * - @ref PNP_CARD_BAD_FILE: the file is longer than the buffer
 *   (@c err -EFBIG), or a read failed (@c err as the read gave it).
 * - @ref PNP_CARD_FAILED, @c err -EINVAL: a path of another form than
 *   pnp_card_write() takes. The disk was not touched.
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
 * @brief Get the data of the last read of a whole file.
 *
 * @return The library's buffer of CONFIG_PNP_CARD_BUFFER_SIZE bytes. After
 *         pnp_card_read(), or the whole read of pnp_card_read_with_head(),
 *         with @ref PNP_CARD_OK its first @c len bytes hold the file, until
 *         the next pnp_card_read() or pnp_card_read_with_head():
 *         pnp_card_read_head() leaves the buffer as it is.
 */
const uint8_t *pnp_card_data(void);

/**
 * @brief Read the first bytes of a file on the FAT volume of a disk.
 *
 * Works as pnp_card_read() does: checks @p path in the same way, takes the
 * card's token with the same wait of at most CONFIG_PNP_CARD_READ_WAIT_MS
 * milliseconds, initialises @p disk, mounts its FAT volume at @p mount_point
 * read-only and without formatting, and releases the disk and gives the token
 * back before it returns. Nothing is written to the disk. It reads at most
 * @p size bytes from the start of the file at @p path into @p buf, whatever
 * the length of the file, and leaves the library's own buffer, which
 * pnp_card_data() gives, as it was.
 *
 * The call blocks and may take seconds. The library owns @p disk for the whole
 * call: nothing outside it may hold a reference to the disk meanwhile.
 *
 * A call from an interrupt or from the system work queue is refused before it
 * takes the token: it reports @ref PNP_CARD_FAILED, @c err -EPERM, and the
 * disk is not touched.
 *
 * The result in @p res:
 * - @ref PNP_CARD_OK, @c err 0: @p buf holds the first @c len bytes of the
 *   file: @p size bytes, or all of a shorter file; an empty file gives @c len
 *   0. The bytes of @p buf past @c len are as they were.
 * - @ref PNP_CARD_BUSY, @ref PNP_CARD_NO_CARD, @ref PNP_CARD_NO_VOLUME,
 *   @ref PNP_CARD_NO_FILE: as for pnp_card_read(). @p buf is as it was.
 * - @ref PNP_CARD_BAD_FILE: a read failed (@c err as the read gave it). @p buf
 *   may hold part of the file.
 * - @ref PNP_CARD_FAILED, @c err -EINVAL: a NULL @p buf, a @p size of 0, or a
 *   path of another form than pnp_card_write() takes. The disk was not
 *   touched.
 *
 * A NULL @p disk, @p mount_point, @p path or @p res breaks the contract. With
 * the default run-time checks (CONFIG_RUNTIME_ERROR_CHECKS) the call then
 * returns at once and changes nothing.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 * @param mount_point Mount point of the FAT volume of @p disk, such as "/SD:".
 * @param path Absolute path of the file, such as "/SD:/FILE.BIN".
 * @param[out] buf Where the bytes go.
 * @param size The most bytes to read: @p buf has room for at least as many.
 * @param[out] res The result of the read.
 */
void pnp_card_read_head(const char *disk, const char *mount_point, const char *path, void *buf,
			size_t size, struct pnp_card_result *res);

/**
 * @brief Read one file whole and the first bytes of another in one session.
 *
 * Each call that reads, writes or removes a file is a session of its own with
 * the card: it takes the card's token, initialises the disk, mounts the volume
 * and gives the disk back at its end, and the next call initialises the disk
 * again, which for the SD card initialises the card anew, with a second try
 * where pnp_card_disk_init() makes one. Two files that a caller needs at the
 * same moment therefore cost two sessions when each has a call of its own.
 * This call reads both in one session.
 *
 * Checks @p path and @p head_path as pnp_card_read() checks its path. Then
 * makes one session as pnp_card_read() makes it: takes the card's token,
 * waiting for it at most CONFIG_PNP_CARD_READ_WAIT_MS milliseconds,
 * initialises @p disk with pnp_card_disk_init(), mounts its FAT volume at
 * @p mount_point read-only and without formatting, and at the end undoes the
 * mount and releases the disk as pnp_card_read() does, and gives the token
 * back. For the two reads the disk is initialised once, at one try or two,
 * and released once, and the volume is mounted once. Nothing is written to
 * the disk.
 *
 * In the session the call first reads the file at @p path whole into the
 * library's buffer, as pnp_card_read() does, with the result in @p res. Then
 * it reads at most @p head_size bytes from the start of the file at
 * @p head_path into @p head_buf, as pnp_card_read_head() does, with the result
 * in @p head_res. The second read leaves the library's buffer as the first
 * left it. It is made whatever the first read found, and the two results are
 * independent, with one exception: when the first read reports
 * @ref PNP_CARD_NO_CARD, the card or its file system failed during the
 * session, and a second read would only wait out the card's time-outs once
 * more. The second read is then not made.
 *
 * The call blocks and may take seconds. The library owns @p disk for the whole
 * call: nothing outside it may hold a reference to the disk meanwhile.
 *
 * A call from an interrupt or from the system work queue is refused before it
 * takes the token: both results report @ref PNP_CARD_FAILED, @c err -EPERM,
 * and the disk is not touched.
 *
 * The results, whose @c len is 0 unless a read reports @ref PNP_CARD_OK:
 * - @ref PNP_CARD_FAILED, @c err -EINVAL, in both: a NULL @p head_buf, a
 *   @p head_size of 0, or a @p path or @p head_path of another form than
 *   pnp_card_write() takes. A call that gives one structure as both @p res
 *   and @p head_res is refused in the same way, and that structure holds
 *   this result. The disk was not touched.
 * - @ref PNP_CARD_BUSY, @ref PNP_CARD_NO_CARD or @ref PNP_CARD_NO_VOLUME in
 *   both, with the same @c err: the session could not be had, for the reasons
 *   that pnp_card_read() gives. @ref PNP_CARD_NO_CARD in both also follows a
 *   session that was had, when the card or its file system failed in the
 *   first read, as the last item says. No file was read.
 * - Otherwise @p res reports the read of the file at @p path as pnp_card_read()
 *   does, and the library's buffer is as pnp_card_read() leaves it: with
 *   @ref PNP_CARD_OK it holds the file, @c len bytes.
 * - @p head_res then reports the read of the file at @p head_path as
 *   pnp_card_read_head() does, and @p head_buf is as that call leaves its
 *   buffer: with @ref PNP_CARD_OK it holds the first @c len bytes of the file,
 *   and its bytes past @c len are as they were. After @ref PNP_CARD_NO_CARD in
 *   @p res, which the first read reports when the card or its file system
 *   failed, @p head_res reports the same status and @c err, and @p head_buf is
 *   as it was.
 *
 * A NULL @p disk, @p mount_point, @p path, @p head_path, @p res or @p head_res
 * breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once and changes
 * nothing: it writes neither result.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 * @param mount_point Mount point of the FAT volume of @p disk, such as "/SD:".
 * @param path Absolute path of the file to read whole, such as "/SD:/FILE.BIN".
 * @param head_path Absolute path of the file whose first bytes are read.
 * @param[out] head_buf Where the first bytes of the file at @p head_path go:
 *        a buffer of the caller, not the library's own, which pnp_card_data()
 *        gives.
 * @param head_size The most bytes to read from that file: @p head_buf has room
 *        for at least as many.
 * @param[out] res The result of the read of the file at @p path, in a
 *        structure other than @p head_res: one structure for both results is
 *        refused.
 * @param[out] head_res The result of the read of the file at @p head_path, in
 *        a structure other than @p res.
 */
void pnp_card_read_with_head(const char *disk, const char *mount_point, const char *path,
			     const char *head_path, void *head_buf, size_t head_size,
			     struct pnp_card_result *res, struct pnp_card_result *head_res);

/**
 * @brief Write a file on the FAT volume of a disk.
 *
 * Checks @p path first: @p mount_point, then one or more 8.3 names, each after
 * a slash, such as "/SD:/LOGS/RUN.TXT". A name has a body of one to eight
 * characters and, optionally, a dot and an extension of one to three. Their
 * characters are printable ASCII other than the space, the quotation mark, the
 * backslash and * + , . / : ; < = > ? [ ] |, which FAT does not take in such a
 * name. Letters may be of either case: FAT stores such a name in upper case.
 * The body may not be CON, PRN, AUX, NUL, COM1 to COM9 or LPT1 to LPT9, in any
 * case and whatever the extension: DOS and Windows take such a name for a
 * device and cannot open a file that has it. A path of another form is refused
 * before the card is touched.
 *
 * Then takes the card's token, waiting for it at most @p timeout, initialises
 * @p disk and mounts its FAT volume at @p mount_point for writing, without
 * formatting. @ref PNP_CARD_APPEND creates the file if it is missing and keeps
 * what it holds. @ref PNP_CARD_REPLACE removes the file if it exists and
 * creates it anew; it refuses a directory or a read-only file at @p path
 * before it removes anything. The data are written at the end of the file in
 * one write, and the file is closed, which writes its directory entry and the
 * FAT and syncs the disk. The call then unmounts the volume, releases the disk
 * as pnp_card_read() does, and gives the token back.
 *
 * A replace removes the old file rather than empty it in place: a removal
 * takes the file's directory entry off the card before it frees the file's
 * clusters, while a file emptied in place gives its clusters away with its
 * entry on the card still naming them. The new file's entry goes to the card
 * at once, with no cluster and no length. The close records both, in one
 * sector written after the data and the FAT, and only after a write that
 * succeeded or stopped short at a full volume; a write that stopped short is
 * emptied first. A replace that cannot write its data whole then removes the
 * new file, so that no part of the data stays. Where the card refuses that
 * removal, @p path holds a file of no byte or, after a failed close, possibly
 * the file with all the data. As pnp_card_remove() does, the removal of the
 * old file leaves behind the entries of a long name that a host gave it. The
 * new file has only the archive attribute, so that a hidden or system
 * attribute that a host gave the old file is not kept, and its time of
 * creation is the fixed one below.
 *
 * What a write leaves on the card:
 * - Only the file's data, its directory, the FAT and, on FAT32, the volume's
 *   record of free space change. The library never formats the disk and
 *   never sets the volume's label.
 * - The file gets the fixed date and time that the file system is built
 *   with: the device has no clock.
 * - No write is safe against a power cut. The outcomes that follow are those
 *   of a card that keeps every sector written before the cut, whole and in
 *   order; a card that tears or loses a sector can leave other damage. A
 *   replace that a cut stops leaves the file as it was, no file, a file of no
 *   byte or the file with all the data: never part of the data, and never a
 *   directory entry over clusters that the FAT gave away. An append leaves
 *   the file as it was or with the whole append, and one that creates the
 *   file leaves no file, a file of no byte or the whole file. Clusters that a
 *   cut leaves marked as used but in no file are lost space: the file system
 *   never takes a cluster that the FAT marks as used.
 * - These outcomes take a free entry in the directory for a new file: where a
 *   directory that has none grows, as a subdirectory or the root directory of
 *   FAT32 can, the file system links a new cluster to it before it clears the
 *   cluster, and a cut in between leaves the directory one cluster longer,
 *   over whatever bytes that cluster held. A replace of a file that exists
 *   frees an entry first, so that only a write of a file that does not exist
 *   can meet this.
 * - The data of a call that returned @ref PNP_CARD_OK are on the card, and so
 *   are the bytes that an append kept with @ref PNP_CARD_FULL: an append is
 *   durable once the call returns.
 *
 * The call blocks and may take seconds. The library owns @p disk for the whole
 * call: nothing outside it may hold a reference to the disk meanwhile.
 *
 * The result in @p res:
 * - @ref PNP_CARD_OK, @c err 0: the file holds the data; @c len is @p len.
 * - @ref PNP_CARD_FULL, @c err -ENOSPC: the volume filled up, or an append
 *   took the file to 4 GiB minus one byte, the largest that FAT keeps. An
 *   append leaves the first @c len bytes of the data in the file, closed and
 *   synced; an append that is tried again writes them a second time. A
 *   replace reports @c len 0 and removes the new file, as above. On FAT32 the
 *   file system takes the number of free clusters from the count that the
 *   volume keeps, and trusts it: while that count is stale at zero, a write
 *   that needs a new cluster reports full although the volume has space. Only
 *   the clusters that a removal or a replace frees count as free again, until
 *   a host's check of the volume repairs the count.
 * - @ref PNP_CARD_BUSY: another owner held the card, @c err -EBUSY when
 *   @p timeout is K_NO_WAIT and -EAGAIN after it. The disk was not touched.
 * - @ref PNP_CARD_NO_CARD, @ref PNP_CARD_NO_VOLUME: the disk did not
 *   initialise or its volume could not be mounted, as for pnp_card_read().
 *   Nothing was written.
 * - @ref PNP_CARD_FAILED: @c err -EINVAL for an unknown @p mode or a path of
 *   another form, and the disk was not touched; otherwise the first error
 *   that the file system reported, such as -ENOENT for a directory of the
 *   path that does not exist, and -EACCES for a directory or a read-only file
 *   at @p path, which stays as it was, or for a new file whose directory
 *   cannot take another entry. After a failed write or close an append may
 *   leave part of the data in the file, and a replace removes the new file,
 *   as above; either can leave clusters that the write took marked as used,
 *   as lost space. A replace whose removal of the old file fails leaves that
 *   file as it was or no file. A replace that fails after it removed the old
 *   file and before it wrote the data leaves no file, or a file of no byte
 *   where the card also refuses the removal of the new one.
 *
 * With CONFIG_FS_FATFS_READ_ONLY the file system cannot write: a call that
 * mounts the volume then ends with @ref PNP_CARD_FAILED, @c err -ENOTSUP, or
 * -ENOENT when no file exists at @p path.
 *
 * A NULL @p disk, @p mount_point, @p path or @p res, or a NULL @p data with a
 * @p len other than 0, breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once and changes
 * nothing.
 *
 * A call from an interrupt or from the system work queue is refused before it
 * takes the token: it reports @ref PNP_CARD_FAILED, @c err -EPERM, and the
 * disk is not touched.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 * @param mount_point Mount point of the FAT volume of @p disk, such as "/SD:".
 * @param path Absolute path of the file, such as "/SD:/RUN.TXT".
 * @param data The bytes to write; may be NULL when @p len is 0.
 * @param len Number of bytes to write; with 0 an append only creates a
 *        missing file, and a replace leaves a file of no byte.
 * @param mode Whether the data replace what the file holds or follow it.
 * @param timeout How long to wait for the card's token. It does not bound the
 *        work on the card that follows.
 * @param[out] res The result of the write.
 */
void pnp_card_write(const char *disk, const char *mount_point, const char *path, const void *data,
		    size_t len, enum pnp_card_write_mode mode, k_timeout_t timeout,
		    struct pnp_card_result *res);

/**
 * @brief Remove a file from the FAT volume of a disk.
 *
 * Checks @p path as pnp_card_write() does, takes the card's token, waiting for
 * it at most @p timeout, initialises @p disk and mounts its FAT volume for
 * writing, without formatting. Then looks the path up and removes the file. A
 * directory is never removed, not even an empty one. The removal is on the
 * card when the call returns. The call releases the disk as pnp_card_read()
 * does and gives the token back.
 *
 * A file that a host created with a long name also has directory entries for
 * that name, which the library does not read: a removal leaves them behind,
 * where they keep taking room in the directory. A removal is not safe against
 * a power cut either: it can leave the file as it was, or no file while the
 * file's clusters may still be marked as used.
 *
 * The result in @p res, whose @c len is 0:
 * - @ref PNP_CARD_OK, @c err 0: the file was removed.
 * - @ref PNP_CARD_NO_FILE, @c err -ENOENT: the volume holds nothing at
 *   @p path, or a directory of the path does not exist.
 * - @ref PNP_CARD_BUSY, @ref PNP_CARD_NO_CARD, @ref PNP_CARD_NO_VOLUME: as for
 *   pnp_card_write(). Nothing was removed.
 * - @ref PNP_CARD_FAILED: @c err -EINVAL for a path of another form than
 *   pnp_card_write() takes, and the disk was not touched; -EISDIR for a
 *   directory at @p path; otherwise the error of the look-up or the removal,
 *   such as -EACCES for a read-only file.
 *
 * With CONFIG_FS_FATFS_READ_ONLY the file system cannot write: the removal of
 * a file then fails with @ref PNP_CARD_FAILED, @c err -ENOTSUP.
 *
 * A NULL argument breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once and changes
 * nothing.
 *
 * A call from an interrupt or from the system work queue is refused before it
 * takes the token: it reports @ref PNP_CARD_FAILED, @c err -EPERM, and the
 * disk is not touched.
 *
 * @param disk Name of the disk in the disk access layer, such as "SD".
 * @param mount_point Mount point of the FAT volume of @p disk, such as "/SD:".
 * @param path Absolute path of the file, such as "/SD:/RUN.TXT".
 * @param timeout How long to wait for the card's token. It does not bound the
 *        work on the card that follows.
 * @param[out] res The result of the removal.
 */
void pnp_card_remove(const char *disk, const char *mount_point, const char *path,
		     k_timeout_t timeout, struct pnp_card_result *res);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_CARD_H_ */
