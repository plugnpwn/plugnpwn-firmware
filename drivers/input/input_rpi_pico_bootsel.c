/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * BOOTSEL button of the Raspberry Pi Pico series: the button on the flash chip-select pad. Zephyr
 * has no GPIO controller for this pad, and the pad raises no interrupt for the button, so the
 * driver samples it from the system work queue, debounces the samples and reports each press and
 * release as a key event. The sample itself is in input_rpi_pico_bootsel_window.c.
 */

#define DT_DRV_COMPAT raspberrypi_pico_bootsel

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include "input_rpi_pico_bootsel.h"

LOG_MODULE_REGISTER(input_rpi_pico_bootsel, CONFIG_INPUT_LOG_LEVEL);

/* Levels of the line: low while the button is pressed */
#define LEVEL_LOW  0
#define LEVEL_HIGH 1

/* No candidate: the last sample showed the reported level */
#define NO_CANDIDATE (-1)

struct rpi_pico_bootsel_config {
	uint32_t poll_period_ms;
	uint32_t debounce_down_ms;
	uint32_t debounce_up_ms;
	uint16_t code;
};

struct rpi_pico_bootsel_data {
	const struct device *dev;
	struct k_work_delayable work;
	/* Uptime in ticks of the candidate's first sample */
	int64_t candidate_tick;
	/* Set while suspended: a poll run that sees it schedules no other */
	atomic_t suspended;
	/* Samples skipped in a row, counted until they last longer than a second */
	uint32_t busy_count;
	/* The reported level */
	int level;
	/* A level other than the reported one, sampled without a break since candidate_tick */
	int candidate;
};

static void rpi_pico_bootsel_debounce(const struct device *dev, int level)
{
	const struct rpi_pico_bootsel_config *config = dev->config;
	struct rpi_pico_bootsel_data *data = dev->data;
	int64_t now = k_uptime_ticks();
	uint32_t debounce_ms;

	if (level == data->level) {
		data->candidate = NO_CANDIDATE;
		return;
	}

	if (level != data->candidate) {
		data->candidate = level;
		data->candidate_tick = now;
		return;
	}

	debounce_ms = (level == LEVEL_LOW) ? config->debounce_down_ms : config->debounce_up_ms;
	if ((now - data->candidate_tick) < (int64_t)k_ms_to_ticks_ceil64(debounce_ms)) {
		return;
	}

	/*
	 * A full event queue drops the event, and the input subsystem logs that itself: keep the
	 * reported level and the candidate, so that the next sample reports the change again.
	 */
	if (input_report_key(dev, config->code, level == LEVEL_LOW, true, K_FOREVER) < 0) {
		return;
	}

	data->level = level;
	data->candidate = NO_CANDIDATE;
}

static void rpi_pico_bootsel_busy(const struct device *dev)
{
	const struct rpi_pico_bootsel_config *config = dev->config;
	struct rpi_pico_bootsel_data *data = dev->data;
	/* The most skipped samples in a row that last no longer than a second */
	uint32_t limit = MSEC_PER_SEC / config->poll_period_ms;

	LOG_DBG("%s: sample skipped, the flash chip select was busy", dev->name);

	if (data->busy_count > limit) {
		return;
	}

	data->busy_count++;
	if (data->busy_count > limit) {
		LOG_WRN("%s: no sample for more than a second, the flash chip select stays busy",
			dev->name);
	}
}

static void rpi_pico_bootsel_poll(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct rpi_pico_bootsel_data *data =
		CONTAINER_OF(dwork, struct rpi_pico_bootsel_data, work);
	const struct device *dev = data->dev;
	const struct rpi_pico_bootsel_config *config = dev->config;
	int sample;
	int level;

	if (atomic_get(&data->suspended) != 0) {
		return;
	}

	sample = rpi_pico_bootsel_sample();
	if (sample < 0) {
		rpi_pico_bootsel_busy(dev);
	} else {
		/* Whether the sample waited for a flash access does not matter here */
		data->busy_count = 0U;
		level = ((sample & RPI_PICO_BOOTSEL_SAMPLE_HIGH) != 0) ? LEVEL_HIGH : LEVEL_LOW;
		rpi_pico_bootsel_debounce(dev, level);
	}

	/* A callback of the report, or an interrupt, may have suspended the device meanwhile */
	if (atomic_get(&data->suspended) == 0) {
		/* With a delay, scheduling always succeeds */
		(void)k_work_reschedule(dwork, K_MSEC(config->poll_period_ms));
	}
}

static int rpi_pico_bootsel_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct rpi_pico_bootsel_config *config = dev->config;
	struct rpi_pico_bootsel_data *data = dev->data;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		atomic_set(&data->suspended, 1);
		/*
		 * No wait for a run in progress: the idle thread suspends devices, and a run that
		 * sees the flag schedules no other.
		 */
		(void)k_work_cancel_delayable(&data->work);
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		/* The reported level stays, so a change made while suspended is reported */
		data->candidate = NO_CANDIDATE;
		atomic_set(&data->suspended, 0);
		/* With a delay, scheduling always succeeds */
		(void)k_work_reschedule(&data->work, K_MSEC(config->poll_period_ms));
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int rpi_pico_bootsel_init(const struct device *dev)
{
	struct rpi_pico_bootsel_data *data = dev->data;
	int ret;

	ret = rpi_pico_bootsel_pad_check();
	if (ret < 0) {
		LOG_ERR("%s: the flash chip-select pad is not set up for the button", dev->name);
		return ret;
	}

	data->dev = dev;
	data->level = LEVEL_HIGH;
	data->candidate = NO_CANDIDATE;
	/* Nothing polls until the device is resumed */
	atomic_set(&data->suspended, 1);
	k_work_init_delayable(&data->work, rpi_pico_bootsel_poll);

	return pm_device_driver_init(dev, rpi_pico_bootsel_pm_action);
}

#define RPI_PICO_BOOTSEL_INIT(inst)                                                                \
	BUILD_ASSERT(2 * DT_INST_PROP(inst, poll_period_ms) <=                                     \
			     DT_INST_PROP(inst, debounce_down_ms),                                 \
		     "debounce-down-ms must be at least twice poll-period-ms");                    \
	BUILD_ASSERT(2 * DT_INST_PROP(inst, poll_period_ms) <= DT_INST_PROP(inst, debounce_up_ms), \
		     "debounce-up-ms must be at least twice poll-period-ms");                      \
                                                                                                   \
	static const struct rpi_pico_bootsel_config rpi_pico_bootsel_config_##inst = {             \
		.poll_period_ms = DT_INST_PROP(inst, poll_period_ms),                              \
		.debounce_down_ms = DT_INST_PROP(inst, debounce_down_ms),                          \
		.debounce_up_ms = DT_INST_PROP(inst, debounce_up_ms),                              \
		.code = DT_INST_PROP(inst, zephyr_code),                                           \
	};                                                                                         \
                                                                                                   \
	static struct rpi_pico_bootsel_data rpi_pico_bootsel_data_##inst;                          \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(inst, rpi_pico_bootsel_pm_action);                                \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, rpi_pico_bootsel_init, PM_DEVICE_DT_INST_GET(inst),            \
			      &rpi_pico_bootsel_data_##inst, &rpi_pico_bootsel_config_##inst,      \
			      POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(RPI_PICO_BOOTSEL_INIT)
