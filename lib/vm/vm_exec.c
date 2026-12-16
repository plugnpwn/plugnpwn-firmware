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
	/* A delay: the instruction after it runs at the first step at or after the deadline. */
	VM_DELAYING,
	/* A keystroke is down: its release is due at the deadline. */
	VM_STROKE_DOWN,
	/* A restore of the lock state has strokes left: the next one waits for the gap. */
	VM_RESTORING,
	/* A wait for an event: only pnp_vm_event() ends it. */
	VM_BLOCKED,
	/* The payload has ended. */
	VM_ENDED,
};

/* The bit of an event in the events of a wait. */
#define VM_EVENT(event) (1U << (uint32_t)(event))

/* The wait for storage inactivity, and the variable that says whether the drive is active. */
#define VM_WORD_WAIT_STORAGE_IDLE VM_WORD(0xEF, 0xEA)
#define VM_ID_STORAGE_ACTIVE      0x42A4U

/*
 * The first variable of the host's present lock state and of the saved one:
 * each holds Caps Lock, Num Lock and Scroll Lock, in this order.
 */
#define VM_ID_LOCKS       0x4290U
#define VM_ID_SAVED_LOCKS 0x4293U

/* The keys of the locks, in the same order. */
static const uint8_t vm_lock_keys[] = {0x39U, 0x53U, 0x47U};

/* The words of the operators of an assignment. */
#define VM_OP_ADD           VM_WORD(0xE8, 0x02)
#define VM_OP_SUBTRACT      VM_WORD(0xE8, 0x03)
#define VM_OP_MULTIPLY      VM_WORD(0xE8, 0x04)
#define VM_OP_DIVIDE        VM_WORD(0xE8, 0x05)
#define VM_OP_EQUAL         VM_WORD(0xE8, 0x06)
#define VM_OP_NOT_EQUAL     VM_WORD(0xE8, 0x07)
#define VM_OP_LESS          VM_WORD(0xE8, 0x08)
#define VM_OP_GREATER       VM_WORD(0xE8, 0x09)
#define VM_OP_BIT_AND       VM_WORD(0xE8, 0x0A)
#define VM_OP_BIT_OR        VM_WORD(0xE8, 0x0B)
#define VM_OP_SHIFT_RIGHT   VM_WORD(0xE8, 0x0C)
#define VM_OP_SHIFT_LEFT    VM_WORD(0xE8, 0x0D)
#define VM_OP_MODULO        VM_WORD(0xE8, 0x0E)
#define VM_OP_POWER         VM_WORD(0x0F, 0xE8)
#define VM_OP_LESS_EQUAL    VM_WORD(0xE8, 0xA8)
#define VM_OP_GREATER_EQUAL VM_WORD(0xE8, 0xA9)
#define VM_OP_AND           VM_WORD(0xE8, 0xAA)
#define VM_OP_OR            VM_WORD(0xE8, 0xBB)

/* The highest modifier byte that a unit 00 nn can carry as a keystroke. */
#define VM_SHORT_MODIFIERS_MAX 0x0FU

static void vm_trace(const struct pnp_vm *vm, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	if (vm->port != NULL && vm->port->trace != NULL) {
		vm->port->trace(vm->ctx, what, at, value);
	}
}

/*
 * Ends the payload. Where a limit of the machine stops it, at a call beyond
 * the last frame or at an instruction that the machine cannot carry out, the
 * keyboard is reset as well: no key stays down behind a payload that was to
 * go on.
 */
static enum pnp_vm_status vm_end(struct pnp_vm *vm, enum pnp_vm_fault fault, bool reset)
{
	vm->fault = (uint8_t)fault;
	vm->state = VM_ENDED;
	/* A running handler ends with the payload: what it interrupted is dropped. */
	vm->handling = false;

	if (reset) {
		vm_kbd_reset(vm);
	}

	return PNP_VM_DONE;
}

static uint16_t vm_power(uint16_t base, uint16_t exponent)
{
	uint32_t result = 1U;
	uint32_t square = base;

	/* By repeated squaring, modulo 65,536. */
	for (uint32_t left = exponent; left != 0U; left >>= 1) {
		if ((left & 1U) != 0U) {
			result = (result * square) & 0xFFFFU;
		}

		square = (square * square) & 0xFFFFU;
	}

	return (uint16_t)result;
}

