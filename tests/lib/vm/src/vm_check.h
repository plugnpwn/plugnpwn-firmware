/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Runs PnP Script images on the virtual machine and compares what the machine
 * does with what a test vector expects. Plain C: the test suite and the host
 * program use the same file. The cases are C tables that scripts/vm_vectors.py
 * writes from the vector files.
 */

#ifndef PLUGNPWN_TESTS_LIB_VM_VM_CHECK_H_
#define PLUGNPWN_TESTS_LIB_VM_VM_CHECK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plugnpwn/vm.h>

/* The expectations that a case can have, as bits of its member checks. */
#define VM_CHECK_TIME          (1U << 0)
#define VM_CHECK_STROKES       (1U << 1)
#define VM_CHECK_DELAY         (1U << 2)
#define VM_CHECK_REPORTS       (1U << 3)
#define VM_CHECK_REGISTERS     (1U << 4)
#define VM_CHECK_BOUNDARIES    (1U << 5)
#define VM_CHECK_RESERVED      (1U << 6)
#define VM_CHECK_WRITES        (1U << 7)
#define VM_CHECK_LEDS          (1U << 8)
#define VM_CHECK_EXFIL         (1U << 9)
#define VM_CHECK_ATTACKMODES   (1U << 10)
#define VM_CHECK_WAITS         (1U << 11)
#define VM_CHECK_HANDLERS      (1U << 12)
#define VM_CHECK_LOCK_SAVES    (1U << 13)
#define VM_CHECK_BOUNDS        (1U << 14)
#define VM_CHECK_PAYLOAD_FILES (1U << 15)
#define VM_CHECK_MODE_SLOTS    (1U << 16)

/* How a run ends. */
enum vm_check_end {
	/* The payload ended. */
	VM_CHECK_DONE,
	/* The case's step limit was reached first. */
	VM_CHECK_RUNNING,
	/* The payload restarted itself once more than the case follows. */
	VM_CHECK_RESTART,
	/* The machine refused the image. */
	VM_CHECK_REFUSED,
	/* The machine was blocked, and no event of the case was left. */
	VM_CHECK_BLOCKED,
};

/* A reserved variable with a value. */
struct vm_check_pair {
	uint16_t id;
	uint16_t value;
};

/* A keyboard report with the time at which it is sent, in milliseconds. */
struct vm_check_report {
	int64_t time;
	uint8_t report[PNP_VM_REPORT_SIZE];
};

/* The event of a vector that asks for the button handler instead of delivering an event. */
#define VM_CHECK_HANDLER 0xFFU

/* What the caller delivers, an event or a request for the handler, and its time in milliseconds. */
struct vm_check_event {
	int64_t time;
	/* An enum pnp_vm_event, or VM_CHECK_HANDLER. */
	uint8_t event;
};

/* A call of the port's wait member: its time, and the events that end the wait. */
struct vm_check_wait {
	int64_t time;
	uint32_t events;
};

/* A call of the port's payload_file or mode_slot member: its time, and what it asks for. */
struct vm_check_call {
	int64_t time;
	/* An enum pnp_vm_payload_file or an enum pnp_vm_mode_slot. */
	uint8_t what;
};

struct vm_check_case {
	const char *name;
	/* The image; NULL when it has no byte. */
	const uint8_t *image;
	uint32_t size;
	/* The most steps to run, and the number of restarts to follow. */
	uint32_t steps;
	uint32_t restarts;
	/* The reserved variables that the caller supplies. */
	const struct vm_check_pair *inputs;
	uint16_t input_count;
	/* The port has the wait member: the case has events, if only an empty list. */
	bool port_wait;
	/* The port has the lock_save member. */
	bool port_lock_save;
	/* The events that the caller delivers, and its requests, in the order of their times. */
	const struct vm_check_event *events;
	uint32_t event_count;
	/* The port has the random member: the case has draws, if only an empty list. */
	bool port_random;
	/*
	 * The port has the payload_file member, and the mode_slot member. They
	 * fill the padding after port_random, so that a case does not grow.
	 */
	bool port_payload_file;
	bool port_mode_slot;
	/* The numbers that the port's random member gives, one for each call, in order. */
	const uint32_t *draws;
	uint32_t draw_count;
	/* Which of the expectations below the case has. */
	uint32_t checks;
	/* How the run ends: an enum vm_check_end and an enum pnp_vm_fault. */
	uint8_t end;
	uint8_t fault;
	/* The time at the end, in milliseconds from the start. */
	int64_t time;
	/* The sum of the delays. */
	uint64_t delay_ms;
	/* The keystrokes: usage, with the modifiers in the high byte. */
	const uint16_t *strokes;
	uint32_t stroke_count;
	/* The keyboard reports. */
	const struct vm_check_report *reports;
	uint32_t report_count;
	/* The registers at the end. */
	const uint16_t *registers;
	uint32_t register_count;
	/*
	 * The instruction boundaries from the first instruction on, and the number
	 * of units when the image frames to its end.
	 */
	const uint16_t *boundaries;
	uint32_t boundary_count;
	/* The reserved variables whose value at the end is not their first value. */
	const struct vm_check_pair *reserved;
	uint32_t reserved_count;
	/* The writes of reserved variables that the caller is told. */
	const struct vm_check_pair *writes;
	uint32_t write_count;
	/* The LED commands: enum pnp_vm_led. */
	const uint8_t *leds;
	uint32_t led_count;
	/* The exfiltrated values. */
	const uint16_t *exfil;
	uint32_t exfil_count;
	/* The attack mode statements, each as text; see vm_check.c for the form. */
	const char *const *attackmodes;
	uint32_t attackmode_count;
	/* The calls of the port's wait member. */
	const struct vm_check_wait *waits;
	uint32_t wait_count;
	/* What the requests for the button handler return, in order. */
	const bool *handlers;
	uint32_t handler_count;
	/* The number of calls of the port's lock_save member. */
	uint32_t lock_saves;
	/* The bounds that the calls of the port's random member ask for, in order. */
	const uint32_t *bounds;
	uint32_t bound_count;
	/* The calls of the port's payload_file member, and those of its mode_slot member. */
	const struct vm_check_call *payload_files;
	uint32_t payload_file_count;
	const struct vm_check_call *mode_slots;
	uint32_t mode_slot_count;
};

/* The cases, and a buffer of the size of their largest image for the image of a run. */
extern const struct vm_check_case vm_check_cases[];
extern const size_t vm_check_case_count;
extern uint8_t vm_check_buffer[];
extern const size_t vm_check_buffer_size;

/* Size of the buffer that takes the description of a difference. */
#define VM_CHECK_MESSAGE_SIZE 160

/*
 * Runs one case. Returns true when the machine did what the case expects.
 * Otherwise message holds the first difference.
 */
bool vm_check_run(const struct vm_check_case *c, char message[VM_CHECK_MESSAGE_SIZE]);

/*
 * Checks the interface where no vector reaches, such as what its functions do
 * with wrong arguments. Returns true when all of it holds. Otherwise message
 * says what does not.
 */
bool vm_check_interface(char message[VM_CHECK_MESSAGE_SIZE]);

#endif /* PLUGNPWN_TESTS_LIB_VM_VM_CHECK_H_ */
