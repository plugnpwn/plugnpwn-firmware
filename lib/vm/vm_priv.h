/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PLUGNPWN_LIB_VM_VM_PRIV_H_
#define PLUGNPWN_LIB_VM_VM_PRIV_H_

#include <stdbool.h>
#include <stdint.h>

#include <plugnpwn/vm.h>

/* The number of elements of an array. */
#define VM_ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

/*
 * An image is a run of units of two bytes. A word is a unit read as a
 * little-endian number, so the bytes E8 01 are the word 0x01E8. Instruction
 * words, register values and jump targets are words; register indices are
 * big-endian; a key unit is two bytes, the usage and then the modifiers.
 */

/* What the unit at an instruction boundary is. */
enum vm_kind {
	VM_KEY,
	VM_SHORT,
	VM_EXT_DELAY,
	VM_DELAY_VAR,
	VM_FLAG,
	VM_INJECT,
	VM_INJECT_VAR,
	VM_HOLD,
	VM_RELEASE,
	VM_KEY_DOWN,
	VM_KEY_UP,
	VM_MOD_DOWN,
	VM_MOD_UP,
	VM_MOD_KEY_DOWN,
	VM_MOD_KEY_UP,
	VM_RESET,
	VM_ASSIGN,
	VM_BLOCK_OPEN,
	VM_BLOCK_CLOSE,
	VM_JUMP,
	VM_CALL,
	VM_RETURN,
	VM_HANDLER_OPEN,
	VM_HANDLER_CLOSE,
	VM_ATTACKMODE,
	VM_LED_OFF,
	VM_LED_GREEN,
	VM_LED_RED,
	VM_SYSTEM_LEDS_ON,
	VM_SYSTEM_LEDS_OFF,
	VM_BUTTON_ON,
	VM_BUTTON_OFF,
	VM_EXFIL,
	VM_STOP,
	VM_RESTART,
	/* A wait for an event: one unit. */
	VM_WAIT,
	/* The save of the host's lock state: one unit. */
	VM_LOCK_SAVE,
	/* The restore of the host's lock state: one unit, and three that it does not look at. */
	VM_LOCK_RESTORE,
	/* Hiding and restoring the payload's file: one unit each. */
	VM_PAYLOAD_HIDE,
	VM_PAYLOAD_RESTORE,
	/* Saving and restoring the attack mode: one unit each. */
	VM_MODE_SAVE,
	VM_MODE_RESTORE,
	VM_UNKNOWN,
};

/* The word of a unit, from its first and its second byte. */
#define VM_WORD(first, second) ((uint16_t)((first) | ((uint16_t)(second) << 8)))

/* The lowest value of a byte that marks a unit as an instruction word. */
#define VM_OPCODE_MIN 0xE8U

/* The word of the register pool's bracket. */
#define VM_WORD_POOL VM_WORD(0xE8, 0xE8)

/* The second byte of an operand slot that names a reserved id, and its lowest first byte. */
#define VM_RESERVED_PAGE 0x42U
#define VM_RESERVED_MIN  0x67U

static inline uint8_t vm_first(const struct pnp_vm *vm, uint32_t at)
{
	return vm->image[2U * at];
}

static inline uint8_t vm_second(const struct pnp_vm *vm, uint32_t at)
{
	return vm->image[2U * at + 1U];
}

static inline uint16_t vm_word(const struct pnp_vm *vm, uint32_t at)
{
	return (uint16_t)(vm_first(vm, at) | ((uint16_t)vm_second(vm, at) << 8));
}

/* vm_decode.c */
enum vm_kind vm_classify(const struct pnp_vm *vm, uint32_t at);
uint32_t vm_width(const struct pnp_vm *vm, uint32_t at, enum vm_kind kind);
uint32_t vm_find_close(const struct pnp_vm *vm, uint32_t from, enum vm_kind close, uint16_t id);
void vm_attackmode(struct pnp_vm *vm, uint32_t at, struct pnp_vm_attackmode *mode);

/* vm_reserved.c */
void vm_reserved_init(struct pnp_vm *vm);
uint16_t vm_reserved_read(struct pnp_vm *vm, uint16_t id);
void vm_reserved_write(struct pnp_vm *vm, uint16_t id, uint16_t value);
uint16_t vm_slot_read(struct pnp_vm *vm, uint32_t at);
void vm_slot_write(struct pnp_vm *vm, uint32_t at, uint16_t value);
bool vm_can_draw(const struct pnp_vm *vm);
uint32_t vm_draw(struct pnp_vm *vm, uint32_t bound);

/* vm_kbd.c */
void vm_kbd_report(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers);
void vm_kbd_hold(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers);
void vm_kbd_let_go(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers);
void vm_kbd_reset(struct pnp_vm *vm);

#endif /* PLUGNPWN_LIB_VM_VM_PRIV_H_ */
