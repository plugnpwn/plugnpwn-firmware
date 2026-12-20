/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's disk under the drive's name, CONFIG_PNP_USB_DEVICE_DISK: eight
 * sectors of 512 bytes in RAM, one READ (10) of the class's whole buffer, and
 * a status that a case sets. A case may also make the disk three times as
 * large, make its reads and writes fail, and watch its calls.
 */

#ifndef TEST_LIB_USB_DEVICE_RAM_DISK_H_
#define TEST_LIB_USB_DEVICE_RAM_DISK_H_

#include <stdbool.h>
#include <stdint.h>

#define RAM_DISK_SECTOR_SIZE  512U
#define RAM_DISK_SECTOR_COUNT 8U
#define RAM_DISK_SIZE         (RAM_DISK_SECTOR_SIZE * RAM_DISK_SECTOR_COUNT)

/* The sectors of the large disk, and their bytes. */
#define RAM_DISK_LARGE_SECTOR_COUNT (3U * RAM_DISK_SECTOR_COUNT)
#define RAM_DISK_LARGE_SIZE         (RAM_DISK_SECTOR_SIZE * RAM_DISK_LARGE_SECTOR_COUNT)

/* What the observer hears: a read, a write, or a sync of the cache. */
#define RAM_DISK_OP_READ  'r'
#define RAM_DISK_OP_WRITE 'w'
#define RAM_DISK_OP_SYNC  's'

/* Registers the disk in the disk access layer. Once, before the drive is presented. */
int ram_disk_register(void);

/* What the disk reports as its status: DISK_STATUS_OK or DISK_STATUS_NOMEDIA. */
void ram_disk_set_status(int status);

/*
 * Gives the disk RAM_DISK_LARGE_SECTOR_COUNT sectors, or with @p large false
 * RAM_DISK_SECTOR_COUNT again.
 */
void ram_disk_set_large(bool large);

/*
 * Makes each read and write fail with -EIO while the status stays
 * DISK_STATUS_OK, as a medium that has gone bad does, or with @p failing false
 * succeed again.
 */
void ram_disk_set_failing(bool failing);

/*
 * Sets the function that hears of each read, write and cache sync of the disk,
 * failed or not, before the disk answers: with RAM_DISK_OP_READ,
 * RAM_DISK_OP_WRITE or RAM_DISK_OP_SYNC, in the thread that calls the disk.
 * NULL removes it.
 */
void ram_disk_set_observer(void (*observer)(char op));

/* Fills the large disk with bytes that depend on their offset and on @p seed. */
void ram_disk_fill(uint8_t seed);

/*
 * The RAM_DISK_LARGE_SIZE bytes of the large disk. A disk that is not large
 * is the first RAM_DISK_SIZE of them.
 */
const uint8_t *ram_disk_data(void);

#endif /* TEST_LIB_USB_DEVICE_RAM_DISK_H_ */
