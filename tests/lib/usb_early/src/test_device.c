/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>

#include "test_device.h"

/* The library raises the default stack of the controller driver's thread. */
#ifdef CONFIG_UDC_VIRTUAL
BUILD_ASSERT(CONFIG_UDC_VIRTUAL_STACK_SIZE >= 1024, "the driver thread's stack is too small");
#endif
#ifdef CONFIG_UDC_RPI_PICO
BUILD_ASSERT(CONFIG_UDC_RPI_PICO_STACK_SIZE >= 1024, "the driver thread's stack is too small");
#endif

/* The one instance of the loopback class, by the name the class gives it. */
#define LOOPBACK_INSTANCE "loopback_0"

/* The value of the only configuration: the stack numbers them from 1 as they are added. */
#define FS_CONFIG_VALUE 1U

/* One unit load, in units of 2 mA. */
#define MAX_POWER_2MA 50U

/* No IDs yet: a descriptor that the host reads must carry those of the registration. */
USBD_DEVICE_DEFINE(test_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), 0x0000, 0x0000);

USBD_DESC_LANG_DEFINE(test_lang);
USBD_DESC_MANUFACTURER_DEFINE(test_mfr, "PlugnPwn");
USBD_DESC_PRODUCT_DEFINE(test_product, "PlugnPwn early connect test");

/* Bus powered and without remote wake-up: no attribute bit, and no configuration string. */
USBD_CONFIGURATION_DEFINE(test_fs_config, 0, MAX_POWER_2MA, NULL);

struct usbd_context *test_device_usbd(void)
{
	return &test_usbd;
}

int test_device_register(void)
{
	struct usbd_desc_node *const strings[] = {&test_lang, &test_mfr, &test_product};
	int err;

	ARRAY_FOR_EACH(strings, i) {
		err = usbd_add_descriptor(&test_usbd, strings[i]);
		if (err != 0) {
			return err;
		}
	}

	err = usbd_add_configuration(&test_usbd, USBD_SPEED_FS, &test_fs_config);
	if (err != 0) {
		return err;
	}

	err = usbd_register_class(&test_usbd, LOOPBACK_INSTANCE, USBD_SPEED_FS, FS_CONFIG_VALUE);
	if (err != 0) {
		return err;
	}

	/*
	 * 0, 0, 0: the interface describes the function. The stack's default
	 * announces an interface association, which the loopback function has not.
	 */
	err = usbd_device_set_code_triple(&test_usbd, USBD_SPEED_FS, 0, 0, 0);
	if (err != 0) {
		return err;
	}

	err = usbd_device_set_vid(&test_usbd, TEST_DEVICE_VID);
	if (err != 0) {
		return err;
	}

	return usbd_device_set_pid(&test_usbd, TEST_DEVICE_PID);
}
