/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Lends the card in the board's microSD socket to the front disk, reads the card's size through
 * the front disk, withdraws it and prints the result. With the drive function, it then presents
 * the drive over the front disk with the card lent, gives the host time with it, withdraws the
 * card and removes the drive, and prints that result too.
 */

#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/drive.h>
#include <plugnpwn/usb_device.h>

/* A test pair of pid.codes, for private, in-house testing only. */
#define TEST_VID 0x1209U
#define TEST_PID 0x0001U

/* How long the host has the card through the drive. */
#define HOST_TIME_MS 10000

/* A string of the identity, without the terminating NUL. */
#define STR_TEXT(array) {.chars = (array), .len = ARRAY_SIZE(array) - 1U}

static const uint16_t manufacturer[] = u"Test";
static const uint16_t product[] = u"Test drive";
static const uint16_t serial[] = u"D0001";

static const struct pnp_usb_identity identity = {
	.vid = TEST_VID,
	.pid = TEST_PID,
	.manufacturer = STR_TEXT(manufacturer),
	.product = STR_TEXT(product),
	.serial = STR_TEXT(serial),
};

static const struct pnp_usb_drive_texts texts = {
	.vendor = "Test",
	.product = "Front disk",
	.revision = "0001",
};

/* The drive over the lent card for HOST_TIME_MS; the first error, or 0. */
static int present_drive(void)
{
	int err;
	int ret;

	err = pnp_usb_device_init();
	if (err == 0) {
		err = pnp_drive_lend(K_NO_WAIT);
	}

	if (err != 0) {
		return err;
	}

	err = pnp_usb_device_present(PNP_USB_FN_DRIVE, &identity, &texts);
	if (err == 0) {
		k_msleep(HOST_TIME_MS);
	}

	/* The withdraw ends the lend whatever it returns, and the removal waits for it. */
	ret = pnp_drive_withdraw();
	if (err == 0) {
		err = ret;
	}

	if (pnp_usb_device_functions() != 0U) {
		ret = pnp_usb_device_remove();
		if (err == 0) {
			err = ret;
		}
	}

	return err;
}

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

	if (IS_ENABLED(CONFIG_PNP_USB_DEVICE_DRIVE)) {
		printk("drive function: error %d\n", present_drive());
	}

	return 0;
}
