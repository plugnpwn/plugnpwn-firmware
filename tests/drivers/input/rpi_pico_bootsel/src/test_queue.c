/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Thread mode with a full event queue. A callback on a device of the test holds the input thread,
 * the test fills the queue behind it, and the line goes low while the queue stays full, so that
 * every report of the press is dropped. Once the input thread runs again, the next sample of each
 * node reports the press, once.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "harness.h"

/* The longest the callback holds the input thread, should the case stop before letting it go */
#define HOLD_TIMEOUT K_SECONDS(5)

/* A device that only the test reports from */
static const struct device fake_dev;

static K_SEM_DEFINE(holding, 0, 1);
static K_SEM_DEFINE(let_go, 0, 1);
static atomic_t hold;
static atomic_t hold_result;

/* Holds the input thread in the first event of the fake device after hold is set */
static void on_fake(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(evt);
	ARG_UNUSED(user_data);

	if (atomic_cas(&hold, 1, 0)) {
		k_sem_give(&holding);
		atomic_set(&hold_result, k_sem_take(&let_go, HOLD_TIMEOUT));
	}
}

INPUT_CALLBACK_DEFINE(&fake_dev, on_fake, NULL);

static int report_fake(void)
{
	return input_report_key(&fake_dev, INPUT_KEY_A, 1, true, K_NO_WAIT);
}

ZTEST(bootsel_queue, test_9_full_queue)
{
	uint32_t queued;
	int64_t pressed;
	int64_t resumed;
	int64_t released;
	int ret = 0;

	for (int n = 0; n < NODES; n++) {
		zassert_true(device_is_ready(nodes[n].dev), "%s not ready", nodes[n].dev->name);
	}

	/* The input thread takes a first event and stays in its callback */
	atomic_set(&hold, 1);
	zassert_ok(report_fake(), "the first event was not queued");
	zassert_ok(k_sem_take(&holding, K_MSEC(100)), "the input thread did not take the event");

	/* Fill the queue: the line stays high, where both nodes start, so they report nothing */
	for (queued = 0U; queued <= CONFIG_INPUT_QUEUE_MAX_MSGS; queued++) {
		ret = report_fake();
		if (ret != 0) {
			break;
		}
	}
	zassert_equal(ret, -ENOMSG, "the queue took %u events", queued);
	zassert_equal(queued, CONFIG_INPUT_QUEUE_MAX_MSGS, "the queue took %u events", queued);

	/* Both debounce times end while the queue stays full: every report of the press is lost */
	pressed = k_uptime_ticks();
	line_set(LINE_LOW);
	sleep_until(pressed, DOWN_MAX_MS + 4U * POLL_MS);
	zassert_equal(report_fake(), -ENOMSG, "the queue did not stay full");

	resumed = k_uptime_ticks();
	k_sem_give(&let_go);
	sleep_until(resumed, 2U * POLL_MS);
	zassert_ok(atomic_get(&hold_result), "the callback let the input thread go on its own");

	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 1U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		/* At the first sample after the queue has room, sooner than a new debounce time */
		expect_report(n, 0U, 1, resumed, 0U, POLL_MS + 1U);
	}

	/* The press is the reported level now: the release follows as usual, once */
	released = k_uptime_ticks();
	line_set(LINE_HIGH);
	sleep_until(released, UP_MAX_MS + 4U * POLL_MS);
	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 2U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		expect_report(n, 1U, 0, released, nodes[n].up_ms, nodes[n].up_ms + 2U * POLL_MS);
	}
}

ZTEST_SUITE(bootsel_queue, NULL, NULL, NULL, NULL, NULL);
