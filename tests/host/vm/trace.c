/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Prints what the virtual machine does with an image: the tool to look at one
 * payload, step by step. Jobs come on standard input, one command per line:
 *
 *   job <name>            starts a job: no image, no input, no event, no
 *                         draw, the default limits, and a port without wait,
 *                         lock_save, random, payload_file and mode_slot
 *   image <hex>           the image: hexadecimal digits without white space
 *   input <id> <value>    a reserved variable that the caller supplies, as the
 *                         inputs of a vector do: the machine takes the value
 *                         at every read (both numbers in hexadecimal, of 16
 *                         bits); a later input of the same id replaces it
 *   events                the job's port has the member wait, as the port of
 *                         a vector with events has
 *   event <time> <name>   an event that the run delivers, as the events of a
 *                         vector: the time in decimal, not before the time of
 *                         the event before it, and the name of the event
 *                         (button, storage_active, storage_idle, caps_on,
 *                         caps_off, num_on, num_off, scroll_on, scroll_off),
 *                         or handler, which asks for the button handler
 *                         instead; implies events
 *   lock_save             the job's port has the member lock_save, as the
 *                         port of a vector whose lock_save is true has
 *   draws                 the job's port has the member random, as the port
 *                         of a vector with draws has
 *   draw <n>              the number that the next call of random gives, as
 *                         the draws of a vector: decimal, from 0 to
 *                         4294967295; implies draws
 *   payload_file          the job's port has the member payload_file, as the
 *                         port of a vector whose payload_file is true has
 *   mode_slot             the job's port has the member mode_slot, as the
 *                         port of a vector whose mode_slot is true has
 *   steps <n>             the most steps to run, decimal (default 200000)
 *   restarts <n>          the most restarts of the payload to follow, decimal
 *                         (default 0)
 *   run                   runs the job and prints its trace; every run starts
 *                         from the image as the job read it, and from its
 *                         first draw
 *
 * An empty line is passed over. A line that is not one of these, or whose
 * argument cannot be read, is reported on standard error, and the exit status
 * is then 1; the lines after it are still read.
 *
 * The trace of a job is one line "# <name>", one line per event and a last
 * line "." Events, with numbers in hexadecimal unless said otherwise:
 *
 *   B <unit>...           the unit of every instruction from the first one on
 *                         and, when the image frames to its end, the number of
 *                         its units (decimal): the boundaries of a vector
 *   I <unit> <word>       an instruction starts (unit in decimal)
 *   H <unit> <0|1>        the button handler starts, 1 with the first unit of
 *                         its body, or the close that ends it is executed, 0
 *                         with the unit of the close (unit in decimal)
 *   D <ms>                a delay starts (decimal)
 *   S <key>               a keystroke starts: usage, modifiers in the high byte
 *   R <time> <report>     a keyboard report, with the time in milliseconds (decimal)
 *   L <led>               the status LED: 0 off, 1 green, 2 red
 *   X <value>             an exfiltrated value
 *   A <mode> ...          an attack mode statement
 *   W <id> <value>        the payload wrote a reserved variable
 *   P <time> <names>      the machine called wait, with the time (decimal) and
 *                         the names of the events that end the wait, joined
 *                         by +: an entry of the waits of a vector
 *   T <time> <name> <0|1> the run delivered an event at that time (decimal);
 *                         1 when the machine took it to end a wait. For
 *                         handler, the run asked for the handler: 1 when the
 *                         machine took the request
 *   K                     the machine called lock_save
 *   N <bound> <number>    the machine called random with the bound, and the
 *                         call gave the job's next number (both decimal). A
 *                         call for which the job has no number left, or whose
 *                         number is not below the bound, gives 0 and prints -
 *                         for the number; it is reported on standard error,
 *                         and the exit status is then 1
 *   F <time> <what>       the machine called payload_file, with the time
 *                         (decimal) and hide or restore: an entry of the
 *                         payload_files of a vector
 *   M <time> <what>       the machine called mode_slot, with the time
 *                         (decimal) and save or restore: an entry of the
 *                         mode_slots of a vector
 *   G <value>...          the registers at the end
 *   V <id>=<value>...     the values that the machine keeps of the reserved
 *                         variables at the end
 *   E <end> <fault> <time> <steps>
 *                         how the run ended, in the words of the end of a
 *                         vector: done, running (the step limit came first),
 *                         restart (one restart more than the job follows),
 *                         refused (the machine refused the image) or blocked
 *                         (the machine waits for an event, and no event is
 *                         left); then the fault, the time and the number of
 *                         steps (decimal)
 *
 * The time is virtual and starts at 0. Before each step the run delivers, in
 * order, every event whose time is not after the clock. After the step, a wait
 * for a time takes the clock to its end, or to the time of the next event when
 * that comes first. A wait for an event, and the end of the payload, take the
 * clock to the time of the next event; with no event left they end the run.
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <plugnpwn/vm.h>

