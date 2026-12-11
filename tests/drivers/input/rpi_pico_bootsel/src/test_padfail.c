/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/* A pad that is not set up for the button: the fake pad check fails. */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "harness.h"

ZTEST(bootsel_padfail, test_8_pad_check_fails)
{
	for (int n = 0; n < NODES; n++) {
		zassert_false(device_is_ready(nodes[n].dev), "%s ready", nodes[n].dev->name);
	}

	k_sleep(K_MSEC(100));

	zassert_equal(pad_checks(), NODES, "%u pad checks", pad_checks());
	zassert_equal(samples_taken(), 0U, "%u samples", samples_taken());
}

ZTEST_SUITE(bootsel_padfail, NULL, NULL, NULL, NULL, NULL);
