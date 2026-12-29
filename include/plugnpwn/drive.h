/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The front disk: a disk that lends the card to a USB host or withdraws it.
 *
 * The front disk is a disk of the disk access layer, registered under
 * CONFIG_PNP_DRIVE_NAME, for a logical unit of the USB mass-storage class to
 * name. It stands in front of the card's disk, CONFIG_PNP_DRIVE_CARD, and is
 * either lent or withdrawn:
 * - Lent: the host's reads and writes go to the card's sectors as they are,
 *   whatever volume they hold or none, so that the host can also format a card
 *   that holds no volume the firmware can mount.
 * - Withdrawn: the host sees no medium.
 *
 * The front disk starts withdrawn and never mounts anything.
 *
 * The card has one owner at a time, the firmware or the host. While lent, the
 * front disk holds the card library's owner token and the only reference to
 * the card's disk, so that every call of the card library reports the card
 * busy; a withdraw gives both back. For the firmware to use the card while the
 * host has the drive, the caller withdraws it, uses the card through the card
 * library, waits until the host has seen the medium go
 * (pnp_drive_wait_seen()) and lends it again. A host is then expected to take
 * the card as a new medium and read its volume afresh; this is not yet
 * verified on hosts.
 *
 * Rules for the caller:
 * - Withdraw the drive before the USB device whose mass-storage class uses it
 *   is disabled and shut down, so that the class thread is never in a call of
 *   the card during usbd_disable() and usbd_shutdown().
 * - Never let a file system mount the front disk: its name is not a FatFs
 *   volume, neither a disk name of the devicetree nor an entry of
 *   CONFIG_FS_FATFS_CUSTOM_MOUNT_POINTS.
 * - Only the mass-storage class calls the operations of the front disk.
 * - pnp_drive_lend() and pnp_drive_withdraw() block, on a card for seconds.
 *   They are called from preemptible threads, as the card library's calls
 *   are: the SD stack waits for a busy card without yielding.
 * - Never call pnp_drive_lend() or pnp_drive_withdraw() while holding the
 *   card's owner token (pnp_card_take()). A lend waits for the token while it
 *   holds the drive, so such a call and a lend of another thread would wait
 *   for each other, and a lend would wait for its caller's own token.
 *
 * Every function is called from a thread, not from an interrupt.
 *
 * Available with CONFIG_PNP_DRIVE.
 */

