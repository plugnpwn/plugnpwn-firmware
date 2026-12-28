/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * A GPIO controller with one input line, pin 0, whose level is the debounced logical level of
 * another GPIO line. Configuring pin 0 configures the other line as an input, with the line's own
 * flags, and takes one sample of it as the accepted level. From then on each read samples the
 * line. A sample at the accepted level is returned at once; a change counts only once the line has
 * held it for the debounce time, which a read from a caller that can sleep confirms by sampling
 * the line at least a millisecond apart. A read from a caller that cannot sleep returns the
 * accepted level, or the line's error when its read fails, and a configuration from one is
 * refused. The driver has no timer and no thread: it samples the line only when pin 0 is
 * configured or read, and a read without a change costs one sample.
 */

#define DT_DRV_COMPAT plugnpwn_gpio_debounce

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/gpio/gpio_utils.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(gpio_pnp_debounce, CONFIG_GPIO_LOG_LEVEL);

/*
 * The instance's state in one word, so that a reader that does not take the mutex sees the
 * accepted level and whether pin 0 is configured together.
 */
#define STATE_LEVEL      BIT(0)
#define STATE_CONFIGURED BIT(1)

struct gpio_pnp_debounce_config {
	/* First: the GPIO layer reads the port's pin mask here */
	struct gpio_driver_config common;
	/* The line that is read, with its own flags */
	struct gpio_dt_spec input;
	uint32_t debounce_ms;
};

struct gpio_pnp_debounce_data {
	/* First: the GPIO layer keeps the inversion of an active-low pin 0 here */
	struct gpio_driver_data common;
	/* Held by a configuration and by a confirmation, so that only one runs at a time */
	struct k_mutex lock;
	/* STATE_CONFIGURED once pin 0 is configured, with the accepted level in STATE_LEVEL */
	atomic_t state;
};

static inline atomic_val_t state_of(int level)
{
	return (atomic_val_t)(STATE_CONFIGURED | ((level != 0) ? STATE_LEVEL : 0U));
}

static inline int level_of(atomic_val_t state)
{
	return ((state & STATE_LEVEL) != 0U) ? 1 : 0;
}

static int gpio_pnp_debounce_pin_configure(const struct device *dev, gpio_pin_t pin,
					   gpio_flags_t flags)
{
	const struct gpio_pnp_debounce_config *config = dev->config;
	struct gpio_pnp_debounce_data *data = dev->data;
	atomic_val_t state = 0;
	int ret;

	if (pin != 0U) {
		return -EINVAL;
	}

	/*
	 * An input only. The GPIO layer applies the inversion of an active-low pin 0 to what the
	 * driver returns, so GPIO_ACTIVE_LOW needs nothing here.
	 */
	if (((flags & GPIO_INPUT) == 0U) || ((flags & ~(GPIO_INPUT | GPIO_ACTIVE_LOW)) != 0U)) {
		return -ENOTSUP;
	}

	/* The configuration takes the mutex, which a caller that cannot sleep must not wait for */
	if (!k_can_yield()) {
		return -EWOULDBLOCK;
	}

	(void)k_mutex_lock(&data->lock, K_FOREVER);

	ret = gpio_pin_configure_dt(&config->input, GPIO_INPUT);
	if (ret == 0) {
		/* The first sample is the accepted level */
		ret = gpio_pin_get_dt(&config->input);
		if (ret >= 0) {
			state = state_of(ret);
			ret = 0;
		}
	}

	/* After a failure the line's state is unknown: pin 0 reads as not set up */
	(void)atomic_set(&data->state, state);

	(void)k_mutex_unlock(&data->lock);

	return ret;
}

/*
 * Under the instance's mutex: sample the line against the accepted level as it is now, since a
 * reader that held the mutex before may have accepted the level that this reader saw. While the
 * sample differs, sample again after a sleep of a millisecond. A sample at the accepted level ends
 * the confirmation as a glitch; once the line has differed for the debounce time, its level is the
 * accepted one. Returns the level that the call reports; the line's error, which leaves the
 * accepted level as it was; or -EIO when a configuration that failed in the meantime has left pin
 * 0 not set up.
 */
