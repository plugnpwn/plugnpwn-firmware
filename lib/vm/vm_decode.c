/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "vm_priv.h"

/* The instruction words, as the image holds them: first byte, second byte. */
struct vm_insn {
	uint16_t word;
	uint8_t kind;
};

static const struct vm_insn vm_insns[] = {
	{VM_WORD(0xE8, 0xE9), VM_EXT_DELAY},
	{VM_WORD(0xE7, 0xE9), VM_DELAY_VAR},
	{VM_WORD(0xE6, 0xE9), VM_FLAG},
	{VM_WORD(0xE9, 0xE8), VM_INJECT},
	{VM_WORD(0xE9, 0xE9), VM_INJECT_VAR},
	{VM_WORD(0xFF, 0xF8), VM_HOLD},
	{VM_WORD(0xEE, 0xE8), VM_RELEASE},
	{VM_WORD(0x0A, 0xEA), VM_KEY_DOWN},
	{VM_WORD(0x0B, 0xEA), VM_KEY_UP},
	{VM_WORD(0x0C, 0xEA), VM_MOD_DOWN},
	{VM_WORD(0x0F, 0xEA), VM_MOD_UP},
	{VM_WORD(0x0D, 0xEA), VM_MOD_KEY_DOWN},
	{VM_WORD(0x0E, 0xEA), VM_MOD_KEY_UP},
	{VM_WORD(0x04, 0xED), VM_RESET},
	{VM_WORD(0xE8, 0x01), VM_ASSIGN},
	{VM_WORD(0xEF, 0xEF), VM_BLOCK_OPEN},
	{VM_WORD(0x1F, 0xF4), VM_BLOCK_CLOSE},
	{VM_WORD(0xF8, 0xF8), VM_JUMP},
	{VM_WORD(0xF7, 0xF7), VM_CALL},
	{VM_WORD(0xFD, 0xFD), VM_RETURN},
	{VM_WORD(0xEA, 0xEE), VM_HANDLER_OPEN},
	{VM_WORD(0xEB, 0xF4), VM_HANDLER_CLOSE},
	{VM_WORD(0xF0, 0xF0), VM_ATTACKMODE},
	{VM_WORD(0xF1, 0xF1), VM_ATTACKMODE},
	{VM_WORD(0xF2, 0xF2), VM_ATTACKMODE},
	{VM_WORD(0xF3, 0xF3), VM_ATTACKMODE},
	{VM_WORD(0xEA, 0xED), VM_LED_OFF},
	{VM_WORD(0xEB, 0xED), VM_LED_GREEN},
	{VM_WORD(0xEC, 0xED), VM_LED_RED},
	{VM_WORD(0x01, 0xED), VM_SYSTEM_LEDS_ON},
	{VM_WORD(0x02, 0xED), VM_SYSTEM_LEDS_OFF},
	{VM_WORD(0xEC, 0xEE), VM_BUTTON_ON},
	{VM_WORD(0xEB, 0xEE), VM_BUTTON_OFF},
	{VM_WORD(0xF6, 0xE9), VM_EXFIL},
	{VM_WORD(0xEB, 0xF1), VM_STOP},
	{VM_WORD(0xEA, 0xF1), VM_RESTART},
	/* The waits: for the button, for storage activity and its end, for the lock keys. */
	{VM_WORD(0xEA, 0xEA), VM_WAIT},
	{VM_WORD(0xEE, 0xEA), VM_WAIT},
	{VM_WORD(0xEF, 0xEA), VM_WAIT},
	{VM_WORD(0x01, 0xEA), VM_WAIT},
	{VM_WORD(0x02, 0xEA), VM_WAIT},
	{VM_WORD(0x03, 0xEA), VM_WAIT},
	{VM_WORD(0x04, 0xEA), VM_WAIT},
	{VM_WORD(0x05, 0xEA), VM_WAIT},
	{VM_WORD(0x06, 0xEA), VM_WAIT},
	{VM_WORD(0x07, 0xEA), VM_WAIT},
	{VM_WORD(0x08, 0xEA), VM_WAIT},
	{VM_WORD(0x09, 0xEA), VM_WAIT},
	/* Saving and restoring the host's lock state. */
	{VM_WORD(0xEA, 0xEB), VM_LOCK_SAVE},
	{VM_WORD(0xEB, 0xEB), VM_LOCK_RESTORE},
	/* Hiding and restoring the payload. */
	{VM_WORD(0xF8, 0xE9), VM_PAYLOAD_HIDE},
	{VM_WORD(0xF9, 0xE9), VM_PAYLOAD_RESTORE},
	/* Saving and restoring the attack mode. */
	{VM_WORD(0xEA, 0xE9), VM_MODE_SAVE},
	{VM_WORD(0xEB, 0xE9), VM_MODE_RESTORE},
};