#include "trace.h"

#define MAX_INPUTS    64
#define MAX_EVENTS    64
#define MAX_DRAWS     64
#define DEFAULT_STEPS 200000U
#define LINE_MAX_SIZE (2 * PNP_VM_IMAGE_MAX + 64)

struct input {
	uint16_t id;
	uint16_t value;
};

struct event {
	int64_t time;
	enum pnp_vm_event event;
	/* A request for the button handler instead of the event. */
	bool handler;
};

struct job {
	char name[128];
	uint8_t *image;
	size_t size;
	struct input inputs[MAX_INPUTS];
	size_t input_count;
	/* The port has wait; the events, and how many of them a run has delivered. */
	bool has_wait;
	struct event events[MAX_EVENTS];
	size_t event_count;
	size_t delivered;
	/* The port has lock_save. */
	bool has_lock_save;
	/*
	 * The port has random; the numbers that it gives, how many calls a run
	 * has made, and whether a call of the run lacked its number or got one
	 * that was not below its bound.
	 */
	bool has_random;
	uint32_t draws[MAX_DRAWS];
	size_t draw_count;
	size_t drawn;
	bool bad_draw;
	/* The port has payload_file, and mode_slot. */
	bool has_payload_file;
	bool has_mode_slot;
	uint32_t steps;
	uint32_t restarts;
	int64_t now;
};

/* The names of the events, as jobs and traces write them. */
static const char *const event_names[] = {
	[PNP_VM_EVENT_BUTTON] = "button",
	[PNP_VM_EVENT_STORAGE_ACTIVE] = "storage_active",
	[PNP_VM_EVENT_STORAGE_IDLE] = "storage_idle",
	[PNP_VM_EVENT_CAPS_ON] = "caps_on",
	[PNP_VM_EVENT_CAPS_OFF] = "caps_off",
	[PNP_VM_EVENT_NUM_ON] = "num_on",
	[PNP_VM_EVENT_NUM_OFF] = "num_off",
	[PNP_VM_EVENT_SCROLL_ON] = "scroll_on",
	[PNP_VM_EVENT_SCROLL_OFF] = "scroll_off",
};

/* What payload_file and mode_slot are asked for, as jobs and traces write it. */
static const char *const payload_file_words[] = {
	[PNP_VM_PAYLOAD_FILE_HIDE] = "hide",
	[PNP_VM_PAYLOAD_FILE_RESTORE] = "restore",
};

static const char *const mode_slot_words[] = {
	[PNP_VM_MODE_SLOT_SAVE] = "save",
	[PNP_VM_MODE_SLOT_RESTORE] = "restore",
};

static const uint16_t reserved_ids[PNP_VM_RESERVED_COUNT] = {
	0x4280, 0x4281, 0x4284, 0x4285, 0x4286, 0x4287, 0x4288, 0x4289, 0x4290, 0x4291, 0x4292,
	0x4293, 0x4294, 0x4295, 0x4296, 0x4297, 0x4298, 0x4299, 0x429A, 0x429B, 0x429C, 0x429D,
	0x429F, 0x42A0, 0x42A2, 0x42A3, 0x42A4, 0x42A8, 0x42F0, 0x42F1, 0x42F2, 0x42F3, 0x42F4,
	0x42F5, 0x42F6, 0x42F7, 0x42F8, 0x42F9, 0x42FA, 0x42FB, 0x42FC, 0x42FD, 0x42FE, 0x42FF,
};

static const struct input *find_input(const struct job *job, uint16_t id)
{
	for (size_t i = 0; i < job->input_count; i++) {
		if (job->inputs[i].id == id) {
			return &job->inputs[i];
		}
	}

	return NULL;
}