static int gpio_pnp_debounce_confirm(const struct device *dev)
{
	const struct gpio_pnp_debounce_config *config = dev->config;
	struct gpio_pnp_debounce_data *data = dev->data;
	const int64_t hold = (int64_t)k_ms_to_ticks_ceil64(config->debounce_ms);
	atomic_val_t state = atomic_get(&data->state);
	int64_t first;
	int64_t now;
	int level;

	if ((state & STATE_CONFIGURED) == 0U) {
		return -EIO;
	}

	level = gpio_pin_get_dt(&config->input);
	if ((level < 0) || (level == level_of(state))) {
		return level;
	}

	/*
	 * Taken after the first differing sample and before each later one, so that the time
	 * between the two uptimes is never longer than the time between the two samples.
	 */
	first = k_uptime_ticks();

	do {
		/*
		 * A sleep of a millisecond lasts at least one tick: with a tick longer than a
		 * millisecond the samples are a tick or more apart, and the debounce time is
		 * rounded up to them.
		 */
		(void)k_msleep(1);

		now = k_uptime_ticks();
		level = gpio_pin_get_dt(&config->input);
		if ((level < 0) || (level == level_of(state))) {
			return level;
		}
	} while ((now - first) < hold);

	(void)atomic_set(&data->state, state_of(level));

	return level;
}

static int gpio_pnp_debounce_port_get_raw(const struct device *dev, gpio_port_value_t *value)
{
	const struct gpio_pnp_debounce_config *config = dev->config;
	struct gpio_pnp_debounce_data *data = dev->data;
	atomic_val_t state = atomic_get(&data->state);
	int level;

	if ((state & STATE_CONFIGURED) == 0U) {
		/* Pin 0 is not configured, so the line may not be set up */
		return -EIO;
	}

	level = gpio_pin_get_dt(&config->input);
	if (level < 0) {
		return level;
	}

	if ((level != level_of(state)) && k_can_yield()) {
		(void)k_mutex_lock(&data->lock, K_FOREVER);
		level = gpio_pnp_debounce_confirm(dev);
		(void)k_mutex_unlock(&data->lock);

		if (level < 0) {
			return level;
		}
	} else {
		/* No change, or a caller that cannot sleep: the accepted level */
		level = level_of(state);
	}

	*value = (gpio_port_value_t)level;

	return 0;
}

/* An input only: the four output calls are refused */
static int gpio_pnp_debounce_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
						 gpio_port_value_t value)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(mask);
	ARG_UNUSED(value);

	return -ENOTSUP;
}

static int gpio_pnp_debounce_port_set_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

static int gpio_pnp_debounce_port_clear_bits_raw(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

static int gpio_pnp_debounce_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	return -ENOTSUP;
}

/* No interrupt calls: pin 0 has no interrupt */
static DEVICE_API(gpio, gpio_pnp_debounce_api) = {
	.pin_configure = gpio_pnp_debounce_pin_configure,
	.port_get_raw = gpio_pnp_debounce_port_get_raw,
	.port_set_masked_raw = gpio_pnp_debounce_port_set_masked_raw,
	.port_set_bits_raw = gpio_pnp_debounce_port_set_bits_raw,
	.port_clear_bits_raw = gpio_pnp_debounce_port_clear_bits_raw,
	.port_toggle_bits = gpio_pnp_debounce_port_toggle_bits,
};

static int gpio_pnp_debounce_init(const struct device *dev)
{
	const struct gpio_pnp_debounce_config *config = dev->config;
	struct gpio_pnp_debounce_data *data = dev->data;

	(void)k_mutex_init(&data->lock);

	/* The line itself stays as it is until pin 0 is configured */
	if (!gpio_is_ready_dt(&config->input)) {
		LOG_ERR_DEVICE_NOT_READY(config->input.port);
		return -ENODEV;
	}

	return 0;
}

/*
 * At the level and priority of the RP2350's GPIO port. A port that starts at an earlier level or
 * priority has started by then; so has one at the same level and priority, because input-gpios
 * makes the port a devicetree dependency of the node, and devices of one level and priority start
 * in the order of their dependencies. An instance whose port starts later fails its start. No
 * power management: the instance holds no hardware of its own.
 */
#define GPIO_PNP_DEBOUNCE_INIT(inst)                                                               \
	static const struct gpio_pnp_debounce_config gpio_pnp_debounce_config_##inst = {           \
		.common = GPIO_COMMON_CONFIG_FROM_DT_INST(inst),                                   \
		.input = GPIO_DT_SPEC_INST_GET(inst, input_gpios),                                 \
		.debounce_ms = DT_INST_PROP(inst, debounce_ms),                                    \
	};                                                                                         \
                                                                                                   \
	static struct gpio_pnp_debounce_data gpio_pnp_debounce_data_##inst;                        \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, gpio_pnp_debounce_init, NULL, &gpio_pnp_debounce_data_##inst,  \
			      &gpio_pnp_debounce_config_##inst, POST_KERNEL,                       \
			      CONFIG_GPIO_INIT_PRIORITY, &gpio_pnp_debounce_api);

DT_INST_FOREACH_STATUS_OKAY(GPIO_PNP_DEBOUNCE_INIT)
