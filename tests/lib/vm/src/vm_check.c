/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <plugnpwn/vm.h>

#include "vm_check.h"

/* Room for a 64-bit number in decimal, and for a keyboard report in hexadecimal. */
#define VM_CHECK_DECIMAL_SIZE 21
#define VM_CHECK_REPORT_TEXT  (2 * PNP_VM_REPORT_SIZE + 1)

/* Room for the names of all events, joined by +, and a ? for bits that name no event. */
#define VM_CHECK_EVENTS_TEXT 96

/*
 * Room for an attack mode statement as text: three strings of 32 characters.
 * scripts/vm_vectors.py refuses an expected statement that does not fit, so
 * its limit follows this size.
 */
#define VM_CHECK_STATEMENT_SIZE 560

/* The word of the unit E8 E8, which brackets the register pool. */
#define VM_CHECK_BRACKET 0xE8E8U

/* The number of elements of an array. */
#define VM_CHECK_ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

/*
 * The reserved variables. When a case has the member reserved, every one of
 * them is compared at the end of the run: with the value that the case
 * states for it, or else with its value after pnp_vm_init().
 */
static const uint16_t vm_check_ids[PNP_VM_RESERVED_COUNT] = {
	0x4280, 0x4281, 0x4284, 0x4285, 0x4286, 0x4287, 0x4288, 0x4289, 0x4290, 0x4291, 0x4292,
	0x4293, 0x4294, 0x4295, 0x4296, 0x4297, 0x4298, 0x4299, 0x429A, 0x429B, 0x429C, 0x429D,
	0x429F, 0x42A0, 0x42A2, 0x42A3, 0x42A4, 0x42A8, 0x42F0, 0x42F1, 0x42F2, 0x42F3, 0x42F4,
	0x42F5, 0x42F6, 0x42F7, 0x42F8, 0x42F9, 0x42FA, 0x42FB, 0x42FC, 0x42FD, 0x42FE, 0x42FF,
};

/* The names of the events, in the order of enum pnp_vm_event, as a vector writes them. */
static const char *const vm_check_event_names[] = {
	"button", "storage_active", "storage_idle", "caps_on",    "caps_off",
	"num_on", "num_off",        "scroll_on",    "scroll_off",
};

/* One run of a case. */
struct vm_check {
	const struct vm_check_case *c;
	char *message;
	bool failed;
	/* The machine of the run, its copy of the image and the registers of that image. */
	const struct pnp_vm *vm;
	const uint8_t *image;
	uint32_t registers;
	/* The clock of the run, which starts at 0: vm_check_run() moves it. */
	int64_t now;
	/* The number of events of the case that have been delivered. */
	uint32_t delivered;
	/* An instruction has started. */
	bool started;
	/* What the machine has done so far. */
	uint64_t delay_ms;
	uint32_t strokes;
	uint32_t reports;
	uint32_t writes;
	uint32_t leds;
	uint32_t exfil;
	uint32_t attackmodes;
	uint32_t waits;
	uint32_t handlers;
	uint32_t lock_saves;
	uint32_t draws;
	uint32_t payload_files;
	uint32_t mode_slots;
};

/* Keeps the first difference of a run: it is the one worth reading. */
static void vm_check_fail(struct vm_check *check, const char *format, ...)
{
	va_list args;

	if (check->failed) {
		return;
	}

	check->failed = true;
	va_start(args, format);
	(void)vsnprintf(check->message, VM_CHECK_MESSAGE_SIZE, format, args);
	va_end(args);
}

/* A 64-bit number as text, without asking the C library for 64-bit formats. */
static const char *vm_check_decimal(uint64_t value, char text[VM_CHECK_DECIMAL_SIZE])
{
	char *digit = &text[VM_CHECK_DECIMAL_SIZE - 1];

	*digit = '\0';
	do {
		digit--;
		*digit = (char)('0' + (value % 10U));
		value /= 10U;
	} while (value != 0U);

	return digit;
}

static const char *vm_check_report_text(const uint8_t report[PNP_VM_REPORT_SIZE],
					char text[VM_CHECK_REPORT_TEXT])
{
	static const char digits[] = "0123456789abcdef";

	for (size_t i = 0U; i < PNP_VM_REPORT_SIZE; i++) {
		text[2U * i] = digits[report[i] >> 4];
		text[2U * i + 1U] = digits[report[i] & 0x0FU];
	}

	text[2U * PNP_VM_REPORT_SIZE] = '\0';

	return text;
}

/* A unit of an image as a word. */
static uint16_t vm_check_word(const uint8_t *image, uint32_t at)
{
	return (uint16_t)(image[2U * at] | (image[2U * at + 1U] << 8));
}

static void vm_check_port_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->reports++;
	char got[VM_CHECK_REPORT_TEXT];
	char want[VM_CHECK_REPORT_TEXT];
	char at[VM_CHECK_DECIMAL_SIZE];
	char due[VM_CHECK_DECIMAL_SIZE];

	if ((c->checks & VM_CHECK_REPORTS) == 0U) {
		return;
	}

	if (n >= c->report_count) {
		vm_check_fail(check, "report %u: %s at %s ms, none expected", (unsigned int)n,
			      vm_check_report_text(report, got),
			      vm_check_decimal((uint64_t)check->now, at));
		return;
	}

	if (c->reports[n].time != check->now ||
	    memcmp(c->reports[n].report, report, PNP_VM_REPORT_SIZE) != 0) {
		vm_check_fail(check, "report %u: %s at %s ms, expected %s at %s ms",
			      (unsigned int)n, vm_check_report_text(report, got),
			      vm_check_decimal((uint64_t)check->now, at),
			      vm_check_report_text(c->reports[n].report, want),
			      vm_check_decimal((uint64_t)c->reports[n].time, due));
	}
}

static void vm_check_port_led(void *ctx, enum pnp_vm_led led)
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->leds++;

	if ((c->checks & VM_CHECK_LEDS) == 0U) {
		return;
	}

	if (n >= c->led_count) {
		vm_check_fail(check, "LED command %u: %u, none expected", (unsigned int)n,
			      (unsigned int)led);
	} else if (c->leds[n] != (uint8_t)led) {
		vm_check_fail(check, "LED command %u: %u, expected %u", (unsigned int)n,
			      (unsigned int)led, (unsigned int)c->leds[n]);
	}
}

static void vm_check_port_exfil(void *ctx, uint16_t value)
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->exfil++;

	if ((c->checks & VM_CHECK_EXFIL) == 0U) {
		return;
	}

	if (n >= c->exfil_count) {
		vm_check_fail(check, "exfiltrated value %u: %x, none expected", (unsigned int)n,
			      (unsigned int)value);
	} else if (c->exfil[n] != value) {
		vm_check_fail(check, "exfiltrated value %u: %x, expected %x", (unsigned int)n,
			      (unsigned int)value, (unsigned int)c->exfil[n]);
	}
}

/* Adds formatted text to a string and returns the new length. */
static size_t vm_check_append(char *text, size_t size, size_t used, const char *format, ...)
{
	va_list args;
	int added;

	if (used >= size) {
		return used;
	}

	va_start(args, format);
	added = vsnprintf(&text[used], size - used, format, args);
	va_end(args);

	return (added > 0) ? used + (size_t)added : used;
}

/* The events of a wait as a vector writes them: their names, joined by +. */
static const char *vm_check_events_text(uint32_t events, char text[VM_CHECK_EVENTS_TEXT])
{
	size_t used = 0U;

	text[0] = '\0';
	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(vm_check_event_names); i++) {
		if ((events & (1U << i)) != 0U) {
			used = vm_check_append(text, VM_CHECK_EVENTS_TEXT, used, "%s%s",
					       (used == 0U) ? "" : "+", vm_check_event_names[i]);
		}
	}

	if (events == 0U || (events >> VM_CHECK_ARRAY_SIZE(vm_check_event_names)) != 0U) {
		(void)vm_check_append(text, VM_CHECK_EVENTS_TEXT, used, "%s?",
				      (used == 0U) ? "" : "+");
	}

	return text;
}

static size_t vm_check_append_string(char *text, size_t size, size_t used, const char *name,
				     const struct pnp_vm_string *string)
{
	if (!string->present) {
		return used;
	}

	used = vm_check_append(text, size, used, " %s=", name);
	for (size_t i = 0U; i < string->length; i++) {
		used = vm_check_append(text, size, used, "%s%x", (i == 0U) ? "" : ",",
				       (unsigned int)string->text[i]);
	}

	return used;
}

/* Whether a string keeps to its length: no character stands beyond it. */
static bool vm_check_string_ends(const struct pnp_vm_string *string)
{
	for (size_t i = string->length; i < PNP_VM_STRING_MAX; i++) {
		if (string->text[i] != 0U) {
			return false;
		}
	}

	return true;
}

/*
 * An attack mode statement as text: the mode as a number, then what the
 * statement carries, in this order and in hexadecimal:
 *
 *   3 vid=3412 pid=7856 man=41,42 prod=43 serial=31,32
 */
static void vm_check_port_attackmode(void *ctx, const struct pnp_vm_attackmode *mode)
{
	static char text[VM_CHECK_STATEMENT_SIZE];
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->attackmodes++;
	size_t used;

	if (!vm_check_string_ends(&mode->manufacturer) || !vm_check_string_ends(&mode->product) ||
	    !vm_check_string_ends(&mode->serial)) {
		vm_check_fail(check, "attack mode statement %u: a string goes on beyond its length",
			      (unsigned int)n);
		return;
	}

	if ((c->checks & VM_CHECK_ATTACKMODES) == 0U) {
		return;
	}

	used = vm_check_append(text, sizeof(text), 0U, "%u", (unsigned int)mode->mode);
	if (mode->has_vid) {
		used = vm_check_append(text, sizeof(text), used, " vid=%x",
				       (unsigned int)mode->vid);
	}

	if (mode->has_pid) {
		used = vm_check_append(text, sizeof(text), used, " pid=%x",
				       (unsigned int)mode->pid);
	}

	used = vm_check_append_string(text, sizeof(text), used, "man", &mode->manufacturer);
	used = vm_check_append_string(text, sizeof(text), used, "prod", &mode->product);
	(void)vm_check_append_string(text, sizeof(text), used, "serial", &mode->serial);

	if (n >= c->attackmode_count) {
		vm_check_fail(check, "attack mode statement %u: \"%.60s\", none expected",
			      (unsigned int)n, text);
	} else if (strcmp(c->attackmodes[n], text) != 0) {
		vm_check_fail(check, "attack mode statement %u: \"%.60s\", expected \"%.60s\"",
			      (unsigned int)n, text, c->attackmodes[n]);
	}
}

static bool vm_check_port_reserved_get(void *ctx, uint16_t id, uint16_t *value)
{
	const struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;

	for (uint32_t i = 0U; i < c->input_count; i++) {
		if (c->inputs[i].id == id) {
			*value = c->inputs[i].value;
			return true;
		}
	}

	return false;
}

static void vm_check_port_reserved_set(void *ctx, uint16_t id, uint16_t value)
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->writes++;

	if (pnp_vm_reserved(check->vm, id) != value) {
		vm_check_fail(check, "write %u: %x = %x is told before it is kept", (unsigned int)n,
			      (unsigned int)id, (unsigned int)value);
		return;
	}

	if ((c->checks & VM_CHECK_WRITES) == 0U) {
		return;
	}

	if (n >= c->write_count) {
		vm_check_fail(check, "write %u: %x = %x, none expected", (unsigned int)n,
			      (unsigned int)id, (unsigned int)value);
	} else if (c->writes[n].id != id || c->writes[n].value != value) {
		vm_check_fail(check, "write %u: %x = %x, expected %x = %x", (unsigned int)n,
			      (unsigned int)id, (unsigned int)value, (unsigned int)c->writes[n].id,
			      (unsigned int)c->writes[n].value);
	}
}

/*
 * Every instruction that runs is traced with its unit and its word, and must
 * start at a boundary, the first one at the first.
 */
static void vm_check_instruction(struct vm_check *check, uint32_t at, uint32_t word)
{
	const struct vm_check_case *c = check->c;
	uint32_t low = 0U;
	uint32_t high = c->boundary_count;
	bool first = !check->started;

	check->started = true;

	if (at >= c->size / 2U || word != vm_check_word(check->image, at)) {
		vm_check_fail(check, "the instruction at unit %u is traced with the word %x",
			      (unsigned int)at, (unsigned int)word);
		return;
	}

	/* A case without a boundary has failed at its framing. */
	if ((c->checks & VM_CHECK_BOUNDARIES) == 0U || c->boundary_count == 0U) {
		return;
	}

	if (first && at != c->boundaries[0]) {
		vm_check_fail(check, "the first instruction is at unit %u, expected %u",
			      (unsigned int)at, (unsigned int)c->boundaries[0]);
		return;
	}

	while (low < high) {
		uint32_t middle = low + (high - low) / 2U;

		if (c->boundaries[middle] == at) {
			return;
		}

		if (c->boundaries[middle] < at) {
			low = middle + 1U;
		} else {
			high = middle;
		}
	}

	vm_check_fail(check, "an instruction runs at unit %u, which is no boundary",
		      (unsigned int)at);
}

static void vm_check_stroke(struct vm_check *check, uint32_t key)
{
	const struct vm_check_case *c = check->c;
	uint32_t n = check->strokes++;

	if ((c->checks & VM_CHECK_STROKES) == 0U) {
		return;
	}

	if (n >= c->stroke_count) {
		vm_check_fail(check, "keystroke %u: %04x, none expected", (unsigned int)n,
			      (unsigned int)key);
	} else if (c->strokes[n] != key) {
		vm_check_fail(check, "keystroke %u: %04x, expected %04x", (unsigned int)n,
			      (unsigned int)key, (unsigned int)c->strokes[n]);
	}
}

static void vm_check_port_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	struct vm_check *check = ctx;

	switch (what) {
	case PNP_VM_TRACE_INSTRUCTION:
		vm_check_instruction(check, at, value);
		break;
	case PNP_VM_TRACE_DELAY:
		check->delay_ms += value;
		break;
	case PNP_VM_TRACE_STROKE:
		vm_check_stroke(check, value);
		break;
	default:
		break;
	}
}

static void vm_check_port_wait(void *ctx, uint32_t events)
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->waits++;
	char got[VM_CHECK_EVENTS_TEXT];
	char want[VM_CHECK_EVENTS_TEXT];
	char at[VM_CHECK_DECIMAL_SIZE];
	char due[VM_CHECK_DECIMAL_SIZE];

	/* The machine is blocked before it calls, so that the call can end the wait. */
	if (pnp_vm_blocked_on(check->vm) != events) {
		vm_check_fail(check, "wait %u: %s, while the machine is blocked on %s",
			      (unsigned int)n, vm_check_events_text(events, got),
			      vm_check_events_text(pnp_vm_blocked_on(check->vm), want));
		return;
	}

	if ((c->checks & VM_CHECK_WAITS) == 0U) {
		return;
	}

	if (n >= c->wait_count) {
		vm_check_fail(check, "wait %u: %s at %s ms, none expected", (unsigned int)n,
			      vm_check_events_text(events, got),
			      vm_check_decimal((uint64_t)check->now, at));
		return;
	}

	if (c->waits[n].time != check->now || c->waits[n].events != events) {
		vm_check_fail(check, "wait %u: %s at %s ms, expected %s at %s ms", (unsigned int)n,
			      vm_check_events_text(events, got),
			      vm_check_decimal((uint64_t)check->now, at),
			      vm_check_events_text(c->waits[n].events, want),
			      vm_check_decimal((uint64_t)c->waits[n].time, due));
	}
}

