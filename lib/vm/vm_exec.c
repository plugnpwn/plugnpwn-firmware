/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vm_priv.h"

/* What the machine is in the middle of between two steps. */
enum vm_state {
	/* Nothing: the next step executes the instruction at the program counter. */
	VM_READY,
	/* The payload has ended. */
	VM_ENDED,
};

static void vm_trace(const struct pnp_vm *vm, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	if (vm->port != NULL && vm->port->trace != NULL) {
		vm->port->trace(vm->ctx, what, at, value);
	}
}

/* Ends the payload. */
static enum pnp_vm_status vm_end(struct pnp_vm *vm, enum pnp_vm_fault fault)
{
	vm->fault = (uint8_t)fault;
	vm->state = VM_ENDED;

	return PNP_VM_DONE;
}

static enum pnp_vm_status vm_execute(struct pnp_vm *vm)
{
	uint32_t at = vm->pc;
	enum vm_kind kind = vm_classify(vm, at);
	uint32_t width = vm_width(vm, at, kind);

	if (width == 0U) {
		return vm_end(vm, PNP_VM_FAULT_TRUNCATED);
	}

	vm_trace(vm, PNP_VM_TRACE_INSTRUCTION, at, vm_word(vm, at));
	vm->pc = at + width;

	switch (kind) {
	case VM_UNKNOWN:
		/* Nothing to do here: the unit is passed over. */
		return PNP_VM_RUNNING;
	case VM_DEVICE:
	case VM_DEVICE_3:
	default:
		break;
	}

	/* An instruction that the machine cannot execute ends the payload. */
	return vm_end(vm, PNP_VM_FAULT_UNSUPPORTED);
}

int pnp_vm_init(struct pnp_vm *vm, const struct pnp_vm_port *port, void *ctx, uint8_t *image,
		size_t size)
{
	if (vm == NULL) {
		return -EINVAL;
	}

	/* Until it has an image, a machine holds a payload that has ended. */
	memset(vm, 0, sizeof(*vm));
	vm->state = VM_ENDED;
	/* The reserved variables have their start values, also when the image is refused. */
	vm_reserved_init(vm);

	if (image == NULL || size == 0U || (size % 2U) != 0U || size > PNP_VM_IMAGE_MAX) {
		return -EINVAL;
	}

	vm->port = port;
	vm->ctx = ctx;
	vm->image = image;
	vm->units = (uint32_t)(size / 2U);
	vm->state = VM_READY;

	if (vm_word(vm, 0U) == VM_WORD_POOL) {
		uint32_t close = 1U;

		/* The pool runs to the next bracket; register k is unit k. */
		while (close < vm->units && vm_word(vm, close) != VM_WORD_POOL) {
			close++;
		}

		if (close == vm->units) {
			/* No instruction can be found: the payload ends before its first step. */
			vm->fault = (uint8_t)PNP_VM_FAULT_POOL;
			vm->state = VM_ENDED;
		} else {
			vm->registers = close - 1U;
			vm->start = close + 1U;
		}
	}

	vm->pc = vm->start;

	return 0;
}

enum pnp_vm_status pnp_vm_step(struct pnp_vm *vm, int64_t now_ms)
{
	/* No instruction that the machine executes takes time. */
	(void)now_ms;

	if (vm->state == VM_ENDED) {
		return PNP_VM_DONE;
	}

	if (vm->pc >= vm->units) {
		return vm_end(vm, PNP_VM_FAULT_NONE);
	}

	return vm_execute(vm);
}

int64_t pnp_vm_deadline(const struct pnp_vm *vm)
{
	return vm->deadline;
}

enum pnp_vm_fault pnp_vm_fault(const struct pnp_vm *vm)
{
	return (enum pnp_vm_fault)vm->fault;
}

uint32_t pnp_vm_start(const struct pnp_vm *vm)
{
	return vm->start;
}

bool pnp_vm_mode_first(const struct pnp_vm *vm)
{
	enum vm_kind kind;

	/*
	 * A refused image has no unit. A pool without its close leaves the start
	 * at its bracket, which is no instruction.
	 */
	if (vm->start >= vm->units) {
		return false;
	}

	kind = vm_classify(vm, vm->start);

	/* A statement that runs past the end of the image ends the payload instead. */
	return kind == VM_ATTACKMODE && vm_width(vm, vm->start, kind) != 0U;
}