/* Values are 16 bits wide and wrap. A word that is no operator copies the left value. */
static uint16_t vm_operate(uint16_t operator, uint16_t left, uint16_t right)
{
	uint32_t a = left;
	uint32_t b = right;

	switch (operator) {
	case VM_OP_ADD:
		return (uint16_t)(a + b);
	case VM_OP_SUBTRACT:
		return (uint16_t)(a - b);
	case VM_OP_MULTIPLY:
		return (uint16_t)(a * b);
	case VM_OP_DIVIDE:
		/* A zero divisor gives zero. */
		return (uint16_t)((b != 0U) ? (a / b) : 0U);
	case VM_OP_MODULO:
		/* A zero divisor gives the left value. */
		return (uint16_t)((b != 0U) ? (a % b) : a);
	case VM_OP_POWER:
		return vm_power(left, right);
	case VM_OP_EQUAL:
		return (a == b) ? 1U : 0U;
	case VM_OP_NOT_EQUAL:
		return (a != b) ? 1U : 0U;
	case VM_OP_LESS:
		return (a < b) ? 1U : 0U;
	case VM_OP_GREATER:
		return (a > b) ? 1U : 0U;
	case VM_OP_LESS_EQUAL:
		return (a <= b) ? 1U : 0U;
	case VM_OP_GREATER_EQUAL:
		return (a >= b) ? 1U : 0U;
	case VM_OP_AND:
		return (a != 0U && b != 0U) ? 1U : 0U;
	case VM_OP_OR:
		return (a != 0U || b != 0U) ? 1U : 0U;
	case VM_OP_BIT_AND:
		return (uint16_t)(a & b);
	case VM_OP_BIT_OR:
		return (uint16_t)(a | b);
	case VM_OP_SHIFT_RIGHT:
		/* A shift by the width of a value or more gives zero. */
		return (uint16_t)((b < 16U) ? (a >> b) : 0U);
	case VM_OP_SHIFT_LEFT:
		return (uint16_t)((b < 16U) ? (a << b) : 0U);
	default:
		return left;
	}
}

/* Whether the unit 00 nn at a boundary is a keystroke of modifiers alone. */
static bool vm_short_is_stroke(const struct pnp_vm *vm, uint32_t at)
{
	uint8_t modifiers = vm_second(vm, at);

	return vm->flag && modifiers != 0U && modifiers <= VM_SHORT_MODIFIERS_MAX;
}

/*
 * Whether the instruction sends a report that presses a key or a modifier,
 * and so waits for the gap before it does anything else. A restore of the
 * lock state presses as well, but reads its variables first: it waits for the
 * gap on its own.
 */
static bool vm_presses(const struct pnp_vm *vm, uint32_t at, enum vm_kind kind)
{
	switch (kind) {
	case VM_KEY:
	case VM_INJECT:
	case VM_INJECT_VAR:
	case VM_HOLD:
	case VM_KEY_DOWN:
	case VM_MOD_DOWN:
	case VM_MOD_KEY_DOWN:
		return true;
	case VM_SHORT:
		return vm_short_is_stroke(vm, at);
	default:
		return false;
	}
}

/* The time at which a wait ends. A wait that would end after the last time ends there. */
static int64_t vm_after(int64_t now, int64_t ms)
{
	return (now > INT64_MAX - ms) ? INT64_MAX : now + ms;
}

/*
 * Starts the gap before the next press, in the step that lets go. While the
 * payload has jitter on and the port draws, the gap is one draw from 0 to the
 * jitter maximum, both included; otherwise it is the fixed gap. Both values
 * are the ones that the machine keeps: the caller is not asked for them.
 */
static void vm_gap(struct pnp_vm *vm, int64_t now)
{
	int64_t gap = PNP_VM_KEY_GAP_MS;

	if (pnp_vm_reserved(vm, PNP_VM_ID_JITTER_ENABLED) != 0U && vm_can_draw(vm)) {
		uint32_t most = pnp_vm_reserved(vm, PNP_VM_ID_JITTER_MAX);

		gap = (int64_t)vm_draw(vm, most + 1U);
	}

	vm->next_press = vm_after(now, gap);
}

/*
 * Starts a keystroke: its key and modifiers go down on top of the hold table.
 * A key that comes with modifiers that are not held yet goes down after them,
 * and its release lets it go before them. The modifier flag stays as it is.
 */