static void vm_check_port_lock_save(void *ctx)
{
	struct vm_check *check = ctx;

	check->lock_saves++;
}

/* The bounds that the port's contract allows. */
#define VM_CHECK_BOUND_MAX 65536U

/*
 * Gives the case's next number. A number that the case lacks, or one that is
 * not below the bound, fails the case: a vector gives the numbers that its
 * expectations were worked out from, so the machine must ask for exactly them.
 */
static uint32_t vm_check_port_random(void *ctx, uint32_t bound)
{
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->draws++;

	if (bound == 0U || bound > VM_CHECK_BOUND_MAX) {
		vm_check_fail(check, "draw %u: bound %u, which is not from 1 to %u",
			      (unsigned int)n, (unsigned int)bound, VM_CHECK_BOUND_MAX);
	} else if ((c->checks & VM_CHECK_BOUNDS) != 0U) {
		if (n >= c->bound_count) {
			vm_check_fail(check, "draw %u: bound %u, none expected", (unsigned int)n,
				      (unsigned int)bound);
		} else if (c->bounds[n] != bound) {
			vm_check_fail(check, "draw %u: bound %u, expected %u", (unsigned int)n,
				      (unsigned int)bound, (unsigned int)c->bounds[n]);
		}
	}

	if (n >= c->draw_count) {
		vm_check_fail(check, "draw %u: no number left for the bound %u", (unsigned int)n,
			      (unsigned int)bound);
		return 0U;
	}

	if (c->draws[n] >= bound) {
		vm_check_fail(check, "draw %u: %u, not below the bound %u", (unsigned int)n,
			      (unsigned int)c->draws[n], (unsigned int)bound);
		return 0U;
	}

	return c->draws[n];
}

/* The word of a vector for a value of a call of payload_file or mode_slot; ? for none. */
static const char *vm_check_call_word(const char *const words[2], uint8_t what)
{
	return (what < 2U) ? words[what] : "?";
}

/*
 * Compares call n of the member that a case lists the calls of, payload_file
 * or mode_slot: what it asks for, as the word of a vector, and the time of the
 * step. want is the case's call n, or NULL when the case lists fewer.
 */
static void vm_check_compare_call(struct vm_check *check, const char *member,
				  const char *const words[2], uint32_t n, uint8_t what,
				  const struct vm_check_call *want)
{
	char at[VM_CHECK_DECIMAL_SIZE];
	char due[VM_CHECK_DECIMAL_SIZE];

	if (want == NULL) {
		vm_check_fail(check, "%s %u: %s at %s ms, none expected", member, (unsigned int)n,
			      vm_check_call_word(words, what),
			      vm_check_decimal((uint64_t)check->now, at));
	} else if (want->time != check->now || want->what != what) {
		vm_check_fail(check, "%s %u: %s at %s ms, expected %s at %s ms", member,
			      (unsigned int)n, vm_check_call_word(words, what),
			      vm_check_decimal((uint64_t)check->now, at),
			      vm_check_call_word(words, want->what),
			      vm_check_decimal((uint64_t)want->time, due));
	}
}

static void vm_check_port_payload_file(void *ctx, enum pnp_vm_payload_file what)
{
	static const char *const words[] = {"hide", "restore"};
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->payload_files++;

	if ((c->checks & VM_CHECK_PAYLOAD_FILES) != 0U) {
		vm_check_compare_call(check, "payload_file", words, n, (uint8_t)what,
				      (n < c->payload_file_count) ? &c->payload_files[n] : NULL);
	}
}

static void vm_check_port_mode_slot(void *ctx, enum pnp_vm_mode_slot what)
{
	static const char *const words[] = {"save", "restore"};
	struct vm_check *check = ctx;
	const struct vm_check_case *c = check->c;
	uint32_t n = check->mode_slots++;

	if ((c->checks & VM_CHECK_MODE_SLOTS) != 0U) {
		vm_check_compare_call(check, "mode_slot", words, n, (uint8_t)what,
				      (n < c->mode_slot_count) ? &c->mode_slots[n] : NULL);
	}
}

/* The members of the port that every case has; vm_check_run() adds those of the case. */
static const struct pnp_vm_port vm_check_port = {
	.report = vm_check_port_report,
	.led = vm_check_port_led,
	.exfil = vm_check_port_exfil,
	.attackmode = vm_check_port_attackmode,
	.reserved_get = vm_check_port_reserved_get,
	.reserved_set = vm_check_port_reserved_set,
	.trace = vm_check_port_trace,
};

/*
 * The unit of the first instruction of a case's image, as the format has it:
 * the unit after the register pool, which two units E8 E8 bracket; unit 0
 * for an image without a pool and for a pool without its close.
 */
static uint32_t vm_check_start(const struct vm_check_case *c)
{
	uint32_t units = c->size / 2U;

	if (units == 0U || vm_check_word(c->image, 0U) != VM_CHECK_BRACKET) {
		return 0U;
	}

	for (uint32_t close = 1U; close < units; close++) {
		if (vm_check_word(c->image, close) == VM_CHECK_BRACKET) {
			return close + 1U;
		}
	}

	return 0U;
}

/*
 * Frames the image without running it: from the first instruction, one
 * instruction after the other, to the end of the image or to an instruction
 * that runs past it.
 */
static void vm_check_framing(struct vm_check *check, const struct pnp_vm *vm)
{
	const struct vm_check_case *c = check->c;
	uint32_t at = pnp_vm_start(vm);

	if ((c->checks & VM_CHECK_BOUNDARIES) == 0U) {
		return;
	}

	for (uint32_t i = 0U; i < c->boundary_count; i++) {
		uint32_t width;

		if (c->boundaries[i] != at) {
			vm_check_fail(check, "boundary %u: unit %u, expected %u", (unsigned int)i,
				      (unsigned int)at, (unsigned int)c->boundaries[i]);
			return;
		}

		width = pnp_vm_width(vm, at);
		if (width == 0U) {
			/* The end of the image, or an instruction that runs past it. */
			if (i + 1U != c->boundary_count) {
				vm_check_fail(
					check, "the framing ends at unit %u, expected %u next",
					(unsigned int)at, (unsigned int)c->boundaries[i + 1U]);
			}

			return;
		}

		at += width;
	}

	vm_check_fail(check, "boundary %u: unit %u, none expected", (unsigned int)c->boundary_count,
		      (unsigned int)at);
}

static const char *vm_check_end_name(uint8_t end)
{
	switch (end) {
	case VM_CHECK_DONE:
		return "done";
	case VM_CHECK_RUNNING:
		return "running";
	case VM_CHECK_RESTART:
		return "restart";
	case VM_CHECK_REFUSED:
		return "refused";
	case VM_CHECK_BLOCKED:
		return "blocked";
	default:
		return "?";
	}
}

static const char *vm_check_fault_name(uint8_t fault)
{
	switch (fault) {
	case PNP_VM_FAULT_NONE:
		return "none";
	case PNP_VM_FAULT_TRUNCATED:
		return "truncated";
	case PNP_VM_FAULT_POOL:
		return "pool";
	case PNP_VM_FAULT_BLOCK:
		return "block";
	case PNP_VM_FAULT_TARGET:
		return "target";
	case PNP_VM_FAULT_STACK:
		return "stack";
	case PNP_VM_FAULT_UNSUPPORTED:
		return "unsupported";
	default:
		return "?";
	}
}

static void vm_check_count(struct vm_check *check, uint32_t which, const char *what, uint32_t got,
			   uint32_t want)
{
	if ((check->c->checks & which) != 0U && got != want) {
		vm_check_fail(check, "%u %s, expected %u", (unsigned int)got, what,
			      (unsigned int)want);
	}
}

static bool vm_check_is_reserved(uint16_t id)
{
	for (size_t i = 0U; i < PNP_VM_RESERVED_COUNT; i++) {
		if (vm_check_ids[i] == id) {
			return true;
		}
	}

	return false;
}

/* The value that a case expects of a reserved variable at the end. */
static uint16_t vm_check_reserved(const struct vm_check_case *c, uint16_t id, uint16_t first)
{
	for (uint32_t i = 0U; i < c->reserved_count; i++) {
		if (c->reserved[i].id == id) {
			return c->reserved[i].value;
		}
	}

	return first;
}

/* Compares what is left when the run is over. */
static void vm_check_end(struct vm_check *check, const struct pnp_vm *vm, uint8_t end,
			 const uint16_t first[PNP_VM_RESERVED_COUNT])
{
	const struct vm_check_case *c = check->c;
	uint8_t fault = (uint8_t)pnp_vm_fault(vm);
	char got[VM_CHECK_DECIMAL_SIZE];
	char want[VM_CHECK_DECIMAL_SIZE];

	if (end != c->end || fault != c->fault) {
		vm_check_fail(check, "ended as %s with fault %s, expected %s with fault %s",
			      vm_check_end_name(end), vm_check_fault_name(fault),
			      vm_check_end_name(c->end), vm_check_fault_name(c->fault));
	}

	if ((c->checks & VM_CHECK_TIME) != 0U && check->now != c->time) {
		vm_check_fail(check, "ended at %s ms, expected %s ms",
			      vm_check_decimal((uint64_t)check->now, got),
			      vm_check_decimal((uint64_t)c->time, want));
	}

	if ((c->checks & VM_CHECK_DELAY) != 0U && check->delay_ms != c->delay_ms) {
		vm_check_fail(check, "delays of %s ms, expected %s ms",
			      vm_check_decimal(check->delay_ms, got),
			      vm_check_decimal(c->delay_ms, want));
	}

	vm_check_count(check, VM_CHECK_STROKES, "keystrokes", check->strokes, c->stroke_count);
	vm_check_count(check, VM_CHECK_REPORTS, "reports", check->reports, c->report_count);
	vm_check_count(check, VM_CHECK_WRITES, "writes", check->writes, c->write_count);
	vm_check_count(check, VM_CHECK_LEDS, "LED commands", check->leds, c->led_count);
	vm_check_count(check, VM_CHECK_EXFIL, "exfiltrated values", check->exfil, c->exfil_count);
	vm_check_count(check, VM_CHECK_ATTACKMODES, "attack mode statements", check->attackmodes,
		       c->attackmode_count);
	vm_check_count(check, VM_CHECK_WAITS, "calls of wait", check->waits, c->wait_count);
	vm_check_count(check, VM_CHECK_HANDLERS, "requests for the handler", check->handlers,
		       c->handler_count);
	vm_check_count(check, VM_CHECK_LOCK_SAVES, "calls of lock_save", check->lock_saves,
		       c->lock_saves);
	vm_check_count(check, VM_CHECK_BOUNDS, "calls of random", check->draws, c->bound_count);
	vm_check_count(check, VM_CHECK_PAYLOAD_FILES, "calls of payload_file", check->payload_files,
		       c->payload_file_count);
	vm_check_count(check, VM_CHECK_MODE_SLOTS, "calls of mode_slot", check->mode_slots,
		       c->mode_slot_count);

	if (end == VM_CHECK_REFUSED) {
		return;
	}

	/* The first instruction belongs to the image: the run does not move it. */
	if (pnp_vm_start(vm) != vm_check_start(c)) {
		vm_check_fail(check, "after the run the first instruction is unit %u, expected %u",
			      (unsigned int)pnp_vm_start(vm), (unsigned int)vm_check_start(c));
	}

	if ((c->checks & VM_CHECK_REGISTERS) != 0U) {
		if (c->register_count != check->registers) {
			vm_check_fail(check, "registers: the pool has %u, the case lists %u",
				      (unsigned int)check->registers,
				      (unsigned int)c->register_count);
			return;
		}

		/* Register k is unit k of the image. */
		for (uint32_t k = 1U; k <= c->register_count; k++) {
			uint16_t value = vm_check_word(check->image, k);

			if (value != c->registers[k - 1U]) {
				vm_check_fail(check, "register %u: %x, expected %x",
					      (unsigned int)k, (unsigned int)value,
					      (unsigned int)c->registers[k - 1U]);
			}
		}
	}

	/* A payload writes its registers and nothing else of its image. */
	for (uint32_t i = 0U; i < c->size; i++) {
		bool is_register = i >= 2U && i < 2U * (check->registers + 1U);

		if (!is_register && check->image[i] != c->image[i]) {
			vm_check_fail(check, "byte %u of the image is %02x, it was %02x",
				      (unsigned int)i, (unsigned int)check->image[i],
				      (unsigned int)c->image[i]);
			break;
		}
	}

	if ((c->checks & VM_CHECK_RESERVED) != 0U) {
		for (uint32_t i = 0U; i < c->reserved_count; i++) {
			if (!vm_check_is_reserved(c->reserved[i].id)) {
				vm_check_fail(check,
					      "the case states %x, which is no reserved variable",
					      (unsigned int)c->reserved[i].id);
			}
		}

		for (size_t i = 0U; i < PNP_VM_RESERVED_COUNT; i++) {
			uint16_t id = vm_check_ids[i];
			uint16_t value = pnp_vm_reserved(vm, id);
			uint16_t expected = vm_check_reserved(c, id, first[i]);

			if (value != expected) {
				vm_check_fail(check, "reserved variable %x: %x, expected %x",
					      (unsigned int)id, (unsigned int)value,
					      (unsigned int)expected);
			}
		}
	}
}

/*
 * The machine of every run and of every check of the interface: pnp_vm_init()
 * prepares it anew each time. One machine keeps the memory of the suite
 * small, also with the most call frames that the options allow.
 */
static struct pnp_vm vm_check_machine;

/* Asks for the button handler, and compares the answer with the case's. */
static void vm_check_request(struct vm_check *check, struct pnp_vm *vm)
{
	const struct vm_check_case *c = check->c;
	uint32_t n = check->handlers++;
	bool taken = pnp_vm_request_handler(vm);

	if ((c->checks & VM_CHECK_HANDLERS) == 0U) {
		return;
	}

	if (n >= c->handler_count) {
		vm_check_fail(check, "request %u for the handler: %s, none expected",
			      (unsigned int)n, taken ? "true" : "false");
	} else if (c->handlers[n] != taken) {
		vm_check_fail(check, "request %u for the handler: %s, expected %s", (unsigned int)n,
			      taken ? "true" : "false", c->handlers[n] ? "true" : "false");
	}
}

/*
 * Delivers, in order, every event of the case whose time is not after the
 * clock, and makes each request for the handler that comes among them.
 */
static void vm_check_deliver(struct vm_check *check, struct pnp_vm *vm)
{
	const struct vm_check_case *c = check->c;

	while (check->delivered < c->event_count &&
	       c->events[check->delivered].time <= check->now) {
		uint8_t event = c->events[check->delivered].event;

		if (event == VM_CHECK_HANDLER) {
			vm_check_request(check, vm);
		} else {
			(void)pnp_vm_event(vm, (enum pnp_vm_event)event);
		}

		check->delivered++;
	}
}

/*
 * Moves the clock after a step that did not restart the payload. A wait for a
 * time takes the clock to its deadline, or to the next event when that comes
 * first; a wait for an event, and the end of the payload, take it to the next
 * event. Returns the end of the run when it is over, VM_CHECK_RUNNING while it
 * goes on.
 */
static uint8_t vm_check_move_clock(struct vm_check *check, const struct pnp_vm *vm,
				   enum pnp_vm_status status)
{
	const struct vm_check_case *c = check->c;
	bool pending = check->delivered < c->event_count;
	int64_t next = pending ? c->events[check->delivered].time : 0;

	/* A step says that the machine is blocked exactly when it is. */
	if (status == PNP_VM_BLOCKED && pnp_vm_blocked_on(vm) == 0U) {
		vm_check_fail(check, "a step returned blocked, and the machine is not blocked");
	} else if (status != PNP_VM_BLOCKED && pnp_vm_blocked_on(vm) != 0U) {
		vm_check_fail(check, "a step returned %u, and the machine is blocked",
			      (unsigned int)status);
	}

