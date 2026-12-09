/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The virtual machine on the host: no Zephyr, the C compiler of the host.
 *
 *   vm_host          runs every test vector and the checks of the interface;
 *                    the exit status is 0 when all of them pass
 *   vm_host trace    prints what the machine does with the images that
 *                    standard input holds (trace.c)
 *
 * scripts/vm_vectors.py builds and runs it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "trace.h"
#include "vm_check.h"

int main(int argc, char **argv)
{
	char message[VM_CHECK_MESSAGE_SIZE];
	size_t failed = 0;

	/* Line by line: what was printed before a crash is not lost with the crash. */
	(void)setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc == 2 && strcmp(argv[1], "trace") == 0) {
		return trace_main();
	}

	if (argc != 1) {
		fprintf(stderr, "usage: %s [trace]\n", argv[0]);
		return 2;
	}

	if (!vm_check_interface(message)) {
		printf("FAIL the interface: %s\n", message);
		failed++;
	}

	for (size_t i = 0; i < vm_check_case_count; i++) {
		if (!vm_check_run(&vm_check_cases[i], message)) {
			printf("FAIL %s: %s\n", vm_check_cases[i].name, message);
			failed++;
		}
	}

	printf("%zu vectors and the interface: %zu failed\n", vm_check_case_count, failed);

	return (failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