/* The words that structure an attack mode statement. */
#define VM_WORD_VID          VM_WORD(0xF5, 0xF5)
#define VM_WORD_PID          VM_WORD(0xF6, 0xF6)
#define VM_WORD_MANUFACTURER VM_WORD(0xF9, 0xF9)
#define VM_WORD_PRODUCT      VM_WORD(0xFA, 0xFA)
#define VM_WORD_SERIAL       VM_WORD(0xFB, 0xFB)

enum vm_kind vm_classify(const struct pnp_vm *vm, uint32_t at)
{
	uint8_t first = vm_first(vm, at);
	uint8_t second = vm_second(vm, at);
	uint16_t word = vm_word(vm, at);

	/* The order of these tests is part of the format. */
	if (first == 0x00U) {
		return VM_SHORT;
	}

	if (first < VM_OPCODE_MIN && second < VM_OPCODE_MIN) {
		return VM_KEY;
	}

	for (size_t i = 0U; i < VM_ARRAY_SIZE(vm_insns); i++) {
		if (vm_insns[i].word == word) {
			return (enum vm_kind)vm_insns[i].kind;
		}
	}

	return VM_UNKNOWN;
}

/* One part of an attack mode statement. */
struct vm_part {
	/* The word that opens the part. */
	uint16_t word;
	/* Its operands: the first unit and how many. */
	uint32_t first;
	uint32_t count;
	/* The unit after the part. */
	uint32_t next;
};

/*
 * Reads the part of an attack mode statement that starts at a unit: the
 * statement's closing word, an identifier with its one operand, a string with
 * one operand per character up to the same word again, or a unit that the
 * format does not know, which is passed over. Returns false when the part
 * runs past the end of the image.
 */
static bool vm_attackmode_part(const struct pnp_vm *vm, uint32_t at, struct vm_part *part)
{
	if (at >= vm->units) {
		return false;
	}

	part->word = vm_word(vm, at);
	part->first = at + 1U;
	part->count = 0U;

	if (part->word == VM_WORD_VID || part->word == VM_WORD_PID) {
		part->count = 1U;
	} else if (part->word == VM_WORD_MANUFACTURER || part->word == VM_WORD_PRODUCT ||
		   part->word == VM_WORD_SERIAL) {
		uint32_t p = part->first;

		while (p < vm->units && vm_word(vm, p) != part->word) {
			p++;
		}

		if (p >= vm->units) {
			return false;
		}

		part->count = p - part->first;
		part->next = p + 1U;

		return true;
	}

	part->next = part->first + part->count;

	return part->next <= vm->units;
}

/*
 * An attack mode statement runs from its mode word to the same word again.
 * Returns the unit after the statement, or 0 when it runs past the end.
 */
static uint32_t vm_attackmode_end(const struct pnp_vm *vm, uint32_t at)
{
	uint16_t bracket = vm_word(vm, at);
	struct vm_part part;
	uint32_t p = at + 1U;

	while (vm_attackmode_part(vm, p, &part)) {
		if (part.word == bracket) {
			return p + 1U;
		}

		p = part.next;
	}

	return 0U;
}