	switch (status) {
	case PNP_VM_WAITING:
		check->now = (pending && next < pnp_vm_deadline(vm)) ? next : pnp_vm_deadline(vm);
		return VM_CHECK_RUNNING;
	case PNP_VM_BLOCKED:
	case PNP_VM_DONE:
		if (!pending) {
			return (status == PNP_VM_DONE) ? VM_CHECK_DONE : VM_CHECK_BLOCKED;
		}

		check->now = next;
		return VM_CHECK_RUNNING;
	default:
		return VM_CHECK_RUNNING;
	}
}

bool vm_check_run(const struct vm_check_case *c, char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check check = {.c = c, .message = message};
	/* The port lives as long as the run, as the context of its calls does. */
	struct pnp_vm_port port = vm_check_port;
	uint16_t first[PNP_VM_RESERVED_COUNT] = {0};
	uint8_t end = VM_CHECK_RUNNING;
	uint32_t restarts = 0U;
	uint8_t *image;

	message[0] = '\0';

	if (c->size > vm_check_buffer_size) {
		vm_check_fail(&check, "the image does not fit the buffer");
		return false;
	}

	/*
	 * The machine writes to the image: every run gets a copy of its own. The
	 * copy ends where the buffer ends, so that a read past the end of the
	 * image leaves the buffer, where an address sanitiser sees it.
	 */
	image = &vm_check_buffer[vm_check_buffer_size - c->size];
	if (c->size > 0U) {
		memcpy(image, c->image, c->size);
	}

	check.vm = vm;
	check.image = image;

	/* A case with events, if only an empty list, gives the port wait. */
	if (c->port_wait) {
		port.wait = vm_check_port_wait;
	}

	if (c->port_lock_save) {
		port.lock_save = vm_check_port_lock_save;
	}

	/* A case with draws, if only an empty list, gives the port random. */
	if (c->port_random) {
		port.random = vm_check_port_random;
	}

	if (c->port_payload_file) {
		port.payload_file = vm_check_port_payload_file;
	}

	if (c->port_mode_slot) {
		port.mode_slot = vm_check_port_mode_slot;
	}

	if (pnp_vm_init(vm, &port, &check, image, c->size) != 0) {
		end = VM_CHECK_REFUSED;

		/* A machine that refused its image holds a payload that has ended. */
		if (pnp_vm_step(vm, check.now) != PNP_VM_DONE) {
			vm_check_fail(&check, "a machine that refused its image has not ended");
		}
	} else {
		uint32_t start = vm_check_start(c);

		if (pnp_vm_start(vm) != start) {
			vm_check_fail(&check, "the first instruction is unit %u, expected %u",
				      (unsigned int)pnp_vm_start(vm), (unsigned int)start);
		}

		/* A pool is two brackets and the registers between them. */
		check.registers = (start >= 2U) ? start - 2U : 0U;
		vm_check_framing(&check, vm);

		for (size_t i = 0U; i < PNP_VM_RESERVED_COUNT; i++) {
			first[i] = pnp_vm_reserved(vm, vm_check_ids[i]);
		}
	}

	for (uint32_t step = 0U; end == VM_CHECK_RUNNING && step < c->steps; step++) {
		enum pnp_vm_status status;

		vm_check_deliver(&check, vm);
		status = pnp_vm_step(vm, check.now);

		if (status == PNP_VM_WAITING && pnp_vm_deadline(vm) <= check.now) {
			vm_check_fail(&check, "a wait that does not end in the future");
			break;
		}

		if (status == PNP_VM_RESTART) {
			if (restarts == c->restarts) {
				end = VM_CHECK_RESTART;
			}

			restarts++;
		} else {
			end = vm_check_move_clock(&check, vm, status);
		}
	}

	vm_check_end(&check, vm, end, first);

	return !check.failed;
}

/* What follows checks the interface directly. */

/* Whether an expectation holds. One that does not leaves its text as the message. */
static bool vm_check_expect(char message[VM_CHECK_MESSAGE_SIZE], bool holds, const char *text)
{
	if (!holds) {
		(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "%s", text);
	}

	return holds;
}

/*
 * Whether a machine that held a payload holds none after pnp_vm_init()
 * refused an image: it has ended without a fault, it has no instruction, and
 * its reserved variables have their start values.
 */
static bool vm_check_refused(char message[VM_CHECK_MESSAGE_SIZE], struct pnp_vm *vm, uint8_t *image,
			     size_t size)
{
	uint8_t good[4] = {0x04, 0x00, 0x05, 0x00};

	return vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, good, sizeof(good)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_init(vm, NULL, NULL, image, size) == -EINVAL &&
				       pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_NONE &&
				       !pnp_vm_mode_first(vm) && pnp_vm_width(vm, 0U) == 0U,
			       "a machine whose image was refused still holds a payload") &&
	       vm_check_expect(message, pnp_vm_reserved(vm, PNP_VM_ID_BUTTON_ENABLED) == 1U,
			       "a reserved variable lacks its start value after a refused image");
}

/*
 * pnp_vm_init() refuses what it must before it reads the image, and a machine
 * whose image it refused holds no payload, whatever the reason.
 */
static bool vm_check_arguments(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	uint8_t image[4] = {0x04, 0x00, 0x05, 0x00};

	/* Of an image without a pool pnp_vm_init() reads one unit: the sizes below are safe. */
	return vm_check_expect(message,
			       pnp_vm_init(NULL, NULL, NULL, image, sizeof(image)) == -EINVAL,
			       "pnp_vm_init() accepts a NULL machine") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, NULL, sizeof(image)) == -EINVAL,
			       "pnp_vm_init() accepts a NULL image") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, 0U) == -EINVAL,
			       "pnp_vm_init() accepts an image of no bytes") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, 3U) == -EINVAL,
			       "pnp_vm_init() accepts an image of odd length") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, 131072U) == -EINVAL,
			       "pnp_vm_init() accepts an image of 65,536 units") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, 131070U) == 0,
			       "pnp_vm_init() refuses an image of 65,535 units") &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message, pnp_vm_start(vm) == 0U,
			       "an image without a pool does not start at its first unit") &&
	       vm_check_expect(message, pnp_vm_width(vm, 1U) == 1U,
			       "the width of a keystroke is not 1") &&
	       vm_check_expect(message, pnp_vm_width(vm, 2U) == 0U,
			       "a unit beyond the image has a width") &&
	       vm_check_refused(message, vm, NULL, sizeof(image)) &&
	       vm_check_refused(message, vm, image, 0U) &&
	       vm_check_refused(message, vm, image, 3U) &&
	       vm_check_refused(message, vm, image, 131072U);
}

/*
 * An image of up to four units, whether pnp_vm_init() takes it, and whether
 * pnp_vm_mode_first() says that the payload starts with its attack mode.
 */
struct vm_check_first {
	uint8_t image[8];
	uint8_t size;
	bool taken;
	bool mode;
};

/*
 * Whether what pnp_vm_mode_first() says stays as it is over the steps of a
 * payload, to its end. Some payloads never end: a few steps are enough.
 */
static bool vm_check_mode_stays(struct pnp_vm *vm, bool mode)
{
	int64_t now = 0;

	for (int step = 0; step < 8; step++) {
		enum pnp_vm_status status = pnp_vm_step(vm, now);

		if (pnp_vm_mode_first(vm) != mode) {
			return false;
		}

		if (status == PNP_VM_DONE) {
			break;
		}

		if (status == PNP_VM_WAITING) {
			now = pnp_vm_deadline(vm);
		}
	}

	return true;
}

/*
 * Every kind of instruction as the first one of a payload: only an attack
 * mode statement that ends within the image is the payload's attack mode, and
 * the payload's steps do not change that. A machine without a payload has
 * none.
 */
static bool vm_check_mode_first(char message[VM_CHECK_MESSAGE_SIZE])
{
	static const struct vm_check_first firsts[] = {
		/* The flag, an assignment, a block, a jump, a call, a return. */
		{{0xE6, 0xE9, 0x04, 0x00}, 4U, true, false},
		{{0xE8, 0x01, 0x80, 0x42, 0x67, 0x42, 0x00, 0x00}, 8U, true, false},
		{{0xEF, 0xEF, 0x68, 0x42, 0x00, 0x01, 0x04, 0x00}, 8U, true, false},
		{{0x1F, 0xF4, 0x00, 0x01, 0x04, 0x00}, 6U, true, false},
		{{0xF8, 0xF8, 0x02, 0x00, 0x04, 0x00}, 6U, true, false},
		{{0xF7, 0xF7, 0x02, 0x00, 0x04, 0x00}, 6U, true, false},
		{{0xFD, 0xFD, 0x04, 0x00}, 4U, true, false},
		/* The handler's definition and its close. */
		{{0xEA, 0xEE, 0x00, 0x01, 0xEB, 0xF4, 0x00, 0x01}, 8U, true, false},
		{{0xEB, 0xF4, 0x00, 0x01, 0x04, 0x00}, 6U, true, false},
		/* The four on and off commands, a unit that is passed over. */
		{{0x01, 0xED, 0x04, 0x00}, 4U, true, false},
		{{0x02, 0xED, 0x04, 0x00}, 4U, true, false},
		{{0xEC, 0xEE, 0x04, 0x00}, 4U, true, false},
		{{0xEB, 0xEE, 0x04, 0x00}, 4U, true, false},
		{{0xFF, 0xFF, 0x04, 0x00}, 4U, true, false},
		/* A keystroke, the delays, a raw unit and a slot as keystrokes. */
		{{0x04, 0x00, 0xE6, 0xE9}, 4U, true, false},
		{{0x00, 0x14, 0xE6, 0xE9}, 4U, true, false},
		{{0x00, 0x00, 0xE6, 0xE9}, 4U, true, false},
		{{0xE8, 0xE9, 0x00, 0x00, 0x01, 0x00, 0xE6, 0xE9}, 8U, true, false},
		{{0xE7, 0xE9, 0x68, 0x42, 0xE6, 0xE9}, 6U, true, false},
		{{0xE9, 0xE8, 0x04, 0x00, 0xE6, 0xE9}, 6U, true, false},
		{{0xE9, 0xE9, 0x68, 0x42, 0xE6, 0xE9}, 6U, true, false},
		/* The hold table and the reset. */
		{{0xFF, 0xF8, 0x04, 0x00, 0xE6, 0xE9}, 6U, true, false},
		{{0xEE, 0xE8, 0x04, 0x00, 0xE6, 0xE9}, 6U, true, false},
		{{0x0A, 0xEA, 0x04, 0x00, 0xE6, 0xE9}, 6U, true, false},
		{{0x0B, 0xEA, 0x04, 0x00, 0xE6, 0xE9}, 6U, true, false},
		{{0x0C, 0xEA, 0x00, 0x02, 0xE6, 0xE9}, 6U, true, false},
		{{0x0F, 0xEA, 0x00, 0x02, 0xE6, 0xE9}, 6U, true, false},
		{{0x0D, 0xEA, 0x04, 0x02, 0xE6, 0xE9}, 6U, true, false},
		{{0x0E, 0xEA, 0x04, 0x02, 0xE6, 0xE9}, 6U, true, false},
		{{0x04, 0xED, 0xE6, 0xE9}, 4U, true, false},
		/* The LED colours, exfiltration, stop, restart, what needs the device. */
		{{0xEA, 0xED, 0xE6, 0xE9}, 4U, true, false},
		{{0xEB, 0xED, 0xE6, 0xE9}, 4U, true, false},
		{{0xEC, 0xED, 0xE6, 0xE9}, 4U, true, false},
		{{0xF6, 0xE9, 0x68, 0x42, 0xE6, 0xE9}, 6U, true, false},
		{{0xEB, 0xF1, 0xE6, 0xE9}, 4U, true, false},
		{{0xEA, 0xF1, 0xE6, 0xE9}, 4U, true, false},
		{{0xEA, 0xEA, 0xE6, 0xE9}, 4U, true, false},
		{{0xEB, 0xEB, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 8U, true, false},
		/* Hiding and restoring the payload's file, saving and restoring the attack mode. */
		{{0xF8, 0xE9, 0xE6, 0xE9}, 4U, true, false},
		{{0xF9, 0xE9, 0xE6, 0xE9}, 4U, true, false},
		{{0xEA, 0xE9, 0xE6, 0xE9}, 4U, true, false},
		{{0xEB, 0xE9, 0xE6, 0xE9}, 4U, true, false},
		/* A keystroke before attack mode HID. */
		{{0x04, 0x00, 0xF1, 0xF1, 0xF1, 0xF1}, 6U, true, false},
		/* The four attack modes, then with a vendor id, an empty string, after a pool. */
		{{0xF0, 0xF0, 0xF0, 0xF0, 0x04, 0x00}, 6U, true, true},
		{{0xF1, 0xF1, 0xF1, 0xF1, 0x04, 0x00}, 6U, true, true},
		{{0xF2, 0xF2, 0xF2, 0xF2, 0x04, 0x00}, 6U, true, true},
		{{0xF3, 0xF3, 0xF3, 0xF3, 0x04, 0x00}, 6U, true, true},
		{{0xF1, 0xF1, 0xF5, 0xF5, 0x01, 0x00, 0xF1, 0xF1}, 8U, true, true},
		{{0xF2, 0xF2, 0xFA, 0xFA, 0xFA, 0xFA, 0xF2, 0xF2}, 8U, true, true},
		{{0xE8, 0xE8, 0xE8, 0xE8, 0xF3, 0xF3, 0xF3, 0xF3}, 8U, true, true},
		/* Refused after a statement: no byte, and an odd number of bytes. */
		{{0xF1, 0xF1, 0xF1, 0xF1}, 0U, false, false},
		{{0xF1, 0xF1, 0xF1, 0xF1}, 3U, false, false},
		/* Statements that run past the end: alone, at a vendor id, in a string. */
		{{0xF1, 0xF1}, 2U, true, false},
		{{0xF1, 0xF1, 0xF5, 0xF5}, 4U, true, false},
		{{0xF3, 0xF3, 0xF9, 0xF9, 0x41, 0x00, 0xF3, 0xF3}, 8U, true, false},
		/* A pool without its close, and a pool with nothing after it. */
		{{0xE8, 0xE8, 0x00, 0x00}, 4U, true, false},
		{{0xE8, 0xE8, 0x00, 0x00, 0xE8, 0xE8}, 6U, true, false},
		/*
		 * The last one again, as an image that fills the array, as it must:
		 * a read past the image is then a read past the array, which the
		 * address sanitiser of the host run stops.
		 */
		{{0xE8, 0xE8, 0x00, 0x00, 0x00, 0x00, 0xE8, 0xE8}, 8U, true, false},
	};
	struct pnp_vm *vm = &vm_check_machine;
	uint8_t image[sizeof(firsts[0].image)];

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(firsts); i++) {
		memcpy(image, firsts[i].image, sizeof(image));

		if ((pnp_vm_init(vm, NULL, NULL, image, firsts[i].size) == 0) != firsts[i].taken) {
			(void)snprintf(message, VM_CHECK_MESSAGE_SIZE,
				       "first instruction %u: pnp_vm_init() %s the image",
				       (unsigned int)i, firsts[i].taken ? "refuses" : "takes");
			return false;
		}

		if (pnp_vm_mode_first(vm) != firsts[i].mode) {
			(void)snprintf(message, VM_CHECK_MESSAGE_SIZE,
				       "first instruction %u, %02x %02x: pnp_vm_mode_first() %s",
				       (unsigned int)i, (unsigned int)image[0],
				       (unsigned int)image[1],
				       firsts[i].mode ? "says false" : "says true");
			return false;
		}

		if (!vm_check_mode_stays(vm, firsts[i].mode)) {
			(void)snprintf(message, VM_CHECK_MESSAGE_SIZE,
				       "first instruction %u, %02x %02x: what pnp_vm_mode_first() "
				       "says changes while the payload runs",
				       (unsigned int)i, (unsigned int)firsts[i].image[0],
				       (unsigned int)firsts[i].image[1]);
			return false;
		}
	}

	return true;
}