static enum pnp_vm_status vm_strike(struct pnp_vm *vm, int64_t now, uint32_t at, uint8_t usage,
				    uint8_t modifiers)
{
	vm_trace(vm, PNP_VM_TRACE_STROKE, at, (uint32_t)usage | ((uint32_t)modifiers << 8));
	vm->stroke_modifiers = 0U;

	if (usage != 0U) {
		vm->stroke_modifiers = modifiers & (uint8_t)~vm->held_modifiers;
	}

	if (vm->stroke_modifiers != 0U) {
		/* The modifiers first, in a report of their own. */
		vm_kbd_report(vm, 0U, modifiers);
	}

	vm_kbd_report(vm, usage, modifiers);
	vm->state = VM_STROKE_DOWN;
	vm->deadline = vm_after(now, PNP_VM_KEY_DOWN_MS);

	return PNP_VM_WAITING;
}

/* Starts the keystroke of an instruction, which ends the modifier flag. */
static enum pnp_vm_status vm_stroke(struct pnp_vm *vm, int64_t now, uint32_t at, uint8_t usage,
				    uint8_t modifiers)
{
	vm->flag = false;

	return vm_strike(vm, now, at, usage, modifiers);
}

static enum pnp_vm_status vm_delay(struct pnp_vm *vm, int64_t now, uint32_t at, uint32_t ms)
{
	vm_trace(vm, PNP_VM_TRACE_DELAY, at, ms);

	if (ms == 0U) {
		return PNP_VM_RUNNING;
	}

	vm->state = VM_DELAYING;
	vm->deadline = vm_after(now, (int64_t)ms);

	return PNP_VM_WAITING;
}

static void vm_led(const struct pnp_vm *vm, enum pnp_vm_led led)
{
	if (vm->port != NULL && vm->port->led != NULL) {
		vm->port->led(vm->ctx, led);
	}
}

/*
 * Adds a key and modifiers to the hold table and tells the host. A key that
 * comes with modifiers that are not held yet goes down after them.
 */
static void vm_table_hold(struct pnp_vm *vm, uint8_t usage, uint8_t modifiers)
{
	vm->flag = false;

	if (usage != 0U && (modifiers & (uint8_t)~vm->held_modifiers) != 0U) {
		/* The modifiers first, in a report of their own. */
		vm_kbd_hold(vm, 0U, modifiers);
		vm_kbd_report(vm, 0U, 0U);
	}

	vm_kbd_hold(vm, usage, modifiers);
	vm_kbd_report(vm, 0U, 0U);
}

/*
 * Takes a key and modifiers out of the hold table and tells the host. A key
 * that goes with modifiers goes up before them. The gap before the next press
 * starts also when nothing was held.
 */
static void vm_table_let_go(struct pnp_vm *vm, int64_t now, uint8_t usage, uint8_t modifiers)
{
	vm->flag = false;

	if (usage != 0U && modifiers != 0U) {
		/* The key first, in a report of its own. */
		vm_kbd_let_go(vm, usage, 0U);
		vm_kbd_report(vm, 0U, 0U);
	}

	vm_kbd_let_go(vm, usage, modifiers);
	vm_kbd_report(vm, 0U, 0U);
	vm_gap(vm, now);
}

/* The events that end the wait of an instruction word; a wait for a change takes either. */
static uint32_t vm_wait_events(uint16_t word)
{
	switch (word) {
	case VM_WORD(0xEA, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_BUTTON);
	case VM_WORD(0xEE, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_STORAGE_ACTIVE);
	case VM_WORD_WAIT_STORAGE_IDLE:
		return VM_EVENT(PNP_VM_EVENT_STORAGE_IDLE);
	case VM_WORD(0x01, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_CAPS_ON);
	case VM_WORD(0x02, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_CAPS_OFF);
	case VM_WORD(0x03, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_CAPS_ON) | VM_EVENT(PNP_VM_EVENT_CAPS_OFF);
	case VM_WORD(0x04, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_NUM_ON);
	case VM_WORD(0x05, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_NUM_OFF);
	case VM_WORD(0x06, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_NUM_ON) | VM_EVENT(PNP_VM_EVENT_NUM_OFF);
	case VM_WORD(0x07, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_SCROLL_ON);
	case VM_WORD(0x08, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_SCROLL_OFF);
	case VM_WORD(0x09, 0xEA):
		return VM_EVENT(PNP_VM_EVENT_SCROLL_ON) | VM_EVENT(PNP_VM_EVENT_SCROLL_OFF);
	default:
		/* No other word is classified as a wait. */
		return 0U;
	}
}