#ifndef PLUGNPWN_DRIVE_H_
#define PLUGNPWN_DRIVE_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_drive Front disk of the card
 * @{
 */

/**
 * What the front disk has seen of the host.
 *
 * A call of the host is a call of the status, read, write or control operation
 * of the front disk, except the control commands CTRL_INIT and CTRL_DEINIT,
 * which the mass-storage class never makes. Each call counts once, as answered
 * or as refused. The counts wrap at 2^32.
 */
struct pnp_drive_activity {
	/** Calls made while the drive was lent, except the status calls counted as refused. */
	uint32_t answered;
	/**
	 * Calls refused: every call while the drive was withdrawn, and each status call while it
	 * was lent that found the card not ready. A refused status call answers that there is no
	 * medium.
	 */
	uint32_t refused;
	/** Uptime in milliseconds at the end of the last read or write call; 0 before the first. */
	int64_t last_io_ms;
};

/**
 * @brief Register the front disk, withdrawn.
 *
 * @retval 0 The front disk is registered under CONFIG_PNP_DRIVE_NAME.
 * @retval -EALREADY An earlier call registered it.
 * @retval -EINVAL The disk access layer refused the registration: a disk of
 *         that name is registered already.
 */
int pnp_drive_init(void);

/**
 * @brief Lend the card to the host.
 *
 * Takes the card's owner token from the card library, waiting for it at most
 * @p take, and initialises the card's disk with pnp_card_disk_init(), which
 * tries a card that is there once more when its initialisation failed
 * quickly. Then requires the card to report itself ready and both of its
 * size queries, the sector count and the sector size, to succeed, keeps the
 * two sizes for the host, and marks the drive lent.
 * A failure after the initialisation ends the reference that the
 * initialisation took with a forced release of the card's disk, and gives the
 * token back: the drive stays withdrawn, and the card is as before the call.
 *
 * The call holds the drive while it waits for the token and while it
 * initialises the card, so a lend or a withdraw of another thread waits until
 * the call ends.
 *
 * Each lend initialises the card afresh, since each withdraw releases it.
 *
 * @param take How long to wait for the card's token. It bounds only that
 *        wait: not the initialisation of the card that follows, and not the
 *        wait for a lend or a withdraw that another thread has begun already.
 *
 * @retval 0 The drive is lent.
 * @retval -EPERM pnp_drive_init() has not registered the front disk.
 * @retval -EALREADY The drive is lent already.
 * @retval -EBUSY Another owner holds the card and @p take is K_NO_WAIT.
 * @retval -EAGAIN Another owner still held the card when @p take passed.
 * @retval -ENODEV The card is missing, or it initialised and then did not
 *         report itself ready.
 * @retval -errno Another error: that of the last try of the card's
 *         initialisation, or that of a size query.
 */
int pnp_drive_lend(k_timeout_t take);

/**
 * @brief Withdraw the card from the host.
 *
 * Waits for the host's call in flight, marks the drive withdrawn, so that the
 * front disk refuses every later call of the host, then syncs the card, ends
 * the front disk's reference to the card with a forced release of the card's
 * disk and gives the token back to the card library. The front disk held the
 * card's only reference, so none is left whatever the card's driver returns,
 * and the next user initialises the card afresh. Whatever the sync and the
 * release return, the call ends with the drive withdrawn and the token given
 * back.
 *
 * When no lend runs in another thread, the call waits only for the card, in
 * three parts, in this order. On a card of the SD stack:
 * - the host's call in flight, if one runs: a read or a write takes up to
 *   1 + CONFIG_SD_DATA_RETRIES tries of the SD host, each within that host's
 *   own limits, then at most one wait of the SD stack for the card to be
 *   ready, and after a failed write a query of the blocks written; a sync
 *   takes one such wait; a status call reads the card detect: through a
 *   debounce filter, as on the PlugnPwn board, that read takes up to the
 *   filter's debounce time and about a millisecond more, at 10000 ticks a
 *   second, when it finds the line changed;
 * - the sync: one more such wait;
 * - the release: one more such wait, then the SD host's power-off.
 *
 * A read or a write takes that time once only if its buffer meets
 * CONFIG_SDHC_BUFFER_ALIGNMENT, as every buffer does at an alignment of 1:
 * the SD stack moves any other buffer in pieces, through a buffer of its
 * own, and each piece can take as long.
 *
 * Each wait of the SD stack for the card lasts up to CONFIG_SD_DATA_TIMEOUT,
 * plus the time of the status queries that it makes. A withdraw that comes
 * while a lend of another thread waits for the card's token or initialises
 * the card waits as long, then withdraws the drive that the lend lent, or
 * finds it withdrawn if the lend failed. The initialisation takes one try,
 * and a second only after a first that failed in less than
 * CONFIG_PNP_CARD_INIT_RETRY_MS with the card there.
 *
 * A withdraw during a command of the host is accepted. The host then sees:
 * - for a READ(10), the rest of the transfer ends with GOOD status and a
 *   residue, without sense data;
 * - a WRITE(10) fails with MEDIUM ERROR, and the buffers of it that reached
 *   the card before the withdraw, the one in flight among them, stay written;
 * - a host that asked to keep the medium (PREVENT ALLOW MEDIUM REMOVAL, which
 *   the front disk does not see) may lose writes that it had cached.
 *
 * A caller that wants to avoid the first two outcomes calls
 * pnp_drive_wait_quiet() first. Whether to take the third risk is the
 * caller's decision.
 *
 * @retval 0 The drive is withdrawn.
 * @retval -EALREADY The drive was withdrawn already; nothing changed.
 * @retval -errno The first error of the card's sync or release; the drive is
 *         withdrawn and the token given back all the same. The disk access
 *         layer reports no error of the driver for a forced release.
 */
int pnp_drive_withdraw(void);

/**
 * @brief Wait until the host has made no read or write call for a while.
 *
 * The quiet time counts from this call at the earliest and starts again at
 * the end of each read or write call of the host and at the sync call or
 * status call that closes a write command; a read or write in progress keeps
 * it from ending. A write command of several buffers keeps it from ending as
 * well, from the end of its first write call that reaches the card until the
 * host's next sync call or status call: the mass-storage class makes one
 * write call per buffer and waits for the host between two of them, syncs
 * after the last buffer of a write command and after a failed write, and
 * begins every command that reaches the disk with a status call. @p limit
 * covers a host that stops in the middle of a write command.
 *
 * The class makes no call at the end of a read command, so a read command of
 * several buffers is not covered this way: @p quiet must be longer than the
 * longest gap between two read calls of one command of the host, or the wait
 * can end inside a READ(10).
 *
 * A 0 does not prove that the host has nothing left to write: what it still
 * holds in its cache, and its commands that never reach the disk, such as
 * START STOP UNIT and PREVENT ALLOW MEDIUM REMOVAL, are not seen here.
 *
 * @param quiet How long the host must have made no read or write call.
 * @param limit How long to wait at most.
 *
 * @retval 0 The host made no read or write call for @p quiet, and no write
 *         command of it is open.
 * @retval -EAGAIN @p limit passed first.
 */
int pnp_drive_wait_quiet(k_timeout_t quiet, k_timeout_t limit);

/**
 * @brief Wait until the host has seen the medium go.
 *
 * Returns once, since the last withdraw, the front disk has refused a status
 * call of the host: the host polled and was told that there is no medium. A
 * refused read, write or control call does not count, since the
 * mass-storage class also makes those within a command, where they tell the
 * host nothing about the medium. Returns 0 at once if the drive was never
 * withdrawn.
 *
 * The mass-storage class reports no UNIT ATTENTION when a medium changes.
 * Called before the next lend, this wait is meant to make the drive return as
 * changed: a host that saw the medium go is expected to take its return as a
 * new medium, which is not yet verified on hosts.
 *
 * A host that ejected the medium itself is another case. The class answers
 * its TEST UNIT READY, READ CAPACITY, READ(10) and WRITE(10) with "no medium"
 * without calling the front disk, also after a lend, until that host loads
 * the medium again, resets the mass-storage function or configures the
 * device again, or the USB device is presented to it again. Only its
 * READ FORMAT CAPACITIES still reaches the front disk, through the status
 * operation. If none comes, the wait ends with -EAGAIN, and the caller
 * presents the USB device again; if one comes, the wait ends with 0, so a 0
 * does not prove that such a host will see the medium after the lend.
 *
 * @param limit How long to wait at most.
 *
 * @retval 0 The host has been told that there is no medium, or the drive was
 *         never withdrawn.
 * @retval -EAGAIN @p limit passed first.
 */
int pnp_drive_wait_seen(k_timeout_t limit);

/**
 * @brief Tell whether the drive is lent.
 *
 * @retval true The drive is lent: the host has the card.
 * @retval false The drive is withdrawn, or not registered.
 */
bool pnp_drive_is_lent(void);

/**
 * @brief Get what the front disk has seen of the host so far.
 *
 * A NULL @p out breaks the contract. With the default run-time checks
 * (CONFIG_RUNTIME_ERROR_CHECKS) the call then returns at once.
 *
 * @param[out] out The counts of the host's calls and the time of its last read
 *             or write.
 */
void pnp_drive_activity(struct pnp_drive_activity *out);

/**
 * @brief Wait for the next call of the host.
 *
 * Returns once the front disk has answered or refused a call of the host after
 * this wait began.
 *
 * @param timeout How long to wait at most.
 *
 * @retval 0 The host made a call.
 * @retval -EAGAIN @p timeout passed first.
 */
int pnp_drive_wait_activity(k_timeout_t timeout);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_DRIVE_H_ */
