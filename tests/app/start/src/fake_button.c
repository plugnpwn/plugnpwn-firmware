/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>

#include "fake_button.h"

#define DT_DRV_COMPAT vnd_test_button

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

/* As the board's button reports: the key INPUT_KEY_0, each event a report of its own. */
static void report(int value)
{
	(void)input_report_key(DEVICE_DT_INST_GET(0), INPUT_KEY_0, value, true, K_FOREVER);
}

void fake_button_press(void)
{
	report(1);
}

void fake_button_release(void)
{
	report(0);
}
