/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Lends the card in the board's microSD socket to the front disk, reads the card's size through
 * the front disk, withdraws it and prints the result.
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/printk.h>

#include <plugnpwn/drive.h>

int main(void)
{
	uint32_t count = 0U;
	int err;
	int ret;

	err = pnp_drive_init();
	if (err == 0) {
		err = pnp_drive_lend(K_NO_WAIT);
	}

	if (err == 0) {
		err = disk_access_ioctl(CONFIG_PNP_DRIVE_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &count);
		ret = pnp_drive_withdraw();
		if (err == 0) {
			err = ret;
		}
	}

	printk("drive: error %d, %u sectors\n", err, count);

	return 0;
}