/*
 * A wait for an event. The machine is blocked before the port hears of the
 * wait, so that an event which the port delivers in that call ends the wait at
 * once. Without the port's wait member the payload ends, as at an instruction
 * that the machine cannot carry out: a caller that delivers no events must not
 * get a payload that waits for ever. A wait presses nothing: the gap, the hold
 * table and the modifier flag stay as they are.
 */
static enum pnp_vm_status vm_wait(struct pnp_vm *vm, uint32_t at)
{
	uint16_t word = vm_word(vm, at);

	if (vm->port == NULL || vm->port->wait == NULL) {
		return vm_end(vm, PNP_VM_FAULT_UNSUPPORTED, true);
	}

	/* An idle drive does not become inactive: the wait for that is over at once. */
	if (word == VM_WORD_WAIT_STORAGE_IDLE && vm_reserved_read(vm, VM_ID_STORAGE_ACTIVE) == 0U) {
		return PNP_VM_RUNNING;
	}

	vm->events = vm_wait_events(word);
	vm->state = VM_BLOCKED;
	vm->port->wait(vm->ctx, vm->events);

	return (vm->state == VM_BLOCKED) ? PNP_VM_BLOCKED : PNP_VM_RUNNING;
}

/*
 * Strikes the key of the next lock that a restore of the lock state has left,
 * once the gap is over: a keystroke without modifiers on top of the hold
 * table, which leaves the modifier flag as it is.
 */
static enum pnp_vm_status vm_restore_next(struct pnp_vm *vm, int64_t now)
{
	uint32_t lock = 0U;

	if (now < vm->next_press) {
		vm->deadline = vm->next_press;
		return PNP_VM_WAITING;
	}

	/* A restore that is not over has a lock left. */
	while ((vm->restore_locks & (1U << lock)) == 0U) {
		lock++;
	}

	vm->restore_locks &= (uint8_t)~(1U << lock);

	return vm_strike(vm, now, vm->restore_at, vm_lock_keys[lock], 0U);
}

/*
 * A restore of the lock state. Its first step reads the present and the saved
 * state of each lock once, before any wait for the gap, and keeps the locks
 * whose two values differ, one of them 0 and the other not; nothing is read
 * again. It then strikes their keys in the order of the locks. Whether it
 * strikes or not, it leaves the modifier flag as it is: what follows the
 * restore must not depend on the host's lock state. The restore is one
 * instruction: the button handler is not entered between its strokes.
 */
static enum pnp_vm_status vm_restore(struct pnp_vm *vm, int64_t now, uint32_t at)
{
	vm->restore_locks = 0U;
	vm->restore_at = at;

	for (uint32_t lock = 0U; lock < VM_ARRAY_SIZE(vm_lock_keys); lock++) {
		bool on = vm_reserved_read(vm, (uint16_t)(VM_ID_LOCKS + lock)) != 0U;
		bool saved = vm_reserved_read(vm, (uint16_t)(VM_ID_SAVED_LOCKS + lock)) != 0U;

		if (on != saved) {
			vm->restore_locks |= (uint8_t)(1U << lock);
		}
	}

	if (vm->restore_locks == 0U) {
		/* Nothing differs: the restore is over in this step. */
		return PNP_VM_RUNNING;
	}

	vm->state = VM_RESTORING;

	return vm_restore_next(vm, now);
}

/*
 * The depth of the call stack below which the frames belong to the payload
 * that the button handler interrupted: the handler does not end them.
 */
static uint16_t vm_mark(const struct pnp_vm *vm)
{
	return vm->handling ? vm->saved_depth : 0U;
}

/*
 * Enters the button handler that a request asked for, where the machine may
 * be interrupted, and saves what the handler interrupts. Elsewhere the request
 * waits: a keystroke that is down goes up first, a restore of the lock state
 * releases its last stroke first, and a wait for the button is not
 * interrupted by its handler.
 */