static void vm_attackmode_string(struct pnp_vm *vm, const struct vm_part *part,
				 struct pnp_vm_string *string)
{
	/* A second string of one kind replaces the first, down to its last character. */
	memset(string, 0, sizeof(*string));
	string->present = true;

	for (uint32_t i = 0U; i < part->count && i < PNP_VM_STRING_MAX; i++) {
		string->text[i] = vm_slot_read(vm, part->first + i);
		string->length++;
	}
}

/*
 * Resolves the operands of the attack mode statement at a boundary. The
 * statement is complete: its width was taken before.
 */
void vm_attackmode(struct pnp_vm *vm, uint32_t at, struct pnp_vm_attackmode *mode)
{
	uint16_t bracket = vm_word(vm, at);
	struct vm_part part;
	uint32_t p = at + 1U;

	while (vm_attackmode_part(vm, p, &part) && part.word != bracket) {
		if (part.word == VM_WORD_VID) {
			mode->has_vid = true;
			mode->vid = vm_slot_read(vm, part.first);
		} else if (part.word == VM_WORD_PID) {
			mode->has_pid = true;
			mode->pid = vm_slot_read(vm, part.first);
		} else if (part.word == VM_WORD_MANUFACTURER) {
			vm_attackmode_string(vm, &part, &mode->manufacturer);
		} else if (part.word == VM_WORD_PRODUCT) {
			vm_attackmode_string(vm, &part, &mode->product);
		} else if (part.word == VM_WORD_SERIAL) {
			vm_attackmode_string(vm, &part, &mode->serial);
		}

		p = part.next;
	}
}

/*
 * The number of units of the instruction at a boundary, or 0 when its
 * operands run past the end of the image.
 */
uint32_t vm_width(const struct pnp_vm *vm, uint32_t at, enum vm_kind kind)
{
	uint32_t width;

	switch (kind) {
	case VM_DELAY_VAR:
	case VM_INJECT:
	case VM_INJECT_VAR:
	case VM_HOLD:
	case VM_RELEASE:
	case VM_KEY_DOWN:
	case VM_KEY_UP:
	case VM_MOD_DOWN:
	case VM_MOD_UP:
	case VM_MOD_KEY_DOWN:
	case VM_MOD_KEY_UP:
	case VM_BLOCK_CLOSE:
	case VM_JUMP:
	case VM_CALL:
	case VM_HANDLER_OPEN:
	case VM_HANDLER_CLOSE:
	case VM_EXFIL:
		width = 2U;
		break;
	case VM_EXT_DELAY:
	case VM_BLOCK_OPEN:
		width = 3U;
		break;
	case VM_LOCK_RESTORE:
		width = 4U;
		break;
	case VM_ASSIGN:
		/* The right operand decides whether an operator unit follows. */
		if (at + 3U >= vm->units) {
			return 0U;
		}

		width = (vm_word(vm, at + 3U) == 0U) ? 4U : 5U;
		break;
	case VM_ATTACKMODE: {
		uint32_t end = vm_attackmode_end(vm, at);

		return (end == 0U) ? 0U : end - at;
	}
	default:
		width = 1U;
		break;
	}

	return (at + width <= vm->units) ? width : 0U;
}

/*
 * Walks forward from a boundary, one instruction at a time, to the close of
 * the given kind that carries the given id. Returns the unit after that
 * close, or 0 when the image ends first.
 */
uint32_t vm_find_close(const struct pnp_vm *vm, uint32_t from, enum vm_kind close, uint16_t id)
{
	uint32_t p = from;

	while (p < vm->units) {
		enum vm_kind kind = vm_classify(vm, p);
		uint32_t width = vm_width(vm, p, kind);

		if (width == 0U) {
			break;
		}

		if (kind == close && vm_word(vm, p + 1U) == id) {
			return p + width;
		}

		p += width;
	}

	return 0U;
}

uint32_t pnp_vm_width(const struct pnp_vm *vm, uint32_t at)
{
	if (at >= vm->units) {
		return 0U;
	}

	return vm_width(vm, at, vm_classify(vm, at));
}
