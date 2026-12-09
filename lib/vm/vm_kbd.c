/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vm_priv.h"

/*
 * The hold table is a modifier mask and up to six usages, kept packed in the
 * order in which they were added. What the host sees at any moment is the
 * table plus the keystroke in progress: a keystroke adds its own key and
 * modifiers for the time it is down, and takes back only those.
 */

static bool vm_kbd_holds(const struct pnp_vm *vm, uint8_t usage)
{
	for (size_t i = 0U; i < PNP_VM_REPORT_KEYS; i++) {
		if (vm->held_keys[i] == usage) {
			return true;
		}
	}

	return false;
}

/* Sends the report of the hold table with the given key and modifiers added. */
void vm_kbd_report(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers)
{
	uint8_t report[PNP_VM_REPORT_SIZE] = {0};

	report[0] = vm->held_modifiers | modifiers;
	memcpy(&report[2], vm->held_keys, PNP_VM_REPORT_KEYS);

	if (usage != 0U && !vm_kbd_holds(vm, usage)) {
		/* With six keys held the added key has no place: only its modifiers go out. */
		for (size_t i = 2U; i < PNP_VM_REPORT_SIZE; i++) {
			if (report[i] == 0U) {
				report[i] = usage;
				break;
			}
		}
	}

	if (vm->port != NULL && vm->port->report != NULL) {
		vm->port->report(vm->ctx, report);
	}
}

/* Adds a key and modifiers to the hold table. A seventh key is dropped. */
void vm_kbd_hold(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers)
{
	vm->held_modifiers |= modifiers;

	if (usage == 0U || vm_kbd_holds(vm, usage)) {
		return;
	}

	for (size_t i = 0U; i < PNP_VM_REPORT_KEYS; i++) {
		if (vm->held_keys[i] == 0U) {
			vm->held_keys[i] = usage;
			break;
		}
	}
}

/* Takes a key and modifiers out of the hold table. */
void vm_kbd_let_go(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers)
{
	size_t kept = 0U;

	vm->held_modifiers &= (uint8_t)~modifiers;

	if (usage == 0U) {
		return;
	}

	for (size_t i = 0U; i < PNP_VM_REPORT_KEYS; i++) {
		uint8_t held = vm->held_keys[i];

		vm->held_keys[i] = 0U;
		if (held != 0U && held != usage) {
			vm->held_keys[kept] = held;
			kept++;
		}
	}
}

/* Empties the hold table and tells the host that no key is down. */
void vm_kbd_reset(struct pnp_vm *vm)
{
	vm->held_modifiers = 0U;
	memset(vm->held_keys, 0, sizeof(vm->held_keys));
	vm_kbd_report(vm, 0U, 0U);
}