static void vm_enter(struct pnp_vm *vm, int64_t now)
{
	switch ((enum vm_state)vm->state) {
	case VM_DELAYING:
		if (now < vm->deadline) {
			vm->saved_left = vm->deadline - now;
		} else {
			/* A delay whose deadline has come is over. */
			vm->state = VM_READY;
		}
		break;
	case VM_BLOCKED:
		if ((vm->events & VM_EVENT(PNP_VM_EVENT_BUTTON)) != 0U) {
			return;
		}

		vm->saved_events = vm->events;
		vm->saved_over = false;
		break;
	case VM_ENDED:
		if (vm->fault != (uint8_t)PNP_VM_FAULT_NONE) {
			return;
		}
		break;
	case VM_STROKE_DOWN:
	case VM_RESTORING:
		return;
	case VM_READY:
	default:
		break;
	}

	vm->requested = false;
	vm->handling = true;
	vm->saved_id = vm->handler_id;
	vm->saved_depth = vm->depth;
	vm->saved_state = vm->state;
	vm->saved_flag = vm->flag;
	vm->saved_pc = vm->pc;
	vm->flag = false;
	vm->state = VM_READY;
	vm->pc = vm->handler;
	vm_trace(vm, PNP_VM_TRACE_HANDLER, vm->handler, 1U);
}

/*
 * Ends the button handler at its close: the call stack falls back to its
 * depth at the entry, and the machine returns to what the handler interrupted.
 * The rest of a delay counts from this step. A wait that is not over blocks
 * again; the port heard of it when it began.
 */
static enum pnp_vm_status vm_leave(struct pnp_vm *vm, int64_t now, uint32_t at)
{
	vm_trace(vm, PNP_VM_TRACE_HANDLER, at, 0U);
	vm->handling = false;
	vm->depth = vm->saved_depth;
	vm->pc = vm->saved_pc;
	vm->flag = vm->saved_flag;

	switch ((enum vm_state)vm->saved_state) {
	case VM_DELAYING:
		vm->state = VM_DELAYING;
		vm->deadline = vm_after(now, vm->saved_left);
		return PNP_VM_WAITING;
	case VM_BLOCKED:
		if (vm->saved_over) {
			return PNP_VM_RUNNING;
		}

		vm->events = vm->saved_events;
		vm->state = VM_BLOCKED;
		return PNP_VM_BLOCKED;
	case VM_ENDED:
		return vm_end(vm, PNP_VM_FAULT_NONE, false);
	case VM_READY:
	default:
		return PNP_VM_RUNNING;
	}
}

static enum pnp_vm_status vm_execute(struct pnp_vm *vm, int64_t now)
{
	uint32_t at = vm->pc;
	enum vm_kind kind = vm_classify(vm, at);
	uint32_t width = vm_width(vm, at, kind);
	uint32_t target;
	uint16_t value;

	if (width == 0U) {
		return vm_end(vm, PNP_VM_FAULT_TRUNCATED, false);
	}

	if (vm_presses(vm, at, kind) && now < vm->next_press) {
		/* The gap after the last release is not over: nothing happens yet. */
		vm->deadline = vm->next_press;
		return PNP_VM_WAITING;
	}

	vm_trace(vm, PNP_VM_TRACE_INSTRUCTION, at, vm_word(vm, at));
	vm->unsupported = false;
	vm->pc = at + width;

