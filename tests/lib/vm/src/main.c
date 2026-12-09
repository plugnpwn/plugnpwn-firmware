/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test vectors of the virtual machine as a test suite. The cases are the
 * tables that scripts/vm_vectors.py writes at build time from the vector files
 * under tests/vectors/vm; vm_check.c runs a case and says what differs.
 */

#include <stddef.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/vm.h>

#include "vm_check.h"

/* The machine runs with the values that the build has for its options. */
BUILD_ASSERT(PNP_VM_KEY_DOWN_MS == CONFIG_PNP_VM_KEY_DOWN_MS &&
		     PNP_VM_KEY_GAP_MS == CONFIG_PNP_VM_KEY_GAP_MS &&
		     PNP_VM_CALL_DEPTH == CONFIG_PNP_VM_CALL_DEPTH,
	     "the machine does not take the options of the build");

/*
 * A vector may depend on the times and the call depth of the default
 * configuration. The checks of the interface hold for any: tests.yaml has
 * configurations with other values, in which the vectors are skipped.
 */
#define VM_DEFAULTS (PNP_VM_KEY_DOWN_MS == 5 && PNP_VM_KEY_GAP_MS == 5 && PNP_VM_CALL_DEPTH == 64)

ZTEST(vm, test_interface)
{
	char message[VM_CHECK_MESSAGE_SIZE];

	zassert_true(vm_check_interface(message), "%s", message);
}

ZTEST(vm, test_vectors)
{
	char message[VM_CHECK_MESSAGE_SIZE];
	size_t failed = 0;

	if (!VM_DEFAULTS) {
		TC_PRINT("The vectors run only with 64 call frames and key times of 5 ms\n");
		ztest_test_skip();
	}

	for (size_t i = 0; i < vm_check_case_count; i++) {
		if (!vm_check_run(&vm_check_cases[i], message)) {
			TC_PRINT("FAIL %s: %s\n", vm_check_cases[i].name, message);
			failed++;
		}
	}

	TC_PRINT("%zu vectors: %zu failed\n", vm_check_case_count, failed);
	zassert_equal(failed, 0, "%zu of %zu vectors failed", failed, vm_check_case_count);
}

ZTEST_SUITE(vm, NULL, NULL, NULL, NULL, NULL);
