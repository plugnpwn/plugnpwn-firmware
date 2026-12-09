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

uint16_t pnp_vm_reserved(const struct pnp_vm *vm, uint16_t id)
{
	int i = vm_reserved_find(id);

	return (i < 0) ? 0U : vm->reserved[i];
}