	switch (kind) {
	case VM_KEY:
		return vm_stroke(vm, now, at, vm_first(vm, at), vm_second(vm, at));
	case VM_SHORT:
		if (vm_short_is_stroke(vm, at)) {
			return vm_stroke(vm, now, at, 0U, vm_second(vm, at));
		}

		return vm_delay(vm, now, at, vm_second(vm, at));
	case VM_EXT_DELAY:
		/* Two words, the high one first; the high word counts 65,535 ms. */
		return vm_delay(vm, now, at,
				(uint32_t)vm_word(vm, at + 1U) * 65535U + vm_word(vm, at + 2U));
	case VM_DELAY_VAR:
		value = vm_slot_read(vm, at + 1U);
		if (vm->unsupported) {
			break;
		}

		return vm_delay(vm, now, at, value);
	case VM_FLAG:
		vm->flag = true;
		return PNP_VM_RUNNING;
	case VM_INJECT:
		return vm_stroke(vm, now, at, vm_first(vm, at + 1U), vm_second(vm, at + 1U));
	case VM_INJECT_VAR:
		/* The low byte of the value is the usage, the high byte the modifiers. */
		value = vm_slot_read(vm, at + 1U);
		if (vm->unsupported) {
			break;
		}

		return vm_stroke(vm, now, at, (uint8_t)value, (uint8_t)(value >> 8));
	case VM_HOLD:
	case VM_MOD_KEY_DOWN:
		vm_table_hold(vm, vm_first(vm, at + 1U), vm_second(vm, at + 1U));
		return PNP_VM_RUNNING;
	case VM_RELEASE:
	case VM_MOD_KEY_UP:
		vm_table_let_go(vm, now, vm_first(vm, at + 1U), vm_second(vm, at + 1U));
		return PNP_VM_RUNNING;
	case VM_KEY_DOWN:
		vm_table_hold(vm, vm_first(vm, at + 1U), 0U);
		return PNP_VM_RUNNING;
	case VM_KEY_UP:
		vm_table_let_go(vm, now, vm_first(vm, at + 1U), 0U);
		return PNP_VM_RUNNING;
	case VM_MOD_DOWN:
		vm_table_hold(vm, 0U, vm_second(vm, at + 1U));
		return PNP_VM_RUNNING;
	case VM_MOD_UP:
		vm_table_let_go(vm, now, 0U, vm_second(vm, at + 1U));
		return PNP_VM_RUNNING;
	case VM_RESET:
		vm->flag = false;
		vm_kbd_reset(vm);
		vm_gap(vm, now);
		return PNP_VM_RUNNING;
	case VM_ASSIGN:
		value = vm_slot_read(vm, at + 2U);
		if (width == 5U) {
			value = vm_operate(vm_word(vm, at + 4U), value, vm_slot_read(vm, at + 3U));
		}

		if (vm->unsupported) {
			break;
		}

		vm_slot_write(vm, at + 1U, value);
		return PNP_VM_RUNNING;
	case VM_BLOCK_OPEN:
		value = vm_slot_read(vm, at + 1U);
		if (vm->unsupported) {
			break;
		}

		if (value == 0U) {
			/* A false block: go on after its close. */
			target =
				vm_find_close(vm, at + width, VM_BLOCK_CLOSE, vm_word(vm, at + 2U));
			if (target == 0U) {
				return vm_end(vm, PNP_VM_FAULT_BLOCK, false);
			}

			vm->pc = target;
		}

		return PNP_VM_RUNNING;
	case VM_BLOCK_CLOSE:
		/*
		 * The close of the function that is running ends it; any other close is
		 * passed, and so is one that would end a call of the payload that the
		 * button handler interrupted.
		 */
		if (vm->depth > vm_mark(vm) &&
		    vm->frames[vm->depth - 1U].id == vm_word(vm, at + 1U)) {
			vm->depth--;
			vm->pc = vm->frames[vm->depth].resume;
		}

		return PNP_VM_RUNNING;
	case VM_JUMP:
		target = vm_word(vm, at + 1U);
		if (target > vm->units) {
			return vm_end(vm, PNP_VM_FAULT_TARGET, false);
		}

		vm->pc = target;
		return PNP_VM_RUNNING;
	case VM_CALL:
		target = vm_word(vm, at + 1U);
		if (target > vm->units) {
			return vm_end(vm, PNP_VM_FAULT_TARGET, false);
		}

		if (vm->depth == PNP_VM_CALL_DEPTH) {
			return vm_end(vm, PNP_VM_FAULT_STACK, true);
		}

		/* The unit before a function's body is the id of its block. */
		vm->frames[vm->depth].resume = (uint16_t)(at + width);
		vm->frames[vm->depth].id = (target > 0U) ? vm_word(vm, target - 1U) : 0U;
		vm->depth++;
		vm->pc = target;
		return PNP_VM_RUNNING;
	case VM_RETURN:
		/* Inside the button handler, a return does not end a call of the payload. */
		if (vm->depth > vm_mark(vm)) {
			vm->depth--;
			vm->pc = vm->frames[vm->depth].resume;
		}

		return PNP_VM_RUNNING;
	case VM_HANDLER_OPEN:
		/*
		 * The handler's definition: register the handler for the next request,
		 * say that there is one and pass over its body.
		 */
		target = vm_find_close(vm, at + width, VM_HANDLER_CLOSE, vm_word(vm, at + 1U));
		if (target == 0U) {
			return vm_end(vm, PNP_VM_FAULT_BLOCK, false);
		}

		vm->has_handler = true;
		vm->handler = at + width;
		vm->handler_id = vm_word(vm, at + 1U);
		vm_reserved_write(vm, PNP_VM_ID_BUTTON_USER_DEFINED, 1U);
		vm->pc = target;
		return PNP_VM_RUNNING;
	case VM_ATTACKMODE: {
		struct pnp_vm_attackmode mode;

		memset(&mode, 0, sizeof(mode));
		/* The low four bits of the mode word are the mode. */
		mode.mode = (enum pnp_vm_mode)(vm_first(vm, at) & 0x0FU);
		vm_attackmode(vm, at, &mode);
		if (vm->unsupported) {
			break;
		}

		if (vm->port != NULL && vm->port->attackmode != NULL) {
			vm->port->attackmode(vm->ctx, &mode);
		}

		return PNP_VM_RUNNING;
	}
	case VM_LED_OFF:
		vm_led(vm, PNP_VM_LED_OFF);
		return PNP_VM_RUNNING;
	case VM_LED_GREEN:
		vm_led(vm, PNP_VM_LED_GREEN);
		return PNP_VM_RUNNING;
	case VM_LED_RED:
		vm_led(vm, PNP_VM_LED_RED);
		return PNP_VM_RUNNING;
	case VM_SYSTEM_LEDS_ON:
	case VM_SYSTEM_LEDS_OFF:
		vm_reserved_write(vm, PNP_VM_ID_SYSTEM_LEDS_ENABLED,
				  (kind == VM_SYSTEM_LEDS_ON) ? 1U : 0U);
		return PNP_VM_RUNNING;
	case VM_BUTTON_ON:
	case VM_BUTTON_OFF:
		vm_reserved_write(vm, PNP_VM_ID_BUTTON_ENABLED, (kind == VM_BUTTON_ON) ? 1U : 0U);
		return PNP_VM_RUNNING;
	case VM_EXFIL:
		value = vm_slot_read(vm, at + 1U);
		if (vm->unsupported) {
			break;
		}

		if (vm->port != NULL && vm->port->exfil != NULL) {
			vm->port->exfil(vm->ctx, value);
		}

		return PNP_VM_RUNNING;
	case VM_STOP:
		return vm_end(vm, PNP_VM_FAULT_NONE, false);
	case VM_RESTART:
		/*
		 * Control starts over; registers, variables, held keys and the registered
		 * handler stay as they are. A running handler ends: what it interrupted
		 * is dropped.
		 */
		vm->pc = vm->start;
		vm->depth = 0U;
		vm->flag = false;
		vm->handling = false;
		return PNP_VM_RESTART;
	case VM_WAIT:
		return vm_wait(vm, at);
	case VM_LOCK_SAVE:
	case VM_LOCK_RESTORE:
		/*
		 * The lock state is the caller's. Without its lock_save member both
		 * statements end the payload, as instructions that the machine cannot
		 * carry out: a caller that keeps no lock state cannot save or restore
		 * it, and the payload must not run on as if it had.
		 */
		if (vm->port == NULL || vm->port->lock_save == NULL) {
			break;
		}

		if (kind == VM_LOCK_RESTORE) {
			return vm_restore(vm, now, at);
		}

		vm->port->lock_save(vm->ctx);
		return PNP_VM_RUNNING;
	case VM_HANDLER_CLOSE:
		/* The close of the running handler ends it; any other close is passed over. */
		if (vm->handling && vm_word(vm, at + 1U) == vm->saved_id) {
			return vm_leave(vm, now, at);
		}

		return PNP_VM_RUNNING;
	case VM_PAYLOAD_HIDE:
	case VM_PAYLOAD_RESTORE:
		/*
		 * The payload's file is the device's: the machine keeps nothing of it and
		 * hands each statement to the port. Without the payload_file member both
		 * statements end the payload, as for the lock state.
		 */
		if (vm->port == NULL || vm->port->payload_file == NULL) {
			break;
		}

		vm->port->payload_file(vm->ctx, (kind == VM_PAYLOAD_HIDE)
							? PNP_VM_PAYLOAD_FILE_HIDE
							: PNP_VM_PAYLOAD_FILE_RESTORE);
		return PNP_VM_RUNNING;
	case VM_MODE_SAVE:
	case VM_MODE_RESTORE:
		/*
		 * The same for the saved attack mode, with the mode_slot member. A restore
		 * is no attack mode statement: the caller changes what it presents in the
		 * call, and attackmode is not called.
		 */
		if (vm->port == NULL || vm->port->mode_slot == NULL) {
			break;
		}

		vm->port->mode_slot(vm->ctx, (kind == VM_MODE_SAVE) ? PNP_VM_MODE_SLOT_SAVE
								    : PNP_VM_MODE_SLOT_RESTORE);
		return PNP_VM_RUNNING;
	case VM_UNKNOWN:
		/* Nothing to do here: the unit is passed over. */
		return PNP_VM_RUNNING;
	default:
		break;
	}

