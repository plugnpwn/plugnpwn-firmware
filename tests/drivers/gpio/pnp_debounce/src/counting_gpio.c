/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The suite's counting GPIO controller. The emulated controller never fails a read and keeps no
 * count of them; this one counts every read, so that a case sees how many samples the filter took,
 * and fails one chosen read, so that a case sees the filter pass the line's error on.
 */

#define DT_DRV_COMPAT vnd_test_counting_gpio

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "counting_gpio.h"

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "the suite has one counting controller");

struct counting_gpio_config {
	/* First: the GPIO layer reads the port's pin mask here */
	struct gpio_driver_config common;
};

struct counting_gpio_data {
	/* First: the GPIO layer keeps the port's inversion here */
	struct gpio_driver_data common;
};

/* The line's raw level; reads, numbered from 1, and configurations so far */
static atomic_t raw_level;
static atomic_t reads;
static atomic_t configures;
static atomic_t last_flags;

/* The number of the read that fails, 0 for none, and its error */
static atomic_t failing_read;
static atomic_t failing_error;

void counting_gpio_set_raw(int level)
{
	(void)atomic_set(&raw_level, (level != 0) ? 1 : 0);
}

uint32_t counting_gpio_reads(void)
{
	return (uint32_t)atomic_get(&reads);
}

uint32_t counting_gpio_configures(void)
{
	return (uint32_t)atomic_get(&configures);
}

gpio_flags_t counting_gpio_flags(void)
{
	return (gpio_flags_t)atomic_get(&last_flags);
}

void counting_gpio_fail_read(uint32_t nth, int error)
{
	(void)atomic_set(&failing_error, error);
	(void)atomic_set(&failing_read, (nth == 0U) ? 0 : (atomic_get(&reads) + (atomic_val_t)nth));
}

static int counting_gpio_pin_configure(const struct device *dev, gpio_pin_t pin, gpio_flags_t flags)
{
	ARG_UNUSED(dev);

	if (pin != 0U) {
		return -EINVAL;
	}

	(void)atomic_inc(&configures);
	(void)atomic_set(&last_flags, (atomic_val_t)flags);

	return 0;
}

static int counting_gpio_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	atomic_val_t read = atomic_inc(&reads) + 1;

	ARG_UNUSED(dev);

	if (read == atomic_get(&failing_read)) {
		return (int)atomic_get(&failing_error);
	}

	*value = (atomic_get(&raw_level) != 0) ? BIT(0) : 0U;

	return 0;
}

/* The filter never drives its line */
static int counting_gpio_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
					     gpio_port_value_t value)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(mask);
	ARG_UNUSED(value);

	return -ENOTSUP;
}

static int counting_gpio_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

static int counting_gpio_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

static int counting_gpio_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

static DEVICE_API(gpio, counting_gpio_api) = {
	.pin_configure = counting_gpio_pin_configure,
	.port_get_raw = counting_gpio_port_get_raw,
	.port_set_masked_raw = counting_gpio_port_set_masked_raw,
	.port_set_bits_raw = counting_gpio_port_set_bits_raw,
	.port_clear_bits_raw = counting_gpio_port_clear_bits_raw,
	.port_toggle_bits = counting_gpio_port_toggle_bits,
};

static const struct counting_gpio_config counting_gpio_config_0 = {
	.common = GPIO_COMMON_CONFIG_FROM_DT_INST(0),
};

static struct counting_gpio_data counting_gpio_data_0;

/* At the GPIO ports' priority: the devicetree's order starts it before its filter */
DEVICE_DT_INST_DEFINE(0, NULL, NULL, &counting_gpio_data_0, &counting_gpio_config_0, POST_KERNEL,
		      CONFIG_GPIO_INIT_PRIORITY, &counting_gpio_api);