struct vm_check_counter {
	uint32_t reports;
};

static void vm_check_count_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	struct vm_check_counter *counter = ctx;

	(void)report;
	counter->reports++;
}

static const struct pnp_vm_port vm_check_counting_port = {
	.report = vm_check_count_report,
};

/*
 * A step before a deadline or inside the gap changes nothing, a late step
 * counts from its own time, a step after the end does nothing, and the time
 * may start anywhere.
 */
static bool vm_check_deadlines(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	uint8_t image[4] = {0x04, 0x00, 0x05, 0x00};
	const int64_t start = -1000000;
	/* The last time before the release is due; with a key-down time of 1 ms, the start. */
	const int64_t early = start + PNP_VM_KEY_DOWN_MS - 1;
	const int64_t late = start + PNP_VM_KEY_DOWN_MS + 100;
	/* The last time inside the gap; with a gap of 1 ms, the release. */
	const int64_t inside = late + PNP_VM_KEY_GAP_MS - 1;
	/* Long after the gap has ended. */
	const int64_t later = late + PNP_VM_KEY_GAP_MS + 30;
	const int64_t end = later + PNP_VM_KEY_DOWN_MS;

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_counting_port, &counter, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, start) == PNP_VM_WAITING && counter.reports == 1U,
			       "the first keystroke does not start at the first step") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == start + PNP_VM_KEY_DOWN_MS,
			       "the release is not due after the key-down time") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, early) == PNP_VM_WAITING && counter.reports == 1U,
			       "a step before the deadline does something") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == start + PNP_VM_KEY_DOWN_MS,
			       "a step before the deadline moves the deadline") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, late) == PNP_VM_RUNNING && counter.reports == 2U,
			       "a late step does not release the key") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, late) == PNP_VM_WAITING && counter.reports == 2U,
			       "the next keystroke does not wait for the gap") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == late + PNP_VM_KEY_GAP_MS,
			       "the gap does not count from the release") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, inside) == PNP_VM_WAITING && counter.reports == 2U,
			       "a step inside the gap does something") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == late + PNP_VM_KEY_GAP_MS,
			       "a step inside the gap moves its end") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, later) == PNP_VM_WAITING && counter.reports == 3U,
			       "the next keystroke does not start after the gap") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == end,
			       "a keystroke after the gap does not count from its own step") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, end) == PNP_VM_RUNNING && counter.reports == 4U,
			       "the second keystroke is not released") &&
	       vm_check_expect(message, pnp_vm_step(vm, end) == PNP_VM_DONE,
			       "the payload does not end after its last unit") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, end + 1000) == PNP_VM_DONE && counter.reports == 4U,
			       "a step after the end does something") &&
	       vm_check_expect(message, pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			       "a clean end has a fault");
}

/*
 * A delay waits until its deadline, whatever is stepped before; the step at
 * the deadline goes on to the next instruction. A delay after a late step,
 * and the instruction after a delay whose end is stepped late, count from
 * that step.
 */
static bool vm_check_delay(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/* A delay of 20 ms, a keystroke, a delay of 20 ms, a keystroke. */
	uint8_t image[8] = {0x00, 0x14, 0x04, 0x00, 0x00, 0x14, 0x05, 0x00};
	/* The keystroke goes down at 120; this is long after its release is due. */
	const int64_t late = 120 + PNP_VM_KEY_DOWN_MS + 180;
	/* Long after the second delay and the gap have ended. */
	const int64_t later = late + 20 + PNP_VM_KEY_GAP_MS + 30;

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_counting_port, &counter, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 100) == PNP_VM_WAITING && pnp_vm_deadline(vm) == 120,
			       "a delay does not wait for its length") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 119) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == 120 && counter.reports == 0U,
			       "a step before the end of a delay does something") &&
	       vm_check_expect(
		       message, pnp_vm_step(vm, 120) == PNP_VM_WAITING && counter.reports == 1U,
		       "the step at the end of a delay does not run the next instruction") &&
	       vm_check_expect(message, pnp_vm_deadline(vm) == 120 + PNP_VM_KEY_DOWN_MS,
			       "the keystroke after a delay does not start at that step") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, late) == PNP_VM_RUNNING && counter.reports == 2U,
			       "a late step does not release the key") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, late) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == late + 20,
			       "a delay after a late step does not count from that step") &&
	       vm_check_expect(
		       message,
		       pnp_vm_step(vm, later) == PNP_VM_WAITING && counter.reports == 3U &&
			       pnp_vm_deadline(vm) == later + PNP_VM_KEY_DOWN_MS,
		       "a late step at the end of a delay does not count from its own time");
}

/*
 * Whether the gap that an image starts just before the last time ends at the
 * last time. The first of the given steps runs at the given time, the others
 * at the time before the last one, and the image lets a key go in the last of
 * them. The next step presses a key: it must wait for the gap and send
 * nothing.
 */
static bool vm_check_gap_ends(char message[VM_CHECK_MESSAGE_SIZE], struct pnp_vm *vm,
			      uint8_t *image, size_t size, int64_t first, int steps,
			      const char *text)
{
	const int64_t before = INT64_MAX - 1;
	struct vm_check_counter counter = {0};
	uint32_t sent;

	if (!vm_check_expect(message,
			     pnp_vm_init(vm, &vm_check_counting_port, &counter, image, size) == 0,
			     "pnp_vm_init() refuses a good image")) {
		return false;
	}

	(void)pnp_vm_step(vm, first);
	for (int step = 1; step < steps; step++) {
		(void)pnp_vm_step(vm, before);
	}

	sent = counter.reports;

	return vm_check_expect(message,
			       pnp_vm_step(vm, before) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == INT64_MAX && counter.reports == sent,
			       text);
}

/*
 * Whether the gap that an image starts at an ordinary time lasts for the gap
 * time, which need not be the key-down time. All of the given steps run at
 * one time, and the image lets a key go in the last of them. The next step,
 * at the same time, presses a key: it must wait for the gap and send nothing.
 */
static bool vm_check_gap_lasts(char message[VM_CHECK_MESSAGE_SIZE], struct pnp_vm *vm,
			       uint8_t *image, size_t size, int steps, const char *text)
{
	const int64_t now = 1000;
	struct vm_check_counter counter = {0};
	uint32_t sent;

	if (!vm_check_expect(message,
			     pnp_vm_init(vm, &vm_check_counting_port, &counter, image, size) == 0,
			     "pnp_vm_init() refuses a good image")) {
		return false;
	}

	for (int step = 0; step < steps; step++) {
		(void)pnp_vm_step(vm, now);
	}

	sent = counter.reports;

	return vm_check_expect(message,
			       pnp_vm_step(vm, now) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == now + PNP_VM_KEY_GAP_MS &&
				       counter.reports == sent,
			       text);
}

/*
 * At the last time that can be told a wait ends there, and the payload goes
 * on. A gap that would end after the last time ends at it, whatever lets the
 * key go before it. At an ordinary time the gap after a release and after the
 * reset lasts for the gap time, as the gap after a keystroke does.
 */
static bool vm_check_clock(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/* A keystroke, a delay of 20 ms, a keystroke. */
	uint8_t image[6] = {0x04, 0x00, 0x00, 0x14, 0x05, 0x00};
	/* A keystroke after each of these: a keystroke, a hold and its release, the reset. */
	uint8_t stroke[4] = {0x04, 0x00, 0x05, 0x00};
	uint8_t hold[10] = {0xFF, 0xF8, 0x06, 0x00, 0xEE, 0xE8, 0x06, 0x00, 0x05, 0x00};
	uint8_t reset[4] = {0x04, 0xED, 0x05, 0x00};
	const int64_t last = INT64_MAX;

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_counting_port, &counter, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last - 1) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == last,
			       "a release that is due after the last time is not due at it") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last) == PNP_VM_RUNNING && counter.reports == 2U,
			       "a key is not released at the last time") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last) == PNP_VM_WAITING &&
				       pnp_vm_deadline(vm) == last && counter.reports == 2U,
			       "a delay at the last time does not end at it") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last) == PNP_VM_WAITING && counter.reports == 3U,
			       "a gap at the last time does not end at it") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last) == PNP_VM_RUNNING && counter.reports == 4U,
			       "a key is not released at the last time") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, last) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			       "a payload does not end at the last time") &&
	       vm_check_gap_ends(message, vm, stroke, sizeof(stroke), last - 1 - PNP_VM_KEY_DOWN_MS,
				 2, "the gap after a keystroke does not end at the last time") &&
	       vm_check_gap_ends(message, vm, hold, sizeof(hold), last - 1, 2,
				 "the gap after a release does not end at the last time") &&
	       vm_check_gap_ends(message, vm, reset, sizeof(reset), last - 1, 1,
				 "the gap after the reset does not end at the last time") &&
	       vm_check_gap_lasts(message, vm, hold, sizeof(hold), 2,
				  "the gap after a release does not last for the gap time") &&
	       vm_check_gap_lasts(message, vm, reset, sizeof(reset), 1,
				  "the gap after the reset does not last for the gap time");
}

/*
 * A key that goes down with a modifier that is not held yet: the press sends
 * the modifier and then the key within one step, and the release sends the
 * key and then the modifier within one step.
 */
static bool vm_check_pairs(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/* An uppercase H: the usage of h with the left shift. */
	uint8_t image[2] = {0x0B, 0x02};

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_counting_port, &counter, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_WAITING && counter.reports == 2U,
			       "the press of H is not two reports in one step") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) == PNP_VM_RUNNING &&
				       counter.reports == 4U,
			       "the release of H is not two reports in one step");
}

/* The kept values of the reserved variables can be read from outside. */
static bool vm_check_kept(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	/* A pool with one register that holds 5, and its copy to the jitter maximum. */
	uint8_t image[] = {0xE8, 0xE8, 0x05, 0x00, 0xE8, 0xE8, 0xE8,
			   0x01, 0xA3, 0x42, 0x00, 0x01, 0x00, 0x00};

	return vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message, pnp_vm_start(vm) == 3U,
			       "an image does not start after its pool") &&
	       vm_check_expect(message, pnp_vm_reserved(vm, PNP_VM_ID_JITTER_MAX) == 20U,
			       "the jitter maximum does not start at 20") &&
	       vm_check_expect(message, pnp_vm_reserved(vm, PNP_VM_ID_BUTTON_ENABLED) == 1U,
			       "the button does not start enabled") &&
	       /* An id that names nothing, a constant, and a variable's low byte on other pages. */
	       vm_check_expect(message,
			       pnp_vm_reserved(vm, 0x4275U) == 0U &&
				       pnp_vm_reserved(vm, 0x4268U) == 0U &&
				       pnp_vm_reserved(vm, 0x00A3U) == 0U &&
				       pnp_vm_reserved(vm, 0x43A3U) == 0U,
			       "an id that is no reserved variable has a value") &&
	       vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_RUNNING,
			       "an assignment does not run") &&
	       vm_check_expect(message, pnp_vm_reserved(vm, PNP_VM_ID_JITTER_MAX) == 5U,
			       "a write to a reserved variable is not kept");
}

struct vm_check_reads {
	uint32_t count;
};

/* Supplies 5 at the first read, 6 at the second and so on. */
static bool vm_check_count_read(void *ctx, uint16_t id, uint16_t *value)
{
	struct vm_check_reads *reads = ctx;

	(void)id;
	reads->count++;
	*value = (uint16_t)(4U + reads->count);

	return true;
}

static const struct pnp_vm_port vm_check_reading_port = {
	.reserved_get = vm_check_count_read,
};

/* The caller is asked at every read of a reserved variable, also within one instruction. */
static bool vm_check_reads(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_reads reads = {0};
	/*
	 * A pool of two registers. The first becomes the sum of two reads of the
	 * random number, the second a third read.
	 */
	uint8_t image[] = {0xE8, 0xE8, 0x00, 0x00, 0x00, 0x00, 0xE8, 0xE8, 0xE8,
			   0x01, 0x00, 0x01, 0xA8, 0x42, 0xA8, 0x42, 0xE8, 0x02,
			   0xE8, 0x01, 0x00, 0x02, 0xA8, 0x42, 0x00, 0x00};

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_reading_port, &reads, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_RUNNING,
			       "an assignment does not run") &&
	       vm_check_expect(message, reads.count == 3U,
			       "the caller is not asked at every read of a reserved variable") &&
	       vm_check_expect(message,
			       image[2] == 11U && image[3] == 0U && image[4] == 7U &&
				       image[5] == 0U,
			       "a read does not take the value that the caller supplies");
}

/*
 * As many calls as the machine has frames can be open at once. The next call
 * ends the payload and resets the keyboard.
 */
static bool vm_check_depth(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/* A call of the first unit, which is the call itself. */
	uint8_t image[4] = {0xF7, 0xF7, 0x00, 0x00};

	if (!vm_check_expect(
		    message,
		    pnp_vm_init(vm, &vm_check_counting_port, &counter, image, sizeof(image)) == 0,
		    "pnp_vm_init() refuses a good image")) {
		return false;
	}

	for (int call = 0; call < PNP_VM_CALL_DEPTH; call++) {
		if (!vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_RUNNING,
				     "a call that has a frame does not run")) {
			return false;
		}
	}

	return vm_check_expect(message, counter.reports == 0U, "a call sends a report") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_STACK,
			       "a call without a frame does not end the payload") &&
	       vm_check_expect(message, counter.reports == 1U,
			       "a call without a frame does not reset the keyboard");
}

struct vm_check_traced {
	uint32_t count;
	/* The unit of the instruction traced last. */
	uint32_t last;
	bool strayed;
};

/* The run of the image below: the unit and the word of each instruction. */
static const uint32_t vm_check_order[][2] = {
	{0U, 0xF7F7U}, {3U, 0xFDFDU}, {2U, 0x1400U}, {3U, 0xFDFDU},
	{4U, 0x0004U}, {5U, 0x0005U}, {6U, 0xEFEFU},
};

static void vm_check_trace_order(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	struct vm_check_traced *traced = ctx;

	if (what != PNP_VM_TRACE_INSTRUCTION) {
		/* A delay or a keystroke names the unit of the instruction that started it. */
		if (traced->count == 0U || at != traced->last) {
			traced->strayed = true;
		}

		return;
	}

	if (traced->count >= VM_CHECK_ARRAY_SIZE(vm_check_order) ||
	    vm_check_order[traced->count][0] != at || vm_check_order[traced->count][1] != value) {
		traced->strayed = true;
	}

	traced->last = at;
	traced->count++;
}

static const struct pnp_vm_port vm_check_tracing_port = {
	.trace = vm_check_trace_order,
};

/*
 * Every instruction that starts is traced once, in the order of the run: one
 * that waits for the gap when it starts, and none that a false block passes
 * over. A delay or a keystroke names the unit of its instruction.
 */
