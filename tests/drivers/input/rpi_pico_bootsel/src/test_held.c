/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/* The button held at boot: the scripted line is low from the start. */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "harness.h"

ZTEST(bootsel_held, test_4_held_at_boot)
{
	for (int n = 0; n < NODES; n++) {
		zassert_true(device_is_ready(nodes[n].dev), "%s not ready", nodes[n].dev->name);
	}

	sleep_until(0, 100U);
	check_reports();

	for (int n = 0; n < NODES; n++) {
		zassert_equal(report_count(n), 1U, "%u reports from %s",
			      (unsigned int)report_count(n), nodes[n].dev->name);
		/* The first sample comes a period after init, the press its debounce time later */
		expect_report(n, 0U, 1, 0, POLL_MS + nodes[n].down_ms,
			      nodes[n].down_ms + 4U * POLL_MS);
	}
}

ZTEST_SUITE(bootsel_held, NULL, NULL, NULL, NULL, NULL);