static void port_report(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE])
{
	struct job *job = ctx;

	printf("R %" PRId64 " ", job->now);
	for (size_t i = 0; i < PNP_VM_REPORT_SIZE; i++) {
		printf("%02x", report[i]);
	}
	printf("\n");
}

static void port_led(void *ctx, enum pnp_vm_led led)
{
	(void)ctx;
	printf("L %x\n", (unsigned int)led);
}

static void port_exfil(void *ctx, uint16_t value)
{
	(void)ctx;
	printf("X %x\n", value);
}

static void print_string(const char *name, const struct pnp_vm_string *string)
{
	if (!string->present) {
		return;
	}

	printf(" %s=", name);
	for (size_t i = 0; i < string->length; i++) {
		printf("%s%x", (i == 0) ? "" : ",", string->text[i]);
	}
}

static void port_attackmode(void *ctx, const struct pnp_vm_attackmode *mode)
{
	(void)ctx;
	printf("A %x", (unsigned int)mode->mode);
	if (mode->has_vid) {
		printf(" vid=%x", mode->vid);
	}
	if (mode->has_pid) {
		printf(" pid=%x", mode->pid);
	}
	print_string("man", &mode->manufacturer);
	print_string("prod", &mode->product);
	print_string("serial", &mode->serial);
	printf("\n");
}

static bool port_reserved_get(void *ctx, uint16_t id, uint16_t *value)
{
	const struct input *input = find_input(ctx, id);

	if (input == NULL) {
		return false;
	}

	*value = input->value;

	return true;
}

static void port_reserved_set(void *ctx, uint16_t id, uint16_t value)
{
	(void)ctx;
	printf("W %x %x\n", id, value);
}

static void port_trace(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value)
{
	(void)ctx;

	switch (what) {
	case PNP_VM_TRACE_INSTRUCTION:
		printf("I %" PRIu32 " %" PRIx32 "\n", at, value);
		break;
	case PNP_VM_TRACE_DELAY:
		printf("D %" PRIu32 "\n", value);
		break;
	case PNP_VM_TRACE_STROKE:
		printf("S %" PRIx32 "\n", value);
		break;
	case PNP_VM_TRACE_HANDLER:
		printf("H %" PRIu32 " %" PRIu32 "\n", at, value);
		break;
	default:
		break;
	}
}

static void port_wait(void *ctx, uint32_t events)
{
	const struct job *job = ctx;
	const char *join = "";

	printf("P %" PRId64 " ", job->now);
	for (int event = PNP_VM_EVENT_BUTTON; event <= PNP_VM_EVENT_SCROLL_OFF; event++) {
		if ((events & (1U << event)) != 0U) {
			printf("%s%s", join, event_names[event]);
			join = "+";
		}
	}

	/* Bits that name no event. */
	if (events == 0U || (events >> (PNP_VM_EVENT_SCROLL_OFF + 1)) != 0U) {
		printf("%s?", join);
	}
	printf("\n");
}

static void port_lock_save(void *ctx)
{
	(void)ctx;
	printf("K\n");
}

static uint32_t port_random(void *ctx, uint32_t bound)
{
	struct job *job = ctx;
	/* Every call counts, also one that finds no number left or a number too large. */
	size_t n = job->drawn++;
	uint32_t number;

	if (n >= job->draw_count) {
		printf("N %" PRIu32 " -\n", bound);
		fprintf(stderr, "%s: draw %zu: no number left for the bound %" PRIu32 "\n",
			job->name, n, bound);
		job->bad_draw = true;
		return 0U;
	}

	number = job->draws[n];
	if (number >= bound) {
		printf("N %" PRIu32 " -\n", bound);
		fprintf(stderr, "%s: draw %zu: %" PRIu32 ", not below the bound %" PRIu32 "\n",
			job->name, n, number, bound);
		job->bad_draw = true;
		return 0U;
	}

	printf("N %" PRIu32 " %" PRIu32 "\n", bound, number);

	return number;
}

/* The word of a value of payload_file or mode_slot; ? for a value that has none. */
static const char *call_word(const char *const words[2], unsigned int what)
{
	return (what < 2U) ? words[what] : "?";
}

static void port_payload_file(void *ctx, enum pnp_vm_payload_file what)
{
	const struct job *job = ctx;

	printf("F %" PRId64 " %s\n", job->now, call_word(payload_file_words, (unsigned int)what));
}