static bool vm_check_traced(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_traced traced = {0};
	/*
	 * A call of unit 3, a delay of 20 ms, a return, two keystrokes of which
	 * the second waits for the gap, and a false block around a keystroke.
	 */
	uint8_t image[] = {0xF7, 0xF7, 0x03, 0x00, 0x00, 0x14, 0xFD, 0xFD, 0x04, 0x00, 0x05, 0x00,
			   0xEF, 0xEF, 0x67, 0x42, 0x00, 0x01, 0x06, 0x00, 0x1F, 0xF4, 0x00, 0x01};
	enum pnp_vm_status status = PNP_VM_RUNNING;
	int64_t now = 0;

	if (!vm_check_expect(
		    message,
		    pnp_vm_init(vm, &vm_check_tracing_port, &traced, image, sizeof(image)) == 0,
		    "pnp_vm_init() refuses a good image")) {
		return false;
	}

	for (int step = 0; step < 20 && status != PNP_VM_DONE; step++) {
		status = pnp_vm_step(vm, now);
		if (status == PNP_VM_WAITING) {
			now = pnp_vm_deadline(vm);
		}
	}

	return vm_check_expect(message, status == PNP_VM_DONE,
			       "a payload with a call does not end") &&
	       vm_check_expect(
		       message,
		       !traced.strayed && traced.count == VM_CHECK_ARRAY_SIZE(vm_check_order),
		       "the instructions are not traced once each, in the order of the run");
}

/* A port without a function. */
static const struct pnp_vm_port vm_check_empty_port = {
	.report = NULL,
};

/* A machine without a port, or with a port without a function, runs its payload to the end. */
static bool vm_check_alone(char message[VM_CHECK_MESSAGE_SIZE])
{
	static const struct pnp_vm_port *const ports[] = {NULL, &vm_check_empty_port};
	static const char *const names[] = {"without a port", "with a port without a function"};
	struct pnp_vm *vm = &vm_check_machine;
	/*
	 * A keystroke, a hold, a delay of 20 ms, a release, the reset, the green
	 * LED, the exfiltration of a reserved variable, attack mode HID, the
	 * system LEDs off, and a delay of the jitter maximum, 20 ms.
	 */
	uint8_t image[] = {0x04, 0x02, 0xFF, 0xF8, 0x05, 0x00, 0x00, 0x14, 0xEE, 0xE8,
			   0x05, 0x00, 0x04, 0xED, 0xEB, 0xED, 0xF6, 0xE9, 0x80, 0x42,
			   0xF1, 0xF1, 0xF1, 0xF1, 0x02, 0xED, 0xE7, 0xE9, 0xA3, 0x42};

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(ports); i++) {
		enum pnp_vm_status status = PNP_VM_RUNNING;
		const char *wrong = NULL;
		int64_t now = 0;

		if (!vm_check_expect(message,
				     pnp_vm_init(vm, ports[i], NULL, image, sizeof(image)) == 0,
				     "pnp_vm_init() refuses a good image")) {
			return false;
		}

		for (int step = 0; step < 100 && status != PNP_VM_DONE; step++) {
			status = pnp_vm_step(vm, now);
			if (status == PNP_VM_WAITING) {
				now = pnp_vm_deadline(vm);
			}
		}

		if (status != PNP_VM_DONE) {
			wrong = "does not finish";
		} else if (pnp_vm_fault(vm) != PNP_VM_FAULT_NONE) {
			wrong = "ends with a fault";
		} else if (now != PNP_VM_KEY_DOWN_MS + PNP_VM_KEY_GAP_MS + 40) {
			wrong = "keeps no time";
		} else if (pnp_vm_reserved(vm, PNP_VM_ID_SYSTEM_LEDS_ENABLED) != 0U) {
			wrong = "does not keep what its payload writes";
		}

		if (wrong != NULL) {
			(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "a machine %s %s", names[i],
				       wrong);
			return false;
		}
	}

	return true;
}

/*
 * One step of a payload: what it returns, and whether pnp_vm_mode_first()
 * still says what it said before the payload ran.
 */
static bool vm_check_mode_step(char message[VM_CHECK_MESSAGE_SIZE], struct pnp_vm *vm, int64_t now,
			       enum pnp_vm_status status, bool mode)
{
	enum pnp_vm_status got = pnp_vm_step(vm, now);

	if (got != status) {
		(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "a step returns %u, expected %u",
			       (unsigned int)got, (unsigned int)status);
		return false;
	}

	return vm_check_expect(message, pnp_vm_mode_first(vm) == mode,
			       "what pnp_vm_mode_first() says changes while the payload runs");
}

/*
 * What pnp_vm_mode_first() says belongs to the image: it does not change
 * while the payload runs, after a restart or after the end, whatever
 * instruction comes next.
 */
static bool vm_check_mode_kept(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	/* Attack mode HID, a keystroke, restart. */
	uint8_t first[] = {0xF1, 0xF1, 0xF1, 0xF1, 0x04, 0x00, 0xEA, 0xF1};
	/* A keystroke, attack mode HID, stop. */
	uint8_t later[] = {0x04, 0x00, 0xF1, 0xF1, 0xF1, 0xF1, 0xEB, 0xF1};

	return vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, first, sizeof(first)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message, pnp_vm_mode_first(vm),
			       "a payload does not start with its attack mode") &&
	       vm_check_mode_step(message, vm, 0, PNP_VM_RUNNING, true) &&
	       vm_check_mode_step(message, vm, 0, PNP_VM_WAITING, true) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_RUNNING, true) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_RESTART, true) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_RUNNING, true) &&
	       vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, later, sizeof(later)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message, !pnp_vm_mode_first(vm),
			       "a payload starts with an attack mode statement that comes later") &&
	       vm_check_mode_step(message, vm, 0, PNP_VM_WAITING, false) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_RUNNING, false) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_RUNNING, false) &&
	       vm_check_mode_step(message, vm, PNP_VM_KEY_DOWN_MS, PNP_VM_DONE, false);
}

/* What the port below saw of the waits of a machine, and what its wait member does. */
struct vm_check_waiter {
	struct pnp_vm *vm;
	/* When deliver is set, wait delivers this event in its call; ended is the answer. */
	bool deliver;
	enum pnp_vm_event event;
	bool ended;
	/* The calls of wait, the events of the last one, and what pnp_vm_blocked_on() gave then. */
	uint32_t waits;
	uint32_t events;
	uint32_t blocked_on;
	/* The calls of the other members, and whether the machine looked blocked in one. */
	uint32_t others;
	bool strayed;
};

/* Whether no event ends a wait of the machine: each one is delivered in turn. */
static bool vm_check_no_event_counts(struct pnp_vm *vm)
{
	for (uint32_t event = 0U; event <= (uint32_t)PNP_VM_EVENT_SCROLL_OFF; event++) {
		if (pnp_vm_event(vm, (enum pnp_vm_event)event)) {
			return false;
		}
	}

	return true;
}

/*
 * Whether no value outside enum pnp_vm_event ends a wait: the one after the
 * last event, the bit beyond a mask of 32, and values that a cast from a
 * byte or from -1 gives.
 */
static bool vm_check_no_stray(struct pnp_vm *vm)
{
	static const int strays[] = {PNP_VM_EVENT_SCROLL_OFF + 1, 32, 255, -1};

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(strays); i++) {
		if (pnp_vm_event(vm, (enum pnp_vm_event)strays[i])) {
			return false;
		}
	}

	return true;
}

/* Inside a call of the port other than wait the machine is in the middle of an instruction. */
static void vm_check_waiter_other(struct vm_check_waiter *waiter)
{
	waiter->others++;
	if (pnp_vm_blocked_on(waiter->vm) != 0U || !vm_check_no_event_counts(waiter->vm)) {
		waiter->strayed = true;
	}
}

static void vm_check_waiter_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	(void)report;
	vm_check_waiter_other(ctx);
}

static void vm_check_waiter_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	(void)what;
	(void)at;
	(void)value;
	vm_check_waiter_other(ctx);
}

static void vm_check_waiter_wait(void *ctx, uint32_t events)
{
	struct vm_check_waiter *waiter = ctx;

	waiter->waits++;
	waiter->events = events;
	waiter->blocked_on = pnp_vm_blocked_on(waiter->vm);
	if (waiter->deliver) {
		waiter->ended = pnp_vm_event(waiter->vm, waiter->event);
	}
}

/* No reserved_get: the machine reads the values that it keeps. */
static const struct pnp_vm_port vm_check_waiting_port = {
	.report = vm_check_waiter_report,
	.trace = vm_check_waiter_trace,
	.wait = vm_check_waiter_wait,
};

/*
 * A digest of the bytes of a machine and of its image, to see that a call
 * changed neither. A copy of the machine would double its memory, which the
 * most call frames that the options allow make large.
 */
static uint32_t vm_check_digest(const struct pnp_vm *vm, const uint8_t *image, size_t size)
{
	const uint8_t *bytes = (const uint8_t *)vm;
	uint32_t digest = 2166136261U;

	for (size_t i = 0U; i < sizeof(*vm); i++) {
		digest = (digest ^ bytes[i]) * 16777619U;
	}

	for (size_t i = 0U; i < size; i++) {
		digest = (digest ^ image[i]) * 16777619U;
	}

	return digest;
}

/*
 * pnp_vm_event() ends a wait only while the machine is blocked on it: not for
 * a NULL machine or a machine without a payload, not before the payload runs,
 * during a keystroke or a delay, inside a call of the port other than wait or
 * after the end, and never for an event that is not one of the enum. An event
 * is not kept for a later wait, and a step while the machine is blocked
 * changes nothing.
 */
static bool vm_check_events(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_waiter waiter = {.vm = vm};
	/*
	 * A keystroke, a delay of 20 ms, a wait for the button, a wait for either
	 * change of Caps Lock, a keystroke.
	 */
	uint8_t image[10] = {0x04, 0x00, 0x00, 0x14, 0xEA, 0xEA, 0x03, 0xEA, 0x05, 0x00};
	const uint32_t button = 1U << PNP_VM_EVENT_BUTTON;
	const uint32_t caps = (1U << PNP_VM_EVENT_CAPS_ON) | (1U << PNP_VM_EVENT_CAPS_OFF);
	/* The delay ends here, and the wait for the button begins. */
	const int64_t blocked = PNP_VM_KEY_DOWN_MS + 20;
	const int64_t later = blocked + 1000;
	uint32_t digest;
	uint32_t others;

	if (!(vm_check_expect(message,
			      !pnp_vm_event(NULL, PNP_VM_EVENT_BUTTON) &&
				      pnp_vm_blocked_on(NULL) == 0U,
			      "a NULL machine is blocked or takes an event") &&
	      vm_check_expect(message,
			      pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, 3U) ==
					      -EINVAL &&
				      pnp_vm_blocked_on(vm) == 0U && vm_check_no_event_counts(vm),
			      "a machine without a payload is blocked or takes an event") &&
	      vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message, pnp_vm_blocked_on(vm) == 0U && vm_check_no_event_counts(vm),
			      "a machine that has not run is blocked or takes an event") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_WAITING && pnp_vm_blocked_on(vm) == 0U &&
				      vm_check_no_event_counts(vm),
			      "a machine in a keystroke is blocked or takes an event") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) == PNP_VM_WAITING &&
				      pnp_vm_blocked_on(vm) == 0U && vm_check_no_event_counts(vm),
			      "a machine in a delay is blocked or takes an event") &&
	      vm_check_expect(
		      message,
		      pnp_vm_step(vm, blocked) == PNP_VM_BLOCKED && waiter.waits == 1U &&
			      waiter.events == button && waiter.blocked_on == button,
		      "a wait for the button does not block the machine before it calls wait") &&
	      vm_check_expect(message, pnp_vm_blocked_on(vm) == button,
			      "pnp_vm_blocked_on() does not give the events of the wait") &&
	      vm_check_expect(message,
			      !pnp_vm_event(vm, PNP_VM_EVENT_CAPS_ON) &&
				      !pnp_vm_event(vm, PNP_VM_EVENT_SCROLL_OFF) &&
				      pnp_vm_blocked_on(vm) == button,
			      "an event that the wait does not wait for ends it") &&
	      vm_check_expect(message, vm_check_no_stray(vm) && pnp_vm_blocked_on(vm) == button,
			      "a value that is no event ends a wait"))) {
		return false;
	}

	digest = vm_check_digest(vm, image, sizeof(image));
	others = waiter.others;

	return vm_check_expect(message,
			       pnp_vm_step(vm, blocked) == PNP_VM_BLOCKED &&
				       pnp_vm_step(vm, later) == PNP_VM_BLOCKED &&
				       vm_check_digest(vm, image, sizeof(image)) == digest &&
				       waiter.others == others && waiter.waits == 1U,
			       "a step while the machine is blocked changes something") &&
	       vm_check_expect(message,
			       pnp_vm_event(vm, PNP_VM_EVENT_BUTTON) && pnp_vm_blocked_on(vm) == 0U,
			       "the event of a wait does not end it") &&
	       vm_check_expect(message, !pnp_vm_event(vm, PNP_VM_EVENT_BUTTON),
			       "an event ends a wait that is over") &&
	       vm_check_expect(
		       message,
		       pnp_vm_step(vm, later) == PNP_VM_BLOCKED && waiter.waits == 2U &&
			       waiter.events == caps && pnp_vm_blocked_on(vm) == caps,
		       "the step after the end of a wait does not run the next instruction") &&
	       vm_check_expect(message,
			       pnp_vm_event(vm, PNP_VM_EVENT_CAPS_OFF) &&
				       pnp_vm_step(vm, later) == PNP_VM_WAITING &&
				       pnp_vm_step(vm, later + PNP_VM_KEY_DOWN_MS) ==
					       PNP_VM_RUNNING &&
				       pnp_vm_step(vm, later + PNP_VM_KEY_DOWN_MS) == PNP_VM_DONE,
			       "a wait for a change of Caps Lock does not end when it goes off") &&
	       vm_check_expect(message,
			       pnp_vm_blocked_on(vm) == 0U && vm_check_no_event_counts(vm) &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			       "a machine that has ended is blocked or takes an event") &&
	       vm_check_expect(message, waiter.others > 0U && !waiter.strayed,
			       "the machine is blocked or takes an event inside a call of the port "
			       "other than wait");
}

/*
 * Without the port's wait member a wait ends the payload as unsupported and
 * lets every key go, with no port and with a port that lacks the member.
 */
static bool vm_check_wait_unsupported(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/* A hold of a key, then a wait for the button. */
	uint8_t image[6] = {0xFF, 0xF8, 0x04, 0x00, 0xEA, 0xEA};

	return vm_check_expect(message, pnp_vm_init(vm, NULL, NULL, image, sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED &&
				       pnp_vm_blocked_on(vm) == 0U,
			       "a wait without a port does not end the payload as unsupported") &&
	       vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_counting_port, &counter, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING && counter.reports == 1U,
			       "a hold does not send its report") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED &&
				       pnp_vm_blocked_on(vm) == 0U &&
				       !pnp_vm_event(vm, PNP_VM_EVENT_BUTTON),
			       "a wait without the wait member does not end the payload as "
			       "unsupported") &&
	       vm_check_expect(message, counter.reports == 2U,
			       "a wait without the wait member does not let the keys go");
}

/*
 * A wait for the button whose call of wait delivers an event: the step
 * returns PNP_VM_RUNNING and the machine is not blocked when the event ends
 * the wait, and both stay blocked when it does not.
 */
static bool vm_check_delivered_in_wait(enum pnp_vm_event event, bool ends)
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_waiter waiter = {.vm = vm, .deliver = true, .event = event};
	/* A wait for the button, a keystroke. */
	uint8_t image[4] = {0xEA, 0xEA, 0x04, 0x00};
	const uint32_t button = 1U << PNP_VM_EVENT_BUTTON;

	return pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, sizeof(image)) == 0 &&
	       pnp_vm_step(vm, 0) == (ends ? PNP_VM_RUNNING : PNP_VM_BLOCKED) &&
	       waiter.blocked_on == button && waiter.ended == ends &&
	       pnp_vm_blocked_on(vm) == (ends ? 0U : button) &&
	       pnp_vm_step(vm, 0) == (ends ? PNP_VM_WAITING : PNP_VM_BLOCKED) && waiter.waits == 1U;
}

