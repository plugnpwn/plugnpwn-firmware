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
 * host has the drive, the caller withdraws it and uses the card through the
 * card library.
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

#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_drive Front disk of the card
 * @{
 */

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
 * @p take, and initialises the card's disk. Then requires the card to report
 * itself ready and both of its size queries, the sector count and the sector
 * size, to succeed, keeps the two sizes for the host, and marks the drive lent.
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
 * @retval -errno Another error of the card's initialisation or of a size
 *         query.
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
 * When no lend runs in another thread, its wait is bounded by the card's own
 * limits: the host's call in flight, then the sync and the release, each
 * within the SD stack's data timeout. A withdraw that comes while a lend of
 * another thread waits for the card's token waits as long, then withdraws the
 * drive that the lend lent, or finds it withdrawn if the lend failed.
 *
 * A withdraw during a command of the host is accepted. The host then sees:
 * - for a READ(10), the rest of the transfer ends with GOOD status and a
 *   residue, without sense data;
 * - a WRITE(10) fails with MEDIUM ERROR;
 * - a host that asked to keep the medium (PREVENT ALLOW MEDIUM REMOVAL, which
 *   the front disk does not see) may lose writes that it had cached.
 *
 * @retval 0 The drive is withdrawn.
 * @retval -EALREADY The drive was withdrawn already; nothing changed.
 * @retval -errno The first error of the card's sync or release; the drive is
 *         withdrawn and the token given back all the same. The disk access
 *         layer reports no error of the driver for a forced release.
 */
int pnp_drive_withdraw(void);

/**
 * @brief Tell whether the drive is lent.
 *
 * @retval true The drive is lent: the host has the card.
 * @retval false The drive is withdrawn, or not registered.
 */
bool pnp_drive_is_lent(void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_DRIVE_H_ */
