/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Builds the button's driver, with its sample in RAM, into an image of the board, and reports
 * whether the device is ready.
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/printk.h>

int main(void)
{
	const struct device *button = DEVICE_DT_GET(DT_NODELABEL(bootsel_button));

	printk("bootsel button: %s\n", device_is_ready(button) ? "ready" : "not ready");

	return 0;
}