/* An event that the port's wait delivers in its call ends the wait at once, if it is one of it. */
static bool vm_check_wait_inside(char message[VM_CHECK_MESSAGE_SIZE])
{
	return vm_check_expect(message, vm_check_delivered_in_wait(PNP_VM_EVENT_BUTTON, true),
			       "an event that wait delivers in its call does not end the wait") &&
	       vm_check_expect(message, vm_check_delivered_in_wait(PNP_VM_EVENT_CAPS_ON, false),
			       "an event that wait delivers in its call ends a wait for another");
}

/* pnp_vm_init() starts a machine that is not blocked, also over a machine that was. */
static bool vm_check_wait_init(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_waiter waiter = {.vm = vm};
	/* A wait for the button, a keystroke; the second image has half a unit more. */
	uint8_t image[5] = {0xEA, 0xEA, 0x04, 0x00, 0x00};

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, 4U) == 0 &&
				       pnp_vm_step(vm, 0) == PNP_VM_BLOCKED,
			       "a wait does not block the machine") &&
	       vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, 4U) == 0 &&
				       pnp_vm_blocked_on(vm) == 0U &&
				       !pnp_vm_event(vm, PNP_VM_EVENT_BUTTON),
			       "a machine is still blocked after pnp_vm_init()") &&
	       vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && waiter.waits == 2U,
			       "a machine started again does not run its payload from the start") &&
	       vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, 5U) == -EINVAL &&
			       pnp_vm_blocked_on(vm) == 0U && pnp_vm_step(vm, 0) == PNP_VM_DONE,
		       "a machine is still blocked after pnp_vm_init() refused an image");
}

/*
 * The wait for an inactive drive is over at once while the drive's flag reads
 * 0, without a call of wait: here the port supplies no value, and the machine
 * keeps 0.
 */
static bool vm_check_storage_idle(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_waiter waiter = {.vm = vm};
	/* A wait for an inactive drive, a keystroke. */
	uint8_t image[4] = {0xEF, 0xEA, 0x04, 0x00};

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_waiting_port, &waiter, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING && waiter.waits == 0U &&
				       pnp_vm_blocked_on(vm) == 0U &&
				       pnp_vm_step(vm, 0) == PNP_VM_WAITING,
			       "the wait for an inactive drive waits while the drive is idle");
}

/* What the port below saw of the button handler, and where it asks for the handler. */
struct vm_check_asker {
	struct pnp_vm *vm;
	/*
	 * Where the port asks: in the first report that presses a key, in every
	 * call of wait, in the trace of the instruction at the unit given.
	 */
	bool in_report;
	bool in_wait;
	bool in_instruction;
	uint32_t instruction_at;
	/* The number of requests, and the answer to the last one. */
	uint32_t asked;
	bool answer;
	/* The trace calls of the handler: entries and closes, and the unit of the last of each. */
	uint32_t entries;
	uint32_t closes;
	uint32_t entry_at;
	uint32_t close_at;
	/* A trace call of the handler had a value other than 1 and 0. */
	bool strayed;
};

static void vm_check_ask(struct vm_check_asker *asker)
{
	asker->asked++;
	asker->answer = pnp_vm_request_handler(asker->vm);
}

static void vm_check_asker_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	struct vm_check_asker *asker = ctx;

	/* The third byte of a report is its first key. */
	if (asker->in_report && asker->asked == 0U && report[2] != 0U) {
		vm_check_ask(asker);
	}
}

static void vm_check_asker_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	struct vm_check_asker *asker = ctx;

	if (what == PNP_VM_TRACE_INSTRUCTION && asker->in_instruction &&
	    at == asker->instruction_at) {
		vm_check_ask(asker);
	}

	if (what != PNP_VM_TRACE_HANDLER) {
		return;
	}

	if (value == 1U) {
		asker->entries++;
		asker->entry_at = at;
	} else if (value == 0U) {
		asker->closes++;
		asker->close_at = at;
	} else {
		asker->strayed = true;
	}
}

static void vm_check_asker_wait(void *ctx, uint32_t events)
{
	struct vm_check_asker *asker = ctx;

	(void)events;
	if (asker->in_wait) {
		vm_check_ask(asker);
	}
}

static const struct pnp_vm_port vm_check_asking_port = {
	.report = vm_check_asker_report,
	.trace = vm_check_asker_trace,
	.wait = vm_check_asker_wait,
};

/* Steps a machine until its payload, or its handler, is over; a few steps are enough. */
static bool vm_check_to_end(struct pnp_vm *vm, int64_t *now)
{
	for (int step = 0; step < 20; step++) {
		enum pnp_vm_status status = pnp_vm_step(vm, *now);

		if (status == PNP_VM_DONE) {
			return true;
		}

		if (status == PNP_VM_WAITING) {
			*now = pnp_vm_deadline(vm);
		}
	}

	return false;
}

/*
 * A request for the handler is dropped for a NULL machine, for a machine
 * without a payload and before the definition of the handler has run.
 * pnp_vm_init() forgets the handler, and a request that waits for its entry.
 */
static bool vm_check_requests(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker asker = {.vm = vm};
	/* The definition of a handler that types a key, then a keystroke. */
	uint8_t image[12] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00,
			     0xEB, 0xF4, 0x00, 0x01, 0x04, 0x00};

	return vm_check_expect(message, !pnp_vm_request_handler(NULL),
			       "a NULL machine takes a request for the handler") &&
	       vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, 3U) ==
					       -EINVAL &&
				       !pnp_vm_request_handler(vm),
			       "a machine without a payload takes a request for the handler") &&
	       vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0 &&
			       !pnp_vm_request_handler(vm),
		       "a request for the handler is taken before its definition runs") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING && pnp_vm_request_handler(vm),
			       "a request for the handler is dropped after its definition ran") &&
	       vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0 &&
			       !pnp_vm_request_handler(vm),
		       "pnp_vm_init() keeps the handler of the payload before") &&
	       vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_RUNNING && asker.entries == 0U,
			       "pnp_vm_init() keeps a request for the handler");
}

/*
 * A request from inside the report of a press is taken: the step after lets
 * the key go, and the handler starts at the step after that.
 */
static bool vm_check_request_in_report(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker asker = {.vm = vm, .in_report = true};
	/* The definition of a handler that types a key, then a keystroke. */
	uint8_t image[12] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00,
			     0xEB, 0xF4, 0x00, 0x01, 0x04, 0x00};

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_WAITING && asker.asked == 1U &&
				       asker.answer,
			       "a request from inside the report of a press is dropped") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) == PNP_VM_RUNNING &&
				       asker.entries == 0U,
			       "the handler starts before the key of a keystroke goes up") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) == PNP_VM_WAITING &&
				       asker.entries == 1U && asker.entry_at == 2U,
			       "the handler does not start at the step after the release");
}

/*
 * A request from inside the call of wait is dropped for a wait for the
 * button. For another wait it is taken: the step still says that the machine
 * is blocked, and the next step enters the handler.
 */
static bool vm_check_request_in_wait(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker button = {.vm = vm, .in_wait = true};
	struct vm_check_asker caps = {.vm = vm, .in_wait = true};
	/* The definition of a handler that types a key, then a wait for the button. */
	uint8_t image[12] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00,
			     0xEB, 0xF4, 0x00, 0x01, 0xEA, 0xEA};

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_asking_port, &button, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && button.asked == 1U &&
				      !button.answer,
			      "a request from inside the call of a wait for the button is taken") &&
	      vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && button.entries == 0U,
			      "the handler interrupts a wait for the button"))) {
		return false;
	}

	/* The same payload with a wait for Caps Lock on. */
	image[10] = 0x01;

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &caps, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(
		       message,
		       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
			       pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && caps.asked == 1U &&
			       caps.answer && pnp_vm_blocked_on(vm) == (1U << PNP_VM_EVENT_CAPS_ON),
		       "a step whose call of wait took a request does not return blocked") &&
	       vm_check_expect(
		       message,
		       pnp_vm_step(vm, 0) == PNP_VM_WAITING && caps.entries == 1U &&
			       caps.entry_at == 2U && pnp_vm_blocked_on(vm) == 0U,
		       "the step after a request from inside wait does not enter the handler");
}

/*
 * A request from inside the trace of an instruction comes before the
 * instruction. Before a wait for the button it is carried out after that
 * wait: the handler starts at the step after the press. Before a call that
 * ends the payload with a fault it is never carried out. Before a restart
 * it is carried out at the first step of the payload that starts over.
 */
static bool vm_check_request_in_trace(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker button = {.vm = vm, .in_instruction = true, .instruction_at = 5U};
	struct vm_check_asker fault = {.vm = vm, .in_instruction = true, .instruction_at = 5U};
	struct vm_check_asker restart = {.vm = vm, .in_instruction = true, .instruction_at = 5U};
	/* The definition of a handler that types a key, a wait for the button, a keystroke. */
	uint8_t image[14] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00, 0xEB,
			     0xF4, 0x00, 0x01, 0xEA, 0xEA, 0x04, 0x00};

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_asking_port, &button, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(
		      message,
		      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
			      pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && button.asked == 1U &&
			      button.answer,
		      "a request from inside the trace of a wait for the button is dropped") &&
	      vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && button.entries == 0U,
			      "the handler interrupts a wait for the button") &&
	      vm_check_expect(message,
			      pnp_vm_event(vm, PNP_VM_EVENT_BUTTON) &&
				      pnp_vm_step(vm, 0) == PNP_VM_WAITING &&
				      button.entries == 1U && button.entry_at == 2U,
			      "the handler does not start after the wait for the button"))) {
		return false;
	}

	/* The same payload with a call beyond the image in place of the wait. */
	image[10] = 0xF7;
	image[11] = 0xF7;
	image[12] = 0xFF;
	image[13] = 0xFF;

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_asking_port, &fault, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_TARGET &&
				      fault.asked == 1U && fault.answer,
			      "a request from inside the trace of a call is dropped, or the call "
			      "does not end the payload as a bad target") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_DONE && fault.entries == 0U &&
				      !pnp_vm_request_handler(vm),
			      "the handler runs after a fault"))) {
		return false;
	}

	/* The same payload with a restart in place of the call, and the keystroke after it. */
	image[10] = 0xEA;
	image[11] = 0xF1;
	image[12] = 0x04;
	image[13] = 0x00;

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &restart, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_RESTART &&
				       restart.asked == 1U && restart.answer &&
				       restart.entries == 0U,
			       "a request from inside the trace of a restart is dropped, or the "
			       "restart does not start the payload over") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_WAITING && restart.entries == 1U &&
				       restart.entry_at == 2U,
			       "the handler does not start at the first step after the restart");
}

/*
 * The handler's calls count together with the frames of the payload: a call
 * of the handler with every frame in use ends the payload and lets every key
 * go.
 */
static bool vm_check_handler_depth(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_counter counter = {0};
	/*
	 * The definition of a handler that calls unit 8, a hold of a key, and at
	 * unit 8 a call of that unit itself.
	 */
	uint8_t image[20] = {0xEA, 0xEE, 0x00, 0x01, 0xF7, 0xF7, 0x08, 0x00, 0xEB, 0xF4,
			     0x00, 0x01, 0xFF, 0xF8, 0x04, 0x00, 0xF7, 0xF7, 0x08, 0x00};

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_counting_port, &counter, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_RUNNING && counter.reports == 1U,
			      "a hold does not send its report"))) {
		return false;
	}

	for (int call = 0; call < PNP_VM_CALL_DEPTH; call++) {
		if (!vm_check_expect(message, pnp_vm_step(vm, 0) == PNP_VM_RUNNING,
				     "a call that has a frame does not run")) {
			return false;
		}
	}

	return vm_check_expect(message, pnp_vm_request_handler(vm),
			       "a payload that uses every frame drops a request for the handler") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				       pnp_vm_fault(vm) == PNP_VM_FAULT_STACK,
			       "a call of the handler without a frame does not end the payload") &&
	       vm_check_expect(message, counter.reports == 2U,
			       "a call of the handler without a frame does not let the keys go");
}

/*
 * The handler is traced once at each entry and once at the close that ends
 * it. A handler that a stop ends is not traced at its end.
 */
static bool vm_check_handler_traced(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker asker = {.vm = vm};
	/* The definition of a handler that types a key; the payload ends after it. */
	uint8_t image[10] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00, 0xEB, 0xF4, 0x00, 0x01};
	int64_t now = 0;

	if (!vm_check_expect(message,
			     pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) ==
					     0 &&
				     vm_check_to_end(vm, &now) && asker.entries == 0U,
			     "a payload that defines a handler does not end, or enters it")) {
		return false;
	}

	for (uint32_t run = 1U; run <= 2U; run++) {
		if (!vm_check_expect(message,
				     pnp_vm_request_handler(vm) && vm_check_to_end(vm, &now) &&
					     asker.entries == run && asker.closes == run &&
					     asker.entry_at == 2U && asker.close_at == 3U &&
					     !asker.strayed,
				     "the handler is not traced once at its entry and once at its "
				     "close")) {
			return false;
		}
	}

	/* A stop as the handler's first instruction. */
	image[4] = 0xEB;
	image[5] = 0xF1;

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0 &&
			       vm_check_to_end(vm, &now) && pnp_vm_request_handler(vm) &&
			       pnp_vm_step(vm, now) == PNP_VM_DONE &&
			       pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
		       "a stop in the handler does not end the payload") &&
	       vm_check_expect(message, asker.entries == 3U && asker.closes == 2U && !asker.strayed,
			       "a handler that a stop ends is traced at its end");
}

/*
 * While the handler runs, an event of the wait that it interrupted ends that
 * wait once, and the payload goes on after it when the handler ends.
 * pnp_vm_blocked_on() gives the events of the wait that holds now: none while
 * the handler is in a delay.
 */
static bool vm_check_handler_marks(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker asker = {.vm = vm};
	/*
	 * The definition of a handler with a delay of 20 ms, a wait for Caps Lock
	 * on, a keystroke.
	 */
	uint8_t image[14] = {0xEA, 0xEE, 0x00, 0x01, 0x00, 0x14, 0xEB,
			     0xF4, 0x00, 0x01, 0x01, 0xEA, 0x04, 0x00};

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(
		       message,
		       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
			       pnp_vm_step(vm, 0) == PNP_VM_BLOCKED && pnp_vm_request_handler(vm) &&
			       pnp_vm_step(vm, 0) == PNP_VM_WAITING && pnp_vm_blocked_on(vm) == 0U,
		       "a handler in a delay leaves the machine blocked") &&
	       vm_check_expect(
		       message,
		       !pnp_vm_event(vm, PNP_VM_EVENT_CAPS_OFF) &&
			       pnp_vm_event(vm, PNP_VM_EVENT_CAPS_ON) &&
			       !pnp_vm_event(vm, PNP_VM_EVENT_CAPS_ON),
		       "an event does not end the wait that the handler interrupted once") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 20) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 20) == PNP_VM_WAITING,
			       "the payload does not go on after a wait that ended in the handler");
}

/*
 * A stop or a restart in the handler drops the wait that the handler
 * interrupted: an event of that wait ends nothing after it.
 */