	/* An instruction that the machine cannot execute ends the payload. */
	return vm_end(vm, PNP_VM_FAULT_UNSUPPORTED, true);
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
	vm->next_press = INT64_MIN;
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
	/* A request for the handler is carried out at the start of a step. */
	if (vm->requested) {
		vm_enter(vm, now_ms);
	}

	switch ((enum vm_state)vm->state) {
	case VM_ENDED:
		return PNP_VM_DONE;
	case VM_STROKE_DOWN:
		if (now_ms < vm->deadline) {
			return PNP_VM_WAITING;
		}

		/* The second half of a keystroke: its key goes up before the modifiers it added. */
		if (vm->stroke_modifiers != 0U) {
			vm_kbd_report(vm, 0U, vm->stroke_modifiers);
		}

		/* Back to the hold table alone. */
		vm_kbd_report(vm, 0U, 0U);
		vm_gap(vm, now_ms);
		/* A restore of the lock state goes on with its next stroke, if it has one left. */
		vm->state = (vm->restore_locks != 0U) ? VM_RESTORING : VM_READY;
		return PNP_VM_RUNNING;
	case VM_RESTORING:
		return vm_restore_next(vm, now_ms);
	case VM_DELAYING:
		if (now_ms < vm->deadline) {
			return PNP_VM_WAITING;
		}

		vm->state = VM_READY;
		break;
	case VM_BLOCKED:
		/* Only pnp_vm_event() ends a wait for an event. */
		return PNP_VM_BLOCKED;
	case VM_READY:
	default:
		break;
	}

