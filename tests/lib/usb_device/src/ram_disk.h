/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's disk under the drive's name, CONFIG_PNP_USB_DEVICE_DISK: eight
 * sectors of 512 bytes in RAM, one READ (10) of the class's whole buffer, and
 * a status that a case sets.
 */

#ifndef TEST_LIB_USB_DEVICE_RAM_DISK_H_
#define TEST_LIB_USB_DEVICE_RAM_DISK_H_

#include <stdint.h>

#define RAM_DISK_SECTOR_SIZE  512U
#define RAM_DISK_SECTOR_COUNT 8U
#define RAM_DISK_SIZE         (RAM_DISK_SECTOR_SIZE * RAM_DISK_SECTOR_COUNT)

/* Registers the disk in the disk access layer. Once, before the drive is presented. */
int ram_disk_register(void);

/* What the disk reports as its status: DISK_STATUS_OK or DISK_STATUS_NOMEDIA. */
void ram_disk_set_status(int status);

/* Fills the disk with bytes that depend on their offset and on @p seed. */
void ram_disk_fill(uint8_t seed);

/* The disk's RAM_DISK_SIZE bytes. */
const uint8_t *ram_disk_data(void);

#endif /* TEST_LIB_USB_DEVICE_RAM_DISK_H_ */