static bool vm_check_handler_drops(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_asker asker = {.vm = vm};
	/* The definition of a handler that stops, a wait for Caps Lock on, a keystroke. */
	uint8_t image[14] = {0xEA, 0xEE, 0x00, 0x01, 0xEB, 0xF1, 0xEB,
			     0xF4, 0x00, 0x01, 0x01, 0xEA, 0x04, 0x00};

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_BLOCKED &&
				      pnp_vm_request_handler(vm) &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			      "a stop in the handler does not end the payload") &&
	      vm_check_expect(
		      message, !pnp_vm_event(vm, PNP_VM_EVENT_CAPS_ON),
		      "a stop in the handler keeps the wait that the handler interrupted"))) {
		return false;
	}

	/* The same payload with a restart in place of the stop. */
	image[4] = 0xEA;

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_asking_port, &asker, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_BLOCKED &&
				       pnp_vm_request_handler(vm) &&
				       pnp_vm_step(vm, 0) == PNP_VM_RESTART,
			       "a restart in the handler does not restart the payload") &&
	       vm_check_expect(
		       message, !pnp_vm_event(vm, PNP_VM_EVENT_CAPS_ON),
		       "a restart in the handler keeps the wait that the handler interrupted");
}

/* The variables of the lock state: the present state, the saved state and the reply flag. */
#define VM_CHECK_LOCK_FIRST 0x4290U
#define VM_CHECK_LOCK_IDS   7U

/* The most keystrokes whose units the port below keeps. */
#define VM_CHECK_LOCK_STROKES 4U

/* What the port below saw of the lock state. */
struct vm_check_locker {
	/* The calls of lock_save and of report. */
	uint32_t saves;
	uint32_t reports;
	/* The reads of each variable of the lock state, and of any other reserved variable. */
	uint32_t reads[VM_CHECK_LOCK_IDS];
	uint32_t others;
	/* The traced keystrokes, and the unit that each of the first ones names. */
	uint32_t strokes;
	uint32_t stroke_at[VM_CHECK_LOCK_STROKES];
};

/* Caps Lock is on and Num Lock was saved on: a restore strikes both keys. */
static bool vm_check_locker_get(void *ctx, uint16_t id, uint16_t *value)
{
	struct vm_check_locker *locker = ctx;

	if (id < VM_CHECK_LOCK_FIRST || id >= VM_CHECK_LOCK_FIRST + VM_CHECK_LOCK_IDS) {
		locker->others++;
		return false;
	}

	locker->reads[id - VM_CHECK_LOCK_FIRST]++;
	*value = (id == 0x4290U || id == 0x4294U) ? 1U : 0U;

	return true;
}

static void vm_check_locker_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	struct vm_check_locker *locker = ctx;

	(void)report;
	locker->reports++;
}

static void vm_check_locker_save(void *ctx)
{
	struct vm_check_locker *locker = ctx;

	locker->saves++;
}

/* Keeps the unit that each traced keystroke names. */
static void vm_check_locker_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	struct vm_check_locker *locker = ctx;

	(void)value;
	if (what != PNP_VM_TRACE_STROKE) {
		return;
	}

	if (locker->strokes < VM_CHECK_LOCK_STROKES) {
		locker->stroke_at[locker->strokes] = at;
	}

	locker->strokes++;
}

static const struct pnp_vm_port vm_check_locking_port = {
	.report = vm_check_locker_report,
	.reserved_get = vm_check_locker_get,
	.trace = vm_check_locker_trace,
	.lock_save = vm_check_locker_save,
};

/* The same port without the lock_save member. */
static const struct pnp_vm_port vm_check_lockless_port = {
	.report = vm_check_locker_report,
	.reserved_get = vm_check_locker_get,
};

/* The number of reads of reserved variables that the port saw. */
static uint32_t vm_check_locker_reads(const struct vm_check_locker *locker)
{
	uint32_t reads = locker->others;

	for (uint32_t i = 0U; i < VM_CHECK_LOCK_IDS; i++) {
		reads += locker->reads[i];
	}

	return reads;
}

/*
 * Whether the port saw one read of each variable of the lock state but the
 * reply flag, and no other read.
 */
static bool vm_check_read_once(const struct vm_check_locker *locker)
{
	for (uint32_t i = 0U; i + 1U < VM_CHECK_LOCK_IDS; i++) {
		if (locker->reads[i] != 1U) {
			return false;
		}
	}

	return vm_check_locker_reads(locker) == VM_CHECK_LOCK_IDS - 1U;
}

/*
 * Whether the port saw one traced keystroke for each unit given, and no other,
 * each naming its unit, in order.
 */
static bool vm_check_strokes_at(const struct vm_check_locker *locker, const uint32_t *units,
				size_t count)
{
	if (locker->strokes != count || count > VM_CHECK_LOCK_STROKES) {
		return false;
	}

	for (size_t i = 0U; i < count; i++) {
		if (locker->stroke_at[i] != units[i]) {
			return false;
		}
	}

	return true;
}

/*
 * Without the port's lock_save member the save and the restore end the payload
 * as unsupported and let every key go, with no port and with a port that lacks
 * the member; neither reads a variable then.
 */
static bool vm_check_lock_unsupported(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	/* A hold of a key, then the save; in the second image the restore and its three units. */
	uint8_t save[6] = {0xFF, 0xF8, 0x04, 0x00, 0xEA, 0xEB};
	uint8_t restore[12] = {0xFF, 0xF8, 0x04, 0x00, 0xEB, 0xEB,
			       0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
	uint8_t *const images[] = {save, restore};
	const size_t sizes[] = {sizeof(save), sizeof(restore)};

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(images); i++) {
		struct vm_check_locker locker = {0};

		if (!(vm_check_expect(message,
				      pnp_vm_init(vm, NULL, NULL, images[i], sizes[i]) == 0,
				      "pnp_vm_init() refuses a good image") &&
		      vm_check_expect(
			      message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED,
			      "a statement of the lock state without a port does not end the "
			      "payload as unsupported") &&
		      vm_check_expect(message,
				      pnp_vm_init(vm, &vm_check_lockless_port, &locker, images[i],
						  sizes[i]) == 0,
				      "pnp_vm_init() refuses a good image") &&
		      vm_check_expect(
			      message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED,
			      "a statement of the lock state without the lock_save member does "
			      "not end the payload as unsupported") &&
		      vm_check_expect(
			      message, locker.reports == 2U,
			      "a statement of the lock state without the lock_save member does "
			      "not let the keys go") &&
		      vm_check_expect(message, vm_check_locker_reads(&locker) == 0U,
				      "a statement of the lock state without the lock_save member "
				      "reads a variable"))) {
			return false;
		}
	}

	return true;
}

/*
 * The save calls lock_save once and reads nothing. The restore reads each of
 * the six variables of the lock state once in its first step, also when that
 * step waits for the gap, and none later: here it strikes Caps Lock, then Num
 * Lock after a gap. Each of its strokes is traced with the unit of the
 * restore, not with the unit after it, also a stroke that a later step strikes
 * after the gap.
 */
static bool vm_check_lock_reads(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_locker locker = {0};
	struct vm_check_locker alone = {0};
	/* The save, a keystroke, and the restore, whose first step comes inside the gap. */
	uint8_t image[12] = {0xEA, 0xEB, 0x04, 0x00, 0xEB, 0xEB,
			     0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
	/* The units that the keystroke and the two strokes of the restore name. */
	static const uint32_t units[] = {1U, 2U, 2U};
	/* Alone, the restore is the first unit. */
	static const uint32_t alone_units[] = {0U, 0U};
	/* The keystroke goes up here, and the gap after it ends at the restore's first press. */
	const int64_t up = PNP_VM_KEY_DOWN_MS;
	int64_t now = up + PNP_VM_KEY_GAP_MS;
	int64_t alone_now = 0;

	if (!(vm_check_expect(
		      message,
		      pnp_vm_init(vm, &vm_check_locking_port, &locker, image, sizeof(image)) == 0,
		      "pnp_vm_init() refuses a good image") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_RUNNING && locker.saves == 1U &&
				      vm_check_locker_reads(&locker) == 0U && locker.reports == 0U,
			      "the save does not call lock_save once, or reads or presses") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, 0) == PNP_VM_WAITING &&
				      pnp_vm_step(vm, up) == PNP_VM_RUNNING && locker.reports == 2U,
			      "the keystroke after the save does not run") &&
	      vm_check_expect(message,
			      pnp_vm_step(vm, up) == PNP_VM_WAITING && pnp_vm_deadline(vm) == now &&
				      locker.reports == 2U,
			      "the restore does not wait for the gap before its first stroke") &&
	      vm_check_expect(message, vm_check_read_once(&locker),
			      "a restore does not read the lock state once in its first step, "
			      "before the gap") &&
	      vm_check_expect(message,
			      vm_check_to_end(vm, &now) && pnp_vm_fault(vm) == PNP_VM_FAULT_NONE &&
				      locker.reports == 6U,
			      "the restore does not strike two keys") &&
	      vm_check_expect(
		      message, vm_check_strokes_at(&locker, units, VM_CHECK_ARRAY_SIZE(units)),
		      "the strokes of a restore are not traced with the unit of the restore") &&
	      vm_check_expect(message, vm_check_read_once(&locker) && locker.saves == 1U,
			      "a restore reads the lock state after its first step, or calls "
			      "lock_save"))) {
		return false;
	}

	/* The restore alone: its first step strikes at once. */
	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_locking_port, &alone, &image[4],
					   sizeof(image) - 4U) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_WAITING && alone.reports == 1U &&
				       vm_check_read_once(&alone),
			       "a restore does not read the lock state once in its first step") &&
	       vm_check_expect(message,
			       vm_check_to_end(vm, &alone_now) && alone.reports == 4U &&
				       vm_check_read_once(&alone) && alone.saves == 0U,
			       "a restore reads the lock state after its first step, or calls "
			       "lock_save") &&
	       vm_check_expect(
		       message,
		       vm_check_strokes_at(&alone, alone_units, VM_CHECK_ARRAY_SIZE(alone_units)),
		       "the strokes of a restore are not traced with the unit of the restore");
}

/* The bounds of the random integer, whose values the machine keeps. */
#define VM_CHECK_ID_RANDOM_MIN 0x42F0U
#define VM_CHECK_ID_RANDOM_MAX 0x42F1U

/* The most calls of random whose bounds the port below keeps. */
#define VM_CHECK_DRAWS 4U

/* What the port below saw of the draws, and of the reads of reserved variables. */
struct vm_check_drawer {
	/* A call gives the largest number below its bound, and with this the bound more. */
	bool beyond;
	/* The calls of random, and the bounds that the first ones asked for. */
	uint32_t calls;
	uint32_t bounds[VM_CHECK_DRAWS];
	/* The calls of reserved_get, and those for a value that a draw uses. */
	uint32_t asked;
	uint32_t asked_kept;
};

static uint32_t vm_check_drawer_random(void *ctx, uint32_t bound)
{
	struct vm_check_drawer *drawer = ctx;

	if (drawer->calls < VM_CHECK_DRAWS) {
		drawer->bounds[drawer->calls] = bound;
	}

	drawer->calls++;

	return (bound - 1U) + (drawer->beyond ? bound : 0U);
}

/* Supplies no value, and counts what it is asked for. */
static bool vm_check_drawer_get(void *ctx, uint16_t id, uint16_t *value)
{
	struct vm_check_drawer *drawer = ctx;

	(void)value;
	drawer->asked++;
	if (id == VM_CHECK_ID_RANDOM_MIN || id == VM_CHECK_ID_RANDOM_MAX ||
	    id == PNP_VM_ID_JITTER_ENABLED || id == PNP_VM_ID_JITTER_MAX) {
		drawer->asked_kept++;
	}

	return false;
}

static const struct pnp_vm_port vm_check_drawing_port = {
	.reserved_get = vm_check_drawer_get,
	.random = vm_check_drawer_random,
};

/*
 * Without the port's random member a read of a random value that the caller
 * does not supply ends the payload as unsupported and lets every key go, and
 * the gap stays fixed while jitter is on: with no port, and with a port that
 * lacks the member.
 */
static bool vm_check_draw_unsupported(char message[VM_CHECK_MESSAGE_SIZE])
{
	static const struct pnp_vm_port *const ports[] = {NULL, &vm_check_counting_port};
	static const char *const names[] = {"without a port", "with a port without random"};
	struct pnp_vm *vm = &vm_check_machine;

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(ports); i++) {
		struct vm_check_counter counter = {0};
		/* A pool of one register, a held key, then the random integer to the register. */
		uint8_t draw[18] = {0xE8, 0xE8, 0x00, 0x00, 0xE8, 0xE8, 0xFF, 0xF8, 0x04,
				    0x00, 0xE8, 0x01, 0x00, 0x01, 0xA8, 0x42, 0x00, 0x00};
		/* Jitter on, then two keystrokes. */
		uint8_t gap[12] = {0xE8, 0x01, 0xA2, 0x42, 0x68, 0x42,
				   0x00, 0x00, 0x04, 0x00, 0x05, 0x00};
		const char *wrong = NULL;

		if (pnp_vm_init(vm, ports[i], &counter, draw, sizeof(draw)) != 0) {
			wrong = "refuses a good image";
		} else if (pnp_vm_step(vm, 0) != PNP_VM_RUNNING ||
			   pnp_vm_step(vm, 0) != PNP_VM_DONE ||
			   pnp_vm_fault(vm) != PNP_VM_FAULT_UNSUPPORTED) {
			wrong = "does not end the payload at a random value as unsupported";
		} else if (counter.reports != ((ports[i] != NULL) ? 2U : 0U)) {
			wrong = "does not let the keys go at a random value";
		} else if (pnp_vm_init(vm, ports[i], &counter, gap, sizeof(gap)) != 0) {
			wrong = "refuses a good image";
		} else if (pnp_vm_step(vm, 0) != PNP_VM_RUNNING ||
			   pnp_vm_reserved(vm, PNP_VM_ID_JITTER_ENABLED) != 1U ||
			   pnp_vm_step(vm, 0) != PNP_VM_WAITING ||
			   pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) != PNP_VM_RUNNING ||
			   pnp_vm_step(vm, PNP_VM_KEY_DOWN_MS) != PNP_VM_WAITING ||
			   pnp_vm_deadline(vm) != PNP_VM_KEY_DOWN_MS + PNP_VM_KEY_GAP_MS) {
			wrong = "does not keep the fixed gap while jitter is on";
		}

		if (wrong != NULL) {
			(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "a machine %s %s", names[i],
				       wrong);
			return false;
		}
	}

	return true;
}

/* A drawn id, the bound that a read of it asks for, and its value for the largest number. */
struct vm_check_drawn {
	uint16_t id;
	uint32_t bound;
	uint16_t last;
};

/*
 * The last values are those of the image below, whose map holds in slot s
 * the usage 04 + s with Left Shift: the key of z is slot 25, usage 1D, and the
 * key of 0 slot 35, usage 27.
 */
static const struct vm_check_drawn vm_check_drawns[] = {
	/* The random integer, between the bounds that it starts with, 0 and 9. */
	{0x42A8U, 10U, 9U},
	{0x42F3U, 65536U, 0xFFFFU},
	/* z, Z, Z, 9, ) and ). */
	{0x42F4U, 26U, 0x7AU},
	{0x42F5U, 26U, 0x5AU},
	{0x42F6U, 52U, 0x5AU},
	{0x42F7U, 10U, 0x39U},
	{0x42F8U, 10U, 0x29U},
	{0x42F9U, 72U, 0x29U},
	/* The keys of z and 0, with Shift cleared or as stored. */
	{0x42FAU, 26U, 0x001DU},
	{0x42FBU, 26U, 0x021DU},
	{0x42FCU, 10U, 0x0027U},
	{0x42FDU, 10U, 0x0227U},
	{0x42FEU, 72U, 0x0227U},
	{0x42FFU, 52U, 0x021DU},
};

