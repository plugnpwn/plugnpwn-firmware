/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vm_priv.h"

/* The payload cannot write the variable. */
#define VM_READ_ONLY 0x01U
/* Every read is a new random draw, which the caller must supply. */
#define VM_DRAWN     0x02U

struct vm_reserved {
	/* The low byte of the id; the high byte is the reserved page. */
	uint8_t low;
	uint8_t flags;
	/* The value at the start of a payload. */
	uint16_t initial;
};

/* The reserved variables, in the order of their ids. */
static const struct vm_reserved vm_reserved[PNP_VM_RESERVED_COUNT] = {
	{0x80, 0U, 1U},                      /* $_BUTTON_ENABLED */
	{0x81, 0U, 0U},                      /* $_BUTTON_USER_DEFINED */
	{0x84, 0U, 0U},                      /* $_BUTTON_PUSH_RECEIVED */
	{0x85, 0U, 1U},                      /* $_LED_SHOW_STORAGE_ACTIVITY */
	{0x86, 0U, 1U},                      /* $_SYSTEM_LEDS_ENABLED */
	{0x87, 0U, 1U},                      /* $_STORAGE_LEDS_ENABLED */
	{0x88, 0U, 1U},                      /* $_INJECTING_LEDS_ENABLED */
	{0x89, 0U, 1U},                      /* $_EXFIL_LEDS_ENABLED */
	{0x90, VM_READ_ONLY, 0U},            /* $_CAPSLOCK_ON */
	{0x91, VM_READ_ONLY, 0U},            /* $_NUMLOCK_ON */
	{0x92, VM_READ_ONLY, 0U},            /* $_SCROLLLOCK_ON */
	{0x93, VM_READ_ONLY, 0U},            /* $_SAVED_CAPSLOCK_ON */
	{0x94, VM_READ_ONLY, 0U},            /* $_SAVED_NUMLOCK_ON */
	{0x95, VM_READ_ONLY, 0U},            /* $_SAVED_SCROLLLOCK_ON */
	{0x96, VM_READ_ONLY, 0U},            /* $_RECEIVED_HOST_LOCK_LED_REPLY */
	{0x97, 0U, 0U},                      /* $_EXFIL_MODE_ENABLED */
	{0x98, 0U, 1000U},                   /* $_STORAGE_ACTIVITY_TIMEOUT */
	{0x99, 0U, 1000U},                   /* $_BUTTON_TIMEOUT */
	{0x9A, 0U, 2U},                      /* $_PAYLOAD_PARSE_SPEED */
	{0x9B, VM_READ_ONLY, 0U},            /* $_CURRENT_VID */
	{0x9C, VM_READ_ONLY, 0U},            /* $_CURRENT_PID */
	{0x9D, 0U, 0U},                      /* $_OS */
	{0x9F, 0U, 0U},                      /* $_HOST_CONFIGURATION_REQUEST_COUNT */
	{0xA0, VM_READ_ONLY, 0U},            /* $_CURRENT_ATTACKMODE */
	{0xA2, 0U, 0U},                      /* $_JITTER_ENABLED */
	{0xA3, 0U, 20U},                     /* $_JITTER_MAX */
	{0xA4, VM_READ_ONLY, 0U},            /* $_STORAGE_ACTIVE */
	{0xA8, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_INT */
	{0xF0, 0U, 0U},                      /* $_RANDOM_MIN */
	{0xF1, 0U, 9U},                      /* $_RANDOM_MAX */
	{0xF2, VM_READ_ONLY, 0U},            /* $_RANDOM_SEED */
	{0xF3, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_UINT16 */
	{0xF4, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_LOWER_LETTER */
	{0xF5, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_UPPER_LETTER */
	{0xF6, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_LETTER */
	{0xF7, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_NUMBER */
	{0xF8, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_SPECIAL */
	{0xF9, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_ASCII_CHAR */
	{0xFA, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_LOWER_LETTER_KEYCODE */
	{0xFB, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_UPPER_LETTER_KEYCODE */
	{0xFC, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_NUMBER_KEYCODE */
	{0xFD, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_SPECIAL_KEYCODE */
	{0xFE, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_CHAR_KEYCODE */
	{0xFF, VM_READ_ONLY | VM_DRAWN, 0U}, /* $_RANDOM_LETTER_KEYCODE */
};

/* The constants: ids on the reserved page with a fixed value. */
struct vm_constant {
	uint8_t low;
	uint8_t value;
};

static const struct vm_constant vm_constants[] = {
	{0x67, 0U}, /* FALSE */
	{0x68, 1U}, /* TRUE */
	{0x69, 1U}, /* WINDOWS */
	{0x70, 2U}, /* MACOS */
	{0x71, 3U}, /* LINUX */
	{0x72, 4U}, /* ANDROID */
	{0x73, 5U}, /* IOS */
	{0x74, 6U}, /* CHROMEOS */
};

/* The index of a reserved variable, or a negative number for any other id. */
static int vm_reserved_find(uint16_t id)
{
	if ((id >> 8) != VM_RESERVED_PAGE) {
		return -1;
	}

	for (int i = 0; i < PNP_VM_RESERVED_COUNT; i++) {
		if (vm_reserved[i].low == (uint8_t)id) {
			return i;
		}
	}

	return -1;
}

void vm_reserved_init(struct pnp_vm *vm)
{
	for (int i = 0; i < PNP_VM_RESERVED_COUNT; i++) {
		vm->reserved[i] = vm_reserved[i].initial;
	}
}

uint16_t vm_reserved_read(struct pnp_vm *vm, uint16_t id)
{
	uint16_t value;
	int i;

	for (size_t c = 0U; c < VM_ARRAY_SIZE(vm_constants); c++) {
		if (id == (uint16_t)((VM_RESERVED_PAGE << 8) | vm_constants[c].low)) {
			return vm_constants[c].value;
		}
	}

	i = vm_reserved_find(id);
	if (i < 0) {
		/* An id that names nothing reads as zero. */
		return 0U;
	}

	if (vm->port != NULL && vm->port->reserved_get != NULL &&
	    vm->port->reserved_get(vm->ctx, id, &value)) {
		return value;
	}

	if ((vm_reserved[i].flags & VM_DRAWN) != 0U) {
		/* Nobody draws the value: the instruction cannot run. */
		vm->unsupported = true;
		return 0U;
	}

	return vm->reserved[i];
}

void vm_reserved_write(struct pnp_vm *vm, uint16_t id, uint16_t value)
{
	int i = vm_reserved_find(id);

	/* A write to a constant, to a read-only variable or to no variable is dropped. */
	if (i < 0 || (vm_reserved[i].flags & VM_READ_ONLY) != 0U) {
		return;
	}

	vm->reserved[i] = value;

	if (vm->port != NULL && vm->port->reserved_set != NULL) {
		vm->port->reserved_set(vm->ctx, id, value);
	}
}

/* Whether the operand slot at a unit names a reserved id and not a register. */
static bool vm_slot_is_reserved(const struct pnp_vm *vm, uint32_t at)
{
	return vm_second(vm, at) == VM_RESERVED_PAGE && vm_first(vm, at) >= VM_RESERVED_MIN;
}

/* The register that the operand slot at a unit names; 0 when it names none. */
static uint32_t vm_slot_register(const struct pnp_vm *vm, uint32_t at)
{
	/* A register index is big-endian. Register k is unit k of the image. */
	uint32_t index = ((uint32_t)vm_first(vm, at) << 8) | vm_second(vm, at);

	return (index <= vm->registers) ? index : 0U;
}

uint16_t vm_slot_read(struct pnp_vm *vm, uint32_t at)
{
	uint32_t index;

	if (vm_slot_is_reserved(vm, at)) {
		return vm_reserved_read(vm, vm_word(vm, at));
	}

	index = vm_slot_register(vm, at);

	/* A slot that names no register of the pool reads as zero. */
	return (index != 0U) ? vm_word(vm, index) : 0U;
}

void vm_slot_write(struct pnp_vm *vm, uint32_t at, uint16_t value)
{
	uint32_t index;

	if (vm_slot_is_reserved(vm, at)) {
		vm_reserved_write(vm, vm_word(vm, at), value);
		return;
	}

	index = vm_slot_register(vm, at);
	if (index != 0U) {
		vm->image[2U * index] = (uint8_t)value;
		vm->image[2U * index + 1U] = (uint8_t)(value >> 8);
	}
}

uint16_t pnp_vm_reserved(const struct pnp_vm *vm, uint16_t id)
{
	int i = vm_reserved_find(id);

	return (i < 0) ? 0U : vm->reserved[i];
}
