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
/* Every read is a new random value: the caller supplies it, or the port's random draws it. */
#define VM_DRAWN     0x02U

/* The bounds of the random integer, which may come in either order. */
#define VM_ID_RANDOM_MIN 0x42F0U
#define VM_ID_RANDOM_MAX 0x42F1U

/*
 * The characters that a draw picks from, in their order: the lower-case
 * letters, the upper-case letters, the digits, then the special characters.
 */
#define VM_LETTERS    26U
#define VM_DIGITS     10U
#define VM_SPECIALS   10U
#define VM_CHARACTERS (2U * VM_LETTERS + VM_DIGITS + VM_SPECIALS)

static const uint8_t vm_specials[VM_SPECIALS] = {'!', '@', '#', '$', '%', '^', '&', '*', '(', ')'};

/*
 * The map of the random keys: the last registers of the pool, one slot for
 * the key of each letter, a to z, then one for each digit, 1 to 9 and 0. A
 * slot is a usage with its modifiers in the high byte; a compiler stores
 * every slot with Left Shift, the bit below.
 */
#define VM_MAP_SLOTS (VM_LETTERS + VM_DIGITS)
#define VM_MAP_SHIFT 0x0200U

/* The low byte of the first drawn id that is a key: the keys are the last ones. */
#define VM_FIRST_KEY 0xFAU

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

static bool vm_can_draw(const struct pnp_vm *vm)
{
	return vm->port != NULL && vm->port->random != NULL;
}

static uint32_t vm_draw(struct pnp_vm *vm, uint32_t bound)
{
	/*
	 * A number that is not below the bound breaks the port's contract. It is
	 * brought below the bound all the same, so that a value stays in its
	 * class and nothing outside the map and the tables is read.
	 */
	return vm->port->random(vm->ctx, bound) % bound;
}

/* The random integer, between the two bounds that the machine keeps, in either order. */
static uint16_t vm_integer(struct pnp_vm *vm)
{
	uint16_t first = pnp_vm_reserved(vm, VM_ID_RANDOM_MIN);
	uint16_t second = pnp_vm_reserved(vm, VM_ID_RANDOM_MAX);
	uint16_t low = (first < second) ? first : second;
	uint16_t high = (first < second) ? second : first;

	return (uint16_t)(low + vm_draw(vm, (uint32_t)high - low + 1U));
}

/* The character at a place in the order of the characters that a draw picks from. */
static uint16_t vm_character(uint32_t place)
{
	if (place < VM_LETTERS) {
		return (uint16_t)('a' + place);
	}

	place -= VM_LETTERS;
	if (place < VM_LETTERS) {
		return (uint16_t)('A' + place);
	}

	place -= VM_LETTERS;
	if (place < VM_DIGITS) {
		return (uint16_t)('0' + place);
	}

	return vm_specials[place - VM_DIGITS];
}

/*
 * The key in a slot of the map, with Shift as the slot has it or cleared.
 * The machine never sets a bit. Slot s is unit n - 35 + s of a pool of n
 * registers: the map is the end of the pool, wherever a compiler put the
 * word that it writes before it.
 */
static uint16_t vm_key(const struct pnp_vm *vm, uint32_t slot, bool shift)
{
	uint16_t key = vm_word(vm, vm->registers - (VM_MAP_SLOTS - 1U) + slot);

	return shift ? key : (uint16_t)(key & ~VM_MAP_SHIFT);
}

/*
 * The value of a read of a drawn id: one call of the port's random member,
 * whose number becomes a value of the id's class. A key needs the map: a pool
 * too small to hold one asks for no draw, and the value cannot be had.
 */
static bool vm_reserved_draw(struct pnp_vm *vm, uint8_t low, uint16_t *value)
{
	uint32_t number;

	if (low >= VM_FIRST_KEY && vm->registers < VM_MAP_SLOTS) {
		return false;
	}

	switch (low) {
	case 0xA8U:
		*value = vm_integer(vm);
		break;
	case 0xF3U:
		/* 16 bits: any value, 0 among them. */
		*value = (uint16_t)vm_draw(vm, 0x10000U);
		break;
	case 0xF4U:
		*value = vm_character(vm_draw(vm, VM_LETTERS));
		break;
	case 0xF5U:
		*value = vm_character(VM_LETTERS + vm_draw(vm, VM_LETTERS));
		break;
	case 0xF6U:
		*value = vm_character(vm_draw(vm, 2U * VM_LETTERS));
		break;
	case 0xF7U:
		*value = vm_character(2U * VM_LETTERS + vm_draw(vm, VM_DIGITS));
		break;
	case 0xF8U:
		*value = vm_character(2U * VM_LETTERS + VM_DIGITS + vm_draw(vm, VM_SPECIALS));
		break;
	case 0xF9U:
		*value = vm_character(vm_draw(vm, VM_CHARACTERS));
		break;
	case 0xFAU:
		*value = vm_key(vm, vm_draw(vm, VM_LETTERS), false);
		break;
	case 0xFBU:
		*value = vm_key(vm, vm_draw(vm, VM_LETTERS), true);
		break;
	case 0xFCU:
		*value = vm_key(vm, VM_LETTERS + vm_draw(vm, VM_DIGITS), false);
		break;
	case 0xFDU:
		*value = vm_key(vm, VM_LETTERS + vm_draw(vm, VM_DIGITS), true);
		break;
	case 0xFEU:
		/* Any key: each slot with Shift cleared, then each with Shift as stored. */
		number = vm_draw(vm, 2U * VM_MAP_SLOTS);
		*value = vm_key(vm, number % VM_MAP_SLOTS, number >= VM_MAP_SLOTS);
		break;
	default:
		/* 0xFF, a letter key: each letter with Shift cleared, then with Shift as stored. */
		number = vm_draw(vm, 2U * VM_LETTERS);
		*value = vm_key(vm, number % VM_LETTERS, number >= VM_LETTERS);
		break;
	}

	return true;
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
		if (!vm_can_draw(vm) || !vm_reserved_draw(vm, vm_reserved[i].low, &value)) {
			/* Nobody supplies or draws the value: the instruction cannot run. */
			vm->unsupported = true;
			return 0U;
		}

		return value;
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
