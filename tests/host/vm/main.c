/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The virtual machine on the host: no Zephyr, the C compiler of the host.
 *
 *   vm_host          runs every test vector, the checks of the interface and
 *                    a check of the largest image, which is this program's
 *                    own; the exit status is 0 when all of them pass
 *   vm_host trace    prints what the machine does with the images that
 *                    standard input holds (trace.c)
 *
 * scripts/vm_vectors.py builds and runs it.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <plugnpwn/vm.h>

#include "trace.h"
#include "vm_check.h"

/* The largest image, and a pool whose last register no slot can name. */
#define LARGEST_UNITS     65535U
#define LARGEST_REGISTERS 26434U

/*
 * The largest image under execution: rule R14 of lib/vm/README.md. The image
 * is a block of exactly its size, so that the address sanitiser stops a read
 * past it. The test suite has no such check: the QEMU machine that runs it
 * has less RAM than the image takes.
 *
 * The slot 67 41 names register 26,433, the last one before the first that
 * no slot can name: the delay from it waits for that register's value. The
 * slot 67 42 is by its shape the constant FALSE, not register 26,434: the
 * delay from it is no wait. A jump then goes to the last two units, and the
 * jump there to unit 65,535: the unit count, which is the end.
 */
static bool largest_check(char message[VM_CHECK_MESSAGE_SIZE])
{
	/* The end of the pool: registers 26,433 and 26,434, then the closing bracket. */
	static const uint8_t pool_end[] = {0x34, 0x12, 0x78, 0x56, 0xE8, 0xE8};
	/* A delay from the slot 67 41, one from the slot 67 42, a jump to unit 65,533. */
	static const uint8_t code[] = {0xE7, 0xE9, 0x67, 0x41, 0xE7, 0xE9,
				       0x67, 0x42, 0xF8, 0xF8, 0xFD, 0xFF};
	/* The last two units: a jump to unit 65,535. */
	static const uint8_t last[] = {0xF8, 0xF8, 0xFF, 0xFF};
	const size_t first = LARGEST_REGISTERS + 2U;
	uint8_t *image = calloc(LARGEST_UNITS, 2U);
	const char *wrong = NULL;
	struct pnp_vm vm;

	if (image == NULL) {
		(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "no memory for the image");
		return false;
	}

	image[0] = 0xE8;
	image[1] = 0xE8;
	memcpy(&image[2U * (LARGEST_REGISTERS - 1U)], pool_end, sizeof(pool_end));
	memcpy(&image[2U * first], code, sizeof(code));
	memcpy(&image[2U * LARGEST_UNITS - sizeof(last)], last, sizeof(last));

	if (pnp_vm_init(&vm, NULL, NULL, image, 2U * LARGEST_UNITS) != 0) {
		wrong = "pnp_vm_init() refuses the image";
	} else if (pnp_vm_start(&vm) != first) {
		wrong = "the first instruction is not the unit after the pool";
	} else if (pnp_vm_step(&vm, 0) != PNP_VM_WAITING || pnp_vm_deadline(&vm) != 0x1234) {
		wrong = "the slot 67 41 does not read register 26,433";
	} else if (pnp_vm_step(&vm, 0x1234) != PNP_VM_RUNNING) {
		wrong = "the slot 67 42 does not read the constant FALSE";
	} else if (pnp_vm_step(&vm, 0x1234) != PNP_VM_RUNNING) {
		wrong = "the jump to the last two units does not run";
	} else if (pnp_vm_step(&vm, 0x1234) != PNP_VM_RUNNING ||
		   pnp_vm_step(&vm, 0x1234) != PNP_VM_DONE ||
		   pnp_vm_fault(&vm) != PNP_VM_FAULT_NONE) {
		wrong = "a jump to the unit count is not the end of the payload";
	}

	free(image);

	if (wrong != NULL) {
		(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "%s", wrong);
	}

	return wrong == NULL;
}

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

	if (!largest_check(message)) {
		printf("FAIL the largest image: %s\n", message);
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