static void port_mode_slot(void *ctx, enum pnp_vm_mode_slot what)
{
	const struct job *job = ctx;

	printf("M %" PRId64 " %s\n", job->now, call_word(mode_slot_words, (unsigned int)what));
}

/* The members of the port that every job has; run() adds those of the job. */
static const struct pnp_vm_port port = {
	.report = port_report,
	.led = port_led,
	.exfil = port_exfil,
	.attackmode = port_attackmode,
	.reserved_get = port_reserved_get,
	.reserved_set = port_reserved_set,
	.trace = port_trace,
};

static const char *fault_name(enum pnp_vm_fault fault)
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

/*
 * Delivers, in order, every event of the job whose time is not after the
 * clock, and asks for the handler where the job does.
 */
static void deliver(struct pnp_vm *vm, struct job *job)
{
	while (job->delivered < job->event_count && job->events[job->delivered].time <= job->now) {
		const struct event *event = &job->events[job->delivered];

		if (event->handler) {
			bool taken = pnp_vm_request_handler(vm);

			printf("T %" PRId64 " handler %d\n", job->now, taken ? 1 : 0);
		} else {
			bool ended = pnp_vm_event(vm, event->event);

			printf("T %" PRId64 " %s %d\n", job->now, event_names[event->event],
			       ended ? 1 : 0);
		}

		job->delivered++;
	}
}

/* Runs a job and prints its trace. Returns false when there is no memory for it. */
static bool run(struct job *job)
{
	static struct pnp_vm vm;
	/* The port of the run: the machine uses it only while the run lasts. */
	struct pnp_vm_port members = port;
	const char *end = "running";
	uint8_t *image = NULL;
	uint32_t start;
	uint32_t steps = 0U;
	uint32_t restarts = 0U;

	/*
	 * The machine writes to the image, so every run steps a copy of its own: a
	 * block of the image's size, outside which the address sanitiser sees any
	 * access.
	 */
	if (job->size > 0U) {
		image = malloc(job->size);
		if (image == NULL) {
			return false;
		}

		memcpy(image, job->image, job->size);
	}

	printf("# %s\n", job->name);

	if (job->has_wait) {
		members.wait = port_wait;
	}

	if (job->has_lock_save) {
		members.lock_save = port_lock_save;
	}

	if (job->has_random) {
		members.random = port_random;
	}

	if (job->has_payload_file) {
		members.payload_file = port_payload_file;
	}

	if (job->has_mode_slot) {
		members.mode_slot = port_mode_slot;
	}

	job->drawn = 0;
	job->bad_draw = false;
	if (pnp_vm_init(&vm, &members, job, image, job->size) != 0) {
		printf("E refused none 0 0\n.\n");
		free(image);
		return true;
	}

	start = pnp_vm_start(&vm);

	/*
	 * The boundaries: the image read as one run of instructions from its first
	 * one, to its end or to an instruction that runs past it.
	 */
	printf("B");
	for (uint32_t at = start;;) {
		uint32_t width = pnp_vm_width(&vm, at);

		printf(" %" PRIu32, at);
		if (width == 0U) {
			break;
		}
		at += width;
	}
	printf("\n");

	job->now = 0;
	job->delivered = 0;
	while (steps < job->steps) {
		enum pnp_vm_status status;
		bool pending;

		deliver(&vm, job);
		status = pnp_vm_step(&vm, job->now);
		steps++;
		pending = job->delivered < job->event_count;

		if (status == PNP_VM_DONE || status == PNP_VM_BLOCKED) {
			/* Events that are left are delivered at their times before the end. */
			if (!pending) {
				end = (status == PNP_VM_DONE) ? "done" : "blocked";
				break;
			}

			job->now = job->events[job->delivered].time;
		} else if (status == PNP_VM_WAITING) {
			job->now = pnp_vm_deadline(&vm);
			if (pending && job->events[job->delivered].time < job->now) {
				job->now = job->events[job->delivered].time;
			}
		} else if (status == PNP_VM_RESTART) {
			if (restarts == job->restarts) {
				end = "restart";
				break;
			}

			restarts++;
		}
	}

	/* The registers: the units between the two brackets of the pool. */
	printf("G");
	for (uint32_t k = 1; k + 1U < start; k++) {
		printf(" %x", (unsigned int)(image[2 * k] | (image[2 * k + 1] << 8)));
	}
	printf("\nV");
	for (size_t i = 0; i < PNP_VM_RESERVED_COUNT; i++) {
		printf(" %x=%x", reserved_ids[i], pnp_vm_reserved(&vm, reserved_ids[i]));
	}
	printf("\nE %s %s %" PRId64 " %" PRIu32 "\n.\n", end, fault_name(pnp_vm_fault(&vm)),
	       job->now, steps);

	free(image);

	return true;
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}

	return -1;
}

