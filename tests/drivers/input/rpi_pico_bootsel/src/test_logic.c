/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Debounce and reports: the line released from boot, a clean press, bounces, skipped samples
 * and the second node's own debounce times. The cases run in the order of their names; before
 * each, the harness sets the line high and waits until both nodes have reported released.
 */

#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "harness.h"

/* After the last edge of a script: the longest debounce, with room for four periods */
#define SETTLE_MS (UP_MAX_MS + 4U * POLL_MS)

static void expect_counts(size_t default_count, size_t custom_count)
{
	zassert_equal(report_count(DEFAULT_NODE), default_count, "%u reports from %s",
		      (unsigned int)report_count(DEFAULT_NODE), nodes[DEFAULT_NODE].dev->name);
	zassert_equal(report_count(CUSTOM_NODE), custom_count, "%u reports from %s",
		      (unsigned int)report_count(CUSTOM_NODE), nodes[CUSTOM_NODE].dev->name);
}

ZTEST(bootsel_logic, test_1_released_at_boot)
{
	for (int n = 0; n < NODES; n++) {
		zassert_true(device_is_ready(nodes[n].dev), "%s not ready", nodes[n].dev->name);
	}

	/* The line has been high since boot */
	sleep_until(0, 200U);

	expect_counts(0U, 0U);
	/* Both nodes sampled all along, one sample each per period of a little over 5 ms */
	zassert_true(samples_taken() >= 2U * (200U / (POLL_MS + 1U)), "%u samples in 200 ms",
		     samples_taken());
	check_reports();
}

ZTEST(bootsel_logic, test_2_clean_press)
{
	const struct edge script[] = {
		{0U, LINE_LOW},
		{100U, LINE_HIGH},
	};
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 100U + SETTLE_MS);
	check_reports();

	expect_counts(2U, 2U);
	for (int n = 0; n < NODES; n++) {
		/* The debounce time, a period for the first sample, and one period of margin */
		expect_report(n, 0U, 1, t0, nodes[n].down_ms, nodes[n].down_ms + 2U * POLL_MS);
		expect_report(n, 1U, 0, t0 + MS_TICKS(100U), nodes[n].up_ms,
			      nodes[n].up_ms + 2U * POLL_MS);
	}

	zassert_equal(report_get(DEFAULT_NODE, 0U)->code, INPUT_KEY_0);
	zassert_true(report_get(DEFAULT_NODE, 0U)->sync);
}

ZTEST(bootsel_logic, test_3a_short_pulse)
{
	/* Shorter than the default node's debounce-down-ms, longer than the custom node's */
	const struct edge script[] = {
		{0U, LINE_LOW},
		{15U, LINE_HIGH},
	};
	const struct node *custom = &nodes[CUSTOM_NODE];
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 15U + SETTLE_MS);
	check_reports();

	expect_counts(0U, 2U);
	expect_report(CUSTOM_NODE, 0U, 1, t0, custom->down_ms, custom->down_ms + 2U * POLL_MS);
	expect_report(CUSTOM_NODE, 1U, 0, t0 + MS_TICKS(15U), custom->up_ms,
		      custom->up_ms + 2U * POLL_MS);
}

ZTEST(bootsel_logic, test_3b_bounce_train)
{
	/* Edges 6 ms apart, more than a period, ending low: one press, after the last edge */
	const struct edge script[] = {
		{0U, LINE_LOW},   {6U, LINE_HIGH}, {12U, LINE_LOW},
		{18U, LINE_HIGH}, {24U, LINE_LOW}, {84U, LINE_HIGH},
	};
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 84U + SETTLE_MS);
	check_reports();

	expect_counts(2U, 2U);
	for (int n = 0; n < NODES; n++) {
		expect_report(n, 0U, 1, t0 + MS_TICKS(24U), nodes[n].down_ms,
			      nodes[n].down_ms + 2U * POLL_MS);
		expect_report(n, 1U, 0, t0 + MS_TICKS(84U), nodes[n].up_ms,
			      nodes[n].up_ms + 2U * POLL_MS);
	}
}

ZTEST(bootsel_logic, test_5a_busy_sample)
{
	/*
	 * The window skips the third sample of the low run, at which the custom node would report
	 * the press, and the fifth, at which the default node would.
	 */
	const struct edge script[] = {
		{0U, LINE_LOW},   {9U, LINE_BUSY}, {12U, LINE_LOW},
		{19U, LINE_BUSY}, {22U, LINE_LOW}, {100U, LINE_HIGH},
	};
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 100U + SETTLE_MS);
	check_reports();

	/* A skipped sample is no change */
	expect_counts(2U, 2U);
	for (int n = 0; n < NODES; n++) {
		const struct report *press = report_get(n, 0U);

		/* One period later than a clean press, at most */
		expect_report(n, 0U, 1, t0, nodes[n].down_ms, nodes[n].down_ms + 3U * POLL_MS);
		zassert_equal(sample_result(press->sample - 2U), LINE_BUSY,
			      "%s: the skipped sample was not the one that would report",
			      nodes[n].dev->name);
		expect_report(n, 1U, 0, t0 + MS_TICKS(100U), nodes[n].up_ms,
			      nodes[n].up_ms + 2U * POLL_MS);
	}
}

ZTEST(bootsel_logic, test_5b_busy_second)
{
	/* Every sample skipped for 1.1 s: each node logs one warning, left to the output */
	const struct edge script[] = {
		{0U, LINE_BUSY},
		{1100U, LINE_HIGH},
	};
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 1100U + SETTLE_MS);
	check_reports();

	expect_counts(0U, 0U);
	zassert_true(case_samples(LINE_BUSY) > 2U * (MSEC_PER_SEC / POLL_MS),
		     "%u samples skipped, not more than a second of them", case_samples(LINE_BUSY));
}

ZTEST(bootsel_logic, test_6_second_node)
{
	/*
	 * A press with a 28 ms high gap: longer than the default node's debounce-up-ms, shorter
	 * than the custom node's.
	 */
	const struct edge script[] = {
		{0U, LINE_LOW},
		{40U, LINE_HIGH},
		{68U, LINE_LOW},
		{140U, LINE_HIGH},
	};
	const struct node *def = &nodes[DEFAULT_NODE];
	const struct node *custom = &nodes[CUSTOM_NODE];
	int64_t t0;

	t0 = line_script(script, ARRAY_SIZE(script));
	sleep_until(t0, 140U + SETTLE_MS);
	check_reports();

	expect_counts(4U, 2U);

	/* A press after at least 10 ms, a release after at least 31 ms, and none in the gap */
	expect_report(CUSTOM_NODE, 0U, 1, t0, custom->down_ms, custom->down_ms + 2U * POLL_MS);
	expect_report(CUSTOM_NODE, 1U, 0, t0 + MS_TICKS(140U), custom->up_ms,
		      custom->up_ms + 2U * POLL_MS);

	expect_report(DEFAULT_NODE, 0U, 1, t0, def->down_ms, def->down_ms + 2U * POLL_MS);
	expect_report(DEFAULT_NODE, 1U, 0, t0 + MS_TICKS(40U), def->up_ms,
		      def->up_ms + 2U * POLL_MS);
	expect_report(DEFAULT_NODE, 2U, 1, t0 + MS_TICKS(68U), def->down_ms,
		      def->down_ms + 2U * POLL_MS);
	expect_report(DEFAULT_NODE, 3U, 0, t0 + MS_TICKS(140U), def->up_ms,
		      def->up_ms + 2U * POLL_MS);
}

ZTEST_SUITE(bootsel_logic, NULL, NULL, NULL, NULL, NULL);
