/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The counting disk of the mass storage image.
 *
 * The disk that the drive function presents, registered under
 * CONFIG_PNP_USB_DEVICE_DISK in front of the card's disk,
 * CONFIG_BRINGUP_USB_DRIVE_CARD. It passes every call on to the card's disk
 * but the init and the control calls that initialise and release, which it
 * answers itself: the card's one reference is the image's. It counts and
 * times the reads, the writes and the syncs, and counts every call that the
 * card's disk answers with an error.
 */

#ifndef PLUGNPWN_BRINGUP_USB_DRIVE_COUNTING_DISK_H_
#define PLUGNPWN_BRINGUP_USB_DRIVE_COUNTING_DISK_H_

#include <stdint.h>

#include <zephyr/kernel.h>

/** What the counting disk has counted since the start or the last reset. */
struct counting_disk_counts {
	/** Read calls. */
	uint32_t reads;
	/** Sectors that the read calls asked for. */
	uint32_t read_sectors;
	/** Write calls. */
	uint32_t writes;
	/** Sectors that the write calls asked for. */
	uint32_t write_sectors;
	/** Fewest sectors of one write call; 0 before the first. */
	uint32_t write_min;
	/** Most sectors of one write call; 0 before the first. */
	uint32_t write_max;
	/** Sync calls. */
	uint32_t syncs;
	/** Calls that the card's disk answered with an error, of every kind. */
	uint32_t errors;
	/** Longest read call, in microseconds. */
	uint32_t read_max_us;
	/** Longest write call, in microseconds. */
	uint32_t write_max_us;
	/** Longest sync call, in microseconds. */
	uint32_t sync_max_us;
	/**
	 * Longest time from the end of a read or write call to the start of the
	 * next, in microseconds, counted only where no command block came
	 * between the two.
	 */
	uint32_t gap_max_us;
};

/**
 * @brief Register the counting disk, and hear of each command block of the host.
 *
 * Sets the device library's storage listener, which ends a gap at each
 * command block and finds the class's thread. Call once, before the drive is
 * presented.
 *
 * @retval 0 The disk is registered.
 * @retval -EINVAL A disk of the same name is registered already.
 */
int counting_disk_register(void);

/**
 * @brief Read the counts and the times, as one call left them.
 *
 * @param[out] out The counts and the times.
 */
void counting_disk_counts_get(struct counting_disk_counts *out);

/**
 * @brief Set every count and time to zero.
 *
 * No gap is counted from the last read or write call to the next.
 */
void counting_disk_reset(void);

/**
 * @brief Tell which thread is the mass storage class's.
 *
 * @return The thread in which the storage listener heard of a command block,
 *         or NULL before the first one.
 */
k_tid_t counting_disk_class_thread(void);

#endif /* PLUGNPWN_BRINGUP_USB_DRIVE_COUNTING_DISK_H_ */