/* Reads the image of a job from a string of hexadecimal digits. */
static bool read_image(struct job *job, const char *hex)
{
	size_t digits = strlen(hex);

	free(job->image);
	job->image = NULL;
	job->size = 0;

	if ((digits % 2) != 0) {
		return false;
	}

	/* A block of the image's size: the address sanitiser sees any access outside it. */
	job->image = malloc((digits == 0) ? 1 : digits / 2);
	if (job->image == NULL) {
		return false;
	}

	for (size_t i = 0; i < digits / 2; i++) {
		int high = hex_digit(hex[2 * i]);
		int low = hex_digit(hex[2 * i + 1]);

		if (high < 0 || low < 0) {
			return false;
		}

		job->image[i] = (uint8_t)((high << 4) | low);
	}

	job->size = digits / 2;

	return true;
}

/* Reads a number of 16 bits from hexadecimal digits, and nothing else. */
static bool read_word(const char *text, uint16_t *word)
{
	uint32_t value = 0U;

	if (*text == '\0') {
		return false;
	}

	for (const char *c = text; *c != '\0'; c++) {
		int digit = hex_digit(*c);

		if (digit < 0) {
			return false;
		}

		value = (value << 4) | (uint32_t)digit;
		if (value > UINT16_MAX) {
			return false;
		}
	}

	*word = (uint16_t)value;

	return true;
}

/*
 * Reads "<id> <value>" into the inputs of a job. An input of an id that the
 * job has already replaces the value.
 */
static bool read_input(struct job *job, char *argument)
{
	char *space = strchr(argument, ' ');
	uint16_t id;
	uint16_t value;

	if (space == NULL) {
		return false;
	}

	*space = '\0';
	if (!read_word(argument, &id) || !read_word(space + 1, &value)) {
		return false;
	}

	for (size_t i = 0; i < job->input_count; i++) {
		if (job->inputs[i].id == id) {
			job->inputs[i].value = value;
			return true;
		}
	}

	if (job->input_count == MAX_INPUTS) {
		return false;
	}

	job->inputs[job->input_count].id = id;
	job->inputs[job->input_count].value = value;
	job->input_count++;

	return true;
}

/* Reads a time from decimal digits, and nothing else: from 0 to INT64_MAX. */
static bool read_time(const char *text, int64_t *time)
{
	uint64_t value = 0U;

	if (*text == '\0') {
		return false;
	}

	for (const char *c = text; *c != '\0'; c++) {
		uint64_t digit;

		if (*c < '0' || *c > '9') {
			return false;
		}

		digit = (uint64_t)(*c - '0');
		if (value > ((uint64_t)INT64_MAX - digit) / 10U) {
			return false;
		}

		value = value * 10U + digit;
	}

	*time = (int64_t)value;

	return true;
}

/* Finds an event by its name. */
static bool find_event(const char *name, enum pnp_vm_event *event)
{
	for (int i = PNP_VM_EVENT_BUTTON; i <= PNP_VM_EVENT_SCROLL_OFF; i++) {
		if (strcmp(name, event_names[i]) == 0) {
			*event = (enum pnp_vm_event)i;
			return true;
		}
	}

	return false;
}

/*
 * Reads "<time> <name>" into the events of a job: an event at that time, not
 * before the event before it, or with the name handler a request for the
 * handler. The job's port then has wait.
 */
static bool read_event(struct job *job, char *argument)
{
	char *space = strchr(argument, ' ');
	enum pnp_vm_event event = PNP_VM_EVENT_BUTTON;
	bool handler;
	int64_t time;

	if (space == NULL || job->event_count == MAX_EVENTS) {
		return false;
	}

	*space = '\0';
	if (!read_time(argument, &time) ||
	    (job->event_count > 0 && time < job->events[job->event_count - 1].time)) {
		return false;
	}

	handler = strcmp(space + 1, "handler") == 0;
	if (!handler && !find_event(space + 1, &event)) {
		return false;
	}

	job->events[job->event_count].time = time;
	job->events[job->event_count].event = event;
	job->events[job->event_count].handler = handler;
	job->event_count++;
	job->has_wait = true;

	return true;
}