	if (vm->pc >= vm->units) {
		return vm_end(vm, PNP_VM_FAULT_NONE, false);
	}

	return vm_execute(vm, now_ms);
}

int64_t pnp_vm_deadline(const struct pnp_vm *vm)
{
	return vm->deadline;
}

bool pnp_vm_event(struct pnp_vm *vm, enum pnp_vm_event event)
{
	bool ended = false;

	if (vm == NULL || (uint32_t)event > (uint32_t)PNP_VM_EVENT_SCROLL_OFF) {
		return false;
	}

	/* An event that no wait waits for is dropped: none is kept for a later wait. */
	if (vm->state == VM_BLOCKED && (vm->events & VM_EVENT(event)) != 0U) {
		/* The next step executes the instruction after the wait. */
		vm->state = VM_READY;
		ended = true;
	}

	/* A wait that the handler interrupted is marked as over: the payload goes on after it. */
	if (vm->handling && vm->saved_state == VM_BLOCKED && !vm->saved_over &&
	    (vm->saved_events & VM_EVENT(event)) != 0U) {
		vm->saved_over = true;
		ended = true;
	}

	return ended;
}

uint32_t pnp_vm_blocked_on(const struct pnp_vm *vm)
{
	if (vm == NULL || vm->state != VM_BLOCKED) {
		return 0U;
	}

	return vm->events;
}

bool pnp_vm_request_handler(struct pnp_vm *vm)
{
	/*
	 * A machine without a payload has registered no handler. A request is
	 * carried out or dropped, never queued. A payload that ended with a fault
	 * runs nothing more, and a wait for the button is not interrupted by the
	 * handler of that button.
	 */
	if (vm == NULL || !vm->has_handler || vm->requested || vm->handling ||
	    vm->fault != (uint8_t)PNP_VM_FAULT_NONE ||
	    (vm->state == VM_BLOCKED && (vm->events & VM_EVENT(PNP_VM_EVENT_BUTTON)) != 0U)) {
		return false;
	}

	vm->requested = true;

	return true;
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
