/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Suspend and resume, from the test thread and from a callback of the device's own report, and
 * in the middle of a press, whose debounce time starts again after RESUME. While one node is
 * suspended the nodes do not take turns, so these cases check each report against the samples
 * of both nodes.
 */

#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include "harness.h"

/* Time without a sample that shows the poll stopped */
#define QUIET_MS 100U

static int suspend_ret[NODES];
static atomic_t suspended_count;

static void run_all(enum pm_device_action action)
{
	for (int n = 0; n < NODES; n++) {
		zassert_ok(pm_device_action_run(nodes[n].dev, action), "%s: action %d failed",
			   nodes[n].dev->name, action);
	}
}

/* Each node suspends itself in the callback of its own press */
static void suspend_on_press(int node, int32_t value)
{
	if (value == 1) {
		suspend_ret[node] = pm_device_action_run(nodes[node].dev, PM_DEVICE_ACTION_SUSPEND);
		(void)atomic_inc(&suspended_count);
	}
}

ZTEST(bootsel_pm, test_7a_suspend_resume)
{
	uint32_t taken;
	int64_t resumed;
	int64_t released;

	for (int n = 0; n < NODES; n++) {
		zassert_true(device_is_ready(nodes[n].dev), "%s not ready", nodes[n].dev->name);
	}

	run_all(PM_DEVICE_ACTION_SUSPEND);
	taken = samples_taken();
	k_sleep(K_MSEC(QUIET_MS));
	zassert_equal(samples_taken(), taken, "the window was called while suspended");

	/* A press made while suspended */
	line_set(LINE_LOW);
	k_sleep(K_MSEC(10));
	resumed = k_uptime_ticks();
	run_all(PM_DEVICE_ACTION_RESUME);

	sleep_until(resumed, 2U * POLL_MS);
	zassert_true(samples_taken() > taken, "no sample after RESUME");

	/* Reported once stable: the run begins with the first sample after RESUME */
	sleep_until(resumed, DOWN_MAX_MS + 4U * POLL_MS);
	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 1U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		expect_report(n, 0U, 1, resumed, POLL_MS + nodes[n].down_ms,
			      nodes[n].down_ms + 3U * POLL_MS);
	}

	released = k_uptime_ticks();
	line_set(LINE_HIGH);
	sleep_until(released, UP_MAX_MS + 4U * POLL_MS);
	for (int n = 0; n < NODES; n++) {
		expect_report(n, 1U, 0, released, nodes[n].up_ms, nodes[n].up_ms + 2U * POLL_MS);
	}

	check_stable();
}

ZTEST(bootsel_pm, test_7b_suspend_in_callback)
{
	uint32_t taken;
	int64_t pressed;
	int64_t resumed;

	atomic_clear(&suspended_count);
	report_hook = suspend_on_press;

	pressed = k_uptime_ticks();
	line_set(LINE_LOW);
	sleep_until(pressed, DOWN_MAX_MS + 4U * POLL_MS);
	report_hook = NULL;

	zassert_equal(atomic_get(&suspended_count), NODES, "%d nodes suspended",
		      (int)atomic_get(&suspended_count));
	for (int n = 0; n < NODES; n++) {
		zassert_ok(suspend_ret[n], "%s: SUSPEND in the callback failed",
			   nodes[n].dev->name);
		zassert_equal(report_count(n), 1U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
	}

	taken = samples_taken();
	k_sleep(K_MSEC(QUIET_MS));
	zassert_equal(samples_taken(), taken, "the window was called after the nodes suspended");

	/* RESUME starts the poll again, and the release made meanwhile is reported */
	line_set(LINE_HIGH);
	resumed = k_uptime_ticks();
	run_all(PM_DEVICE_ACTION_RESUME);
	sleep_until(resumed, UP_MAX_MS + 4U * POLL_MS);

	zassert_true(samples_taken() > taken, "no sample after RESUME");
	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 2U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		expect_report(n, 1U, 0, resumed, POLL_MS + nodes[n].up_ms,
			      nodes[n].up_ms + 3U * POLL_MS);
	}

	check_stable();
}

ZTEST(bootsel_pm, test_7c_suspend_during_run)
{
	int64_t resumed;
	int64_t released;

	/* A press that has begun, but is not yet stable, when the nodes suspend */
	line_set(LINE_LOW);
	k_sleep(K_MSEC(POLL_MS + 1U));
	run_all(PM_DEVICE_ACTION_SUSPEND);
	zassert_true(case_samples(LINE_LOW) >= NODES, "%u samples of the press before SUSPEND",
		     case_samples(LINE_LOW));
	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 0U, "%s reported before SUSPEND",
			      nodes[n].dev->name);
	}

	k_sleep(K_MSEC(QUIET_MS));
	resumed = k_uptime_ticks();
	run_all(PM_DEVICE_ACTION_RESUME);
	sleep_until(resumed, DOWN_MAX_MS + 4U * POLL_MS);

	/* The samples before SUSPEND do not count: the press needs a full run after RESUME */
	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 1U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		expect_report(n, 0U, 1, resumed, POLL_MS + nodes[n].down_ms,
			      nodes[n].down_ms + 3U * POLL_MS);
	}

	released = k_uptime_ticks();
	line_set(LINE_HIGH);
	sleep_until(released, UP_MAX_MS + 4U * POLL_MS);
	for (int n = 0; n < NODES; n++) {
		expect_report(n, 1U, 0, released, nodes[n].up_ms, nodes[n].up_ms + 2U * POLL_MS);
	}

	check_stable();
}

ZTEST_SUITE(bootsel_pm, NULL, NULL, NULL, NULL, NULL);