/* Reads a count from decimal digits, and nothing else: from 0 to UINT32_MAX. */
static bool read_count(const char *text, uint32_t *count)
{
	uint64_t value = 0U;

	if (*text == '\0') {
		return false;
	}

	for (const char *c = text; *c != '\0'; c++) {
		if (*c < '0' || *c > '9') {
			return false;
		}

		value = value * 10U + (uint64_t)(*c - '0');
		if (value > UINT32_MAX) {
			return false;
		}
	}

	*count = (uint32_t)value;

	return true;
}

/* Reads the number that the next call of random gives. The job's port then has random. */
static bool read_draw(struct job *job, const char *argument)
{
	uint32_t number;

	if (job->draw_count == MAX_DRAWS || !read_count(argument, &number)) {
		return false;
	}

	job->draws[job->draw_count] = number;
	job->draw_count++;
	job->has_random = true;

	return true;
}

int trace_main(void)
{
	static struct job job;
	char *line = malloc(LINE_MAX_SIZE);
	int status = EXIT_SUCCESS;

	if (line == NULL) {
		return EXIT_FAILURE;
	}

	job.steps = DEFAULT_STEPS;

	while (fgets(line, LINE_MAX_SIZE, stdin) != NULL) {
		char *space;
		char *argument;

		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '\0') {
			continue;
		}

		space = strchr(line, ' ');
		if (space != NULL) {
			*space = '\0';
			argument = space + 1;
		} else {
			argument = line + strlen(line);
		}

		if (strcmp(line, "job") == 0) {
			snprintf(job.name, sizeof(job.name), "%s", argument);
			free(job.image);
			job.image = NULL;
			job.size = 0;
			job.input_count = 0;
			job.has_wait = false;
			job.event_count = 0;
			job.has_lock_save = false;
			job.has_random = false;
			job.draw_count = 0;
			job.has_payload_file = false;
			job.has_mode_slot = false;
			job.steps = DEFAULT_STEPS;
			job.restarts = 0U;
		} else if (strcmp(line, "image") == 0) {
			if (!read_image(&job, argument)) {
				fprintf(stderr, "%s: bad image\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "input") == 0) {
			if (!read_input(&job, argument)) {
				fprintf(stderr, "%s: bad input\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "events") == 0 && *argument == '\0') {
			job.has_wait = true;
		} else if (strcmp(line, "event") == 0) {
			if (!read_event(&job, argument)) {
				fprintf(stderr, "%s: bad event\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "lock_save") == 0 && *argument == '\0') {
			job.has_lock_save = true;
		} else if (strcmp(line, "draws") == 0 && *argument == '\0') {
			job.has_random = true;
		} else if (strcmp(line, "draw") == 0) {
			if (!read_draw(&job, argument)) {
				fprintf(stderr, "%s: bad draw\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "payload_file") == 0 && *argument == '\0') {
			job.has_payload_file = true;
		} else if (strcmp(line, "mode_slot") == 0 && *argument == '\0') {
			job.has_mode_slot = true;
		} else if (strcmp(line, "steps") == 0) {
			if (!read_count(argument, &job.steps)) {
				fprintf(stderr, "%s: bad steps\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "restarts") == 0) {
			if (!read_count(argument, &job.restarts)) {
				fprintf(stderr, "%s: bad restarts\n", job.name);
				status = EXIT_FAILURE;
			}
		} else if (strcmp(line, "run") == 0 && *argument == '\0') {
			if (!run(&job)) {
				fprintf(stderr, "%s: no memory for the image\n", job.name);
				status = EXIT_FAILURE;
			} else if (job.bad_draw) {
				/* Each call of random that went wrong was reported when it came. */
				status = EXIT_FAILURE;
			}
		} else {
			/* The line as it came, with its first space put back. */
			if (space != NULL) {
				*space = ' ';
			}
			fprintf(stderr, "unknown command: %s\n", line);
			status = EXIT_FAILURE;
		}
	}

	free(job.image);
	free(line);

	return status;
}