/* The units of the image below: two brackets, 38 registers and an assignment. */
#define VM_CHECK_DRAW_UNITS 44U

/*
 * An image that assigns a drawn id to its first register. After that register
 * the pool holds the word that a compiler writes before the map of the random
 * keys, and the 36 slots of the map.
 */
static void vm_check_draw_image(uint8_t image[2U * VM_CHECK_DRAW_UNITS], uint16_t id)
{
	static const uint8_t head[] = {0xE8, 0xE8, 0x00, 0x00, 0xEE, 0xEE};
	/* The closing bracket, then the assignment of the id to register 1. */
	uint8_t tail[] = {0xE8, 0xE8, 0xE8, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
	size_t at = sizeof(head);

	memcpy(image, head, sizeof(head));
	for (uint32_t slot = 0U; slot < 36U; slot++) {
		image[at++] = (uint8_t)(0x04U + slot);
		image[at++] = 0x02U;
	}

	/* The id is a word: its low byte first. */
	tail[6] = (uint8_t)id;
	tail[7] = (uint8_t)(id >> 8);
	memcpy(&image[at], tail, sizeof(tail));
}

/*
 * A read of each drawn id asks the caller first, then calls random once with
 * the bound of the id's class, and the largest number below the bound gives
 * the last value of the class. A number that the port must not give, the
 * largest one and the bound more, gives the same value: no read leaves the
 * class or the map.
 */
static bool vm_check_draw_bounds(char message[VM_CHECK_MESSAGE_SIZE])
{
	/* What a wrong value means, for the largest number and for one beyond the bound. */
	static const char *const values[] = {
		"the largest number does not give the last value of",
		"a number beyond the bound leaves the class of",
	};
	struct pnp_vm *vm = &vm_check_machine;
	uint8_t image[2U * VM_CHECK_DRAW_UNITS];

	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(vm_check_drawns); i++) {
		const struct vm_check_drawn *drawn = &vm_check_drawns[i];

		for (size_t beyond = 0U; beyond < VM_CHECK_ARRAY_SIZE(values); beyond++) {
			struct vm_check_drawer drawer = {.beyond = (beyond != 0U)};
			const char *wrong = NULL;

			vm_check_draw_image(image, drawn->id);
			if (pnp_vm_init(vm, &vm_check_drawing_port, &drawer, image,
					sizeof(image)) != 0) {
				wrong = "pnp_vm_init() refuses the image of";
			} else if (pnp_vm_step(vm, 0) != PNP_VM_RUNNING ||
				   pnp_vm_fault(vm) != PNP_VM_FAULT_NONE) {
				wrong = "an assignment does not run for";
			} else if (drawer.asked != 1U) {
				wrong = "the caller is not asked once for";
			} else if (drawer.calls != 1U || drawer.bounds[0] != drawn->bound) {
				wrong = "random is not called once with the bound of";
			} else if (vm_check_word(image, 1U) != drawn->last) {
				wrong = values[beyond];
			}

			if (wrong != NULL) {
				(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "%s %x", wrong,
					       (unsigned int)drawn->id);
				return false;
			}
		}
	}

	return true;
}

/*
 * A draw takes the values that the machine keeps: the caller is asked for the
 * random integer, and neither for its bounds nor for the two values of jitter.
 */
static bool vm_check_draw_kept(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	struct vm_check_drawer drawer = {0};
	/* A pool of one register; jitter on; the random integer to the register; two keystrokes. */
	uint8_t image[26] = {0xE8, 0xE8, 0x00, 0x00, 0xE8, 0xE8, 0xE8, 0x01, 0xA2,
			     0x42, 0x68, 0x42, 0x00, 0x00, 0xE8, 0x01, 0x00, 0x01,
			     0xA8, 0x42, 0x00, 0x00, 0x04, 0x00, 0x05, 0x00};
	int64_t now = 0;

	return vm_check_expect(
		       message,
		       pnp_vm_init(vm, &vm_check_drawing_port, &drawer, image, sizeof(image)) == 0,
		       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       vm_check_to_end(vm, &now) && pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			       "a payload that draws does not end") &&
	       vm_check_expect(message,
			       drawer.calls == 3U && drawer.bounds[0] == 10U &&
				       drawer.bounds[1] == 21U && drawer.bounds[2] == 21U,
			       "the integer and the gaps do not draw from the kept values") &&
	       vm_check_expect(message, drawer.asked == 1U && drawer.asked_kept == 0U,
			       "the caller is asked for a value that a draw takes");
}

/* What the ports below saw of the statements of the payload's file and of the attack mode. */
struct vm_check_device {
	struct pnp_vm *vm;
	/* The calls of payload_file and of mode_slot, and the value of the last one of each. */
	uint32_t files;
	uint32_t slots;
	enum pnp_vm_payload_file file;
	enum pnp_vm_mode_slot slot;
	/* A call came with a context other than this record. */
	bool wrong_ctx;
	/* With ask set, mode_slot asks for the button handler in its call and keeps the answer. */
	bool ask;
	bool answer;
	/* In a call of payload_file the machine looked blocked, or an event ended a wait. */
	bool blocked;
	/* The reports, the entries of the handler and the unit of the last entry. */
	uint32_t reports;
	uint32_t entries;
	uint32_t entry_at;
};

/*
 * The record of the ports below, which every check also gives pnp_vm_init()
 * as the context of their calls. A call that comes with another context is
 * marked, and that context is never read.
 */
static struct vm_check_device vm_check_seen;

static struct vm_check_device *vm_check_device_of(void *ctx)
{
	if (ctx != &vm_check_seen) {
		vm_check_seen.wrong_ctx = true;
	}

	return &vm_check_seen;
}

static void vm_check_device_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	(void)report;
	vm_check_device_of(ctx)->reports++;
}

static void vm_check_device_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	struct vm_check_device *device = vm_check_device_of(ctx);

	if (what == PNP_VM_TRACE_HANDLER && value == 1U) {
		device->entries++;
		device->entry_at = at;
	}
}

static void vm_check_device_file(void *ctx, enum pnp_vm_payload_file what)
{
	struct vm_check_device *device = vm_check_device_of(ctx);

	device->files++;
	device->file = what;

	/* The machine is in the middle of an instruction, and so not blocked. */
	if (pnp_vm_blocked_on(device->vm) != 0U || !vm_check_no_event_counts(device->vm)) {
		device->blocked = true;
	}
}

static void vm_check_device_slot(void *ctx, enum pnp_vm_mode_slot what)
{
	struct vm_check_device *device = vm_check_device_of(ctx);

	device->slots++;
	device->slot = what;

	if (device->ask) {
		device->answer = pnp_vm_request_handler(device->vm);
	}
}

static const struct pnp_vm_port vm_check_device_port = {
	.report = vm_check_device_report,
	.trace = vm_check_device_trace,
	.payload_file = vm_check_device_file,
	.mode_slot = vm_check_device_slot,
};

/* The same port with only one of the two members. */
static const struct pnp_vm_port vm_check_file_port = {
	.report = vm_check_device_report,
	.trace = vm_check_device_trace,
	.payload_file = vm_check_device_file,
};

static const struct pnp_vm_port vm_check_slot_port = {
	.report = vm_check_device_report,
	.trace = vm_check_device_trace,
	.mode_slot = vm_check_device_slot,
};

/* One of the four statements: its first byte, the member that serves it, and its value there. */
struct vm_check_statement {
	uint8_t first;
	bool slot;
	uint8_t value;
};

/* The second byte of each statement is E9. */
static const struct vm_check_statement vm_check_statements[] = {
	{0xF8, false, (uint8_t)PNP_VM_PAYLOAD_FILE_HIDE},
	{0xF9, false, (uint8_t)PNP_VM_PAYLOAD_FILE_RESTORE},
	{0xEA, true, (uint8_t)PNP_VM_MODE_SLOT_SAVE},
	{0xEB, true, (uint8_t)PNP_VM_MODE_SLOT_RESTORE},
};

/* Whether an expectation about a statement holds. One that does not names the statement. */
static bool vm_check_about(char message[VM_CHECK_MESSAGE_SIZE],
			   const struct vm_check_statement *statement, bool holds, const char *text)
{
	if (!holds) {
		(void)snprintf(message, VM_CHECK_MESSAGE_SIZE, "%02x e9: %s",
			       (unsigned int)statement->first, text);
	}

	return holds;
}

/* Whether the record shows one call of the member that serves a statement, with its value. */
static bool vm_check_called(const struct vm_check_statement *statement)
{
	if (statement->slot) {
		return vm_check_seen.slots == 1U && vm_check_seen.files == 0U &&
		       (uint8_t)vm_check_seen.slot == statement->value;
	}

	return vm_check_seen.files == 1U && vm_check_seen.slots == 0U &&
	       (uint8_t)vm_check_seen.file == statement->value;
}

/*
 * A hold of a key, then a statement, with no port and with a port that has
 * only the member that does not serve the statement: the payload ends as
 * unsupported and lets every key go, and that member is not called.
 */
static bool vm_check_device_ends(char message[VM_CHECK_MESSAGE_SIZE],
				 const struct vm_check_statement *statement)
{
	struct pnp_vm *vm = &vm_check_machine;
	const struct pnp_vm_port *other =
		statement->slot ? &vm_check_file_port : &vm_check_slot_port;
	uint8_t image[6] = {0xFF, 0xF8, 0x04, 0x00, statement->first, 0xE9};

	vm_check_seen = (struct vm_check_device){.vm = vm};

	return vm_check_about(message, statement,
			      pnp_vm_init(vm, NULL, NULL, image, sizeof(image)) == 0 &&
				      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED,
			      "without a port the payload does not end as unsupported") &&
	       vm_check_about(message, statement,
			      pnp_vm_init(vm, other, &vm_check_seen, image, sizeof(image)) == 0 &&
				      pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				      pnp_vm_step(vm, 0) == PNP_VM_DONE &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_UNSUPPORTED,
			      "without its member the payload does not end as unsupported") &&
	       vm_check_about(message, statement, vm_check_seen.reports == 2U,
			      "without its member the keys are not let go") &&
	       vm_check_about(message, statement,
			      vm_check_seen.files == 0U && vm_check_seen.slots == 0U,
			      "without its member the other member is called");
}

/*
 * A statement, then a keystroke, on a port with the member that serves the
 * statement: the step makes one call of the member, with the statement's value
 * and the caller's context, and nothing else. It returns PNP_VM_RUNNING
 * without a report, and the next step presses the key.
 */
static bool vm_check_device_call(char message[VM_CHECK_MESSAGE_SIZE],
				 const struct vm_check_statement *statement,
				 const struct pnp_vm_port *port)
{
	struct pnp_vm *vm = &vm_check_machine;
	uint8_t image[4] = {statement->first, 0xE9, 0x04, 0x00};

	vm_check_seen = (struct vm_check_device){.vm = vm};

	return vm_check_about(message, statement,
			      pnp_vm_init(vm, port, &vm_check_seen, image, sizeof(image)) == 0 &&
				      pnp_vm_step(vm, 0) == PNP_VM_RUNNING,
			      "the step of the statement does not return running") &&
	       vm_check_about(message, statement, vm_check_called(statement),
			      "the member that serves it is not called once with its value") &&
	       vm_check_about(message, statement,
			      !vm_check_seen.wrong_ctx && vm_check_seen.reports == 0U &&
				      pnp_vm_fault(vm) == PNP_VM_FAULT_NONE,
			      "the call lacks the caller's context, or the step does more") &&
	       vm_check_about(message, statement,
			      pnp_vm_step(vm, 0) == PNP_VM_WAITING && vm_check_seen.reports == 1U &&
				      vm_check_called(statement),
			      "the next step does not press the key after it");
}

/*
 * Each of the four statements ends the payload without the member that serves
 * it, and calls that member, alone in the port or beside the other, with it.
 */
static bool vm_check_device_statements(char message[VM_CHECK_MESSAGE_SIZE])
{
	for (size_t i = 0U; i < VM_CHECK_ARRAY_SIZE(vm_check_statements); i++) {
		const struct vm_check_statement *statement = &vm_check_statements[i];
		const struct pnp_vm_port *own =
			statement->slot ? &vm_check_slot_port : &vm_check_file_port;

		if (!vm_check_device_ends(message, statement) ||
		    !vm_check_device_call(message, statement, own) ||
		    !vm_check_device_call(message, statement, &vm_check_device_port)) {
			return false;
		}
	}

	return true;
}

/*
 * A request for the handler from inside the call of mode_slot is taken, and
 * the next step enters the handler. Inside the call of payload_file the
 * machine is not blocked, and pnp_vm_event() ends nothing.
 */
static bool vm_check_device_inside(char message[VM_CHECK_MESSAGE_SIZE])
{
	struct pnp_vm *vm = &vm_check_machine;
	/* The definition of a handler that types a key, a save of the attack mode, a hide. */
	uint8_t image[14] = {0xEA, 0xEE, 0x00, 0x01, 0x05, 0x00, 0xEB,
			     0xF4, 0x00, 0x01, 0xEA, 0xE9, 0xF8, 0xE9};
	int64_t now = 0;

	vm_check_seen = (struct vm_check_device){.vm = vm, .ask = true};

	return vm_check_expect(message,
			       pnp_vm_init(vm, &vm_check_device_port, &vm_check_seen, image,
					   sizeof(image)) == 0,
			       "pnp_vm_init() refuses a good image") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       pnp_vm_step(vm, 0) == PNP_VM_RUNNING &&
				       vm_check_seen.slots == 1U && vm_check_seen.answer &&
				       vm_check_seen.entries == 0U,
			       "a request from inside the call of mode_slot is dropped") &&
	       vm_check_expect(message,
			       pnp_vm_step(vm, 0) == PNP_VM_WAITING &&
				       vm_check_seen.entries == 1U && vm_check_seen.entry_at == 2U,
			       "the step after a request from inside mode_slot does not enter the "
			       "handler") &&
	       vm_check_expect(message,
			       vm_check_to_end(vm, &now) && pnp_vm_fault(vm) == PNP_VM_FAULT_NONE &&
				       vm_check_seen.files == 1U && vm_check_seen.slots == 1U,
			       "the payload does not go on after the handler to its end") &&
	       vm_check_expect(message, !vm_check_seen.blocked,
			       "the machine is blocked or takes an event inside the call of "
			       "payload_file") &&
	       vm_check_expect(message, !vm_check_seen.wrong_ctx,
			       "a call lacks the caller's context");
}

bool vm_check_interface(char message[VM_CHECK_MESSAGE_SIZE])
{
	message[0] = '\0';

	return vm_check_arguments(message) && vm_check_mode_first(message) &&
	       vm_check_deadlines(message) && vm_check_delay(message) && vm_check_clock(message) &&
	       vm_check_pairs(message) && vm_check_kept(message) && vm_check_reads(message) &&
	       vm_check_depth(message) && vm_check_traced(message) && vm_check_alone(message) &&
	       vm_check_mode_kept(message) && vm_check_events(message) &&
	       vm_check_wait_unsupported(message) && vm_check_wait_inside(message) &&
	       vm_check_wait_init(message) && vm_check_storage_idle(message) &&
	       vm_check_requests(message) && vm_check_request_in_report(message) &&
	       vm_check_request_in_wait(message) && vm_check_request_in_trace(message) &&
	       vm_check_handler_depth(message) && vm_check_handler_traced(message) &&
	       vm_check_handler_marks(message) && vm_check_handler_drops(message) &&
	       vm_check_lock_unsupported(message) && vm_check_lock_reads(message) &&
	       vm_check_draw_unsupported(message) && vm_check_draw_bounds(message) &&
	       vm_check_draw_kept(message) && vm_check_device_statements(message) &&
	       vm_check_device_inside(message);
}
