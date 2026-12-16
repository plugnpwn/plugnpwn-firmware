/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The PnP Script virtual machine.
 *
 * The machine runs one PnP Script image. It is plain C: it allocates nothing,
 * keeps no global state, never waits and never reads a clock. The caller owns
 * the image and the machine's state, gives the time to every step, delivers
 * the events that end a wait of the payload, asks for the payload's button
 * handler and carries out the effects through a table of functions, the port.
 *
 * The values of a payload are 16-bit numbers without a sign, from 0 to
 * 65,535: in its registers, in the reserved variables, in what it exfiltrates
 * and in the ids and strings of an attack mode statement.
 */

#ifndef PLUGNPWN_VM_H_
#define PLUGNPWN_VM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_vm PnP Script virtual machine
 * @{
 */

/** Size of the largest image the machine accepts, in bytes: 65,535 units. */
#define PNP_VM_IMAGE_MAX 131070U

/** Number of call frames. A call that finds every frame in use ends the payload. */
#ifdef CONFIG_PNP_VM_CALL_DEPTH
#define PNP_VM_CALL_DEPTH CONFIG_PNP_VM_CALL_DEPTH
#else
#define PNP_VM_CALL_DEPTH 64
#endif

/**
 * Time between the press and the release of a keystroke, in milliseconds. It
 * counts from the time given to the step that presses: see pnp_vm_step().
 */
#ifdef CONFIG_PNP_VM_KEY_DOWN_MS
#define PNP_VM_KEY_DOWN_MS CONFIG_PNP_VM_KEY_DOWN_MS
#else
#define PNP_VM_KEY_DOWN_MS 5
#endif

/**
 * Time between a release and the next press while jitter is off or the port
 * has no random member, in milliseconds. It counts from the time given to the
 * step that lets go: see pnp_vm_step(). While jitter is on and the port has
 * random, a draw takes its place: see #PNP_VM_ID_JITTER_ENABLED.
 */
#ifdef CONFIG_PNP_VM_KEY_GAP_MS
#define PNP_VM_KEY_GAP_MS CONFIG_PNP_VM_KEY_GAP_MS
#else
#define PNP_VM_KEY_GAP_MS 5
#endif

/** Size of a keyboard report, in bytes: modifiers, zero, six usages. */
#define PNP_VM_REPORT_SIZE 8

/** Number of usages a keyboard report holds. */
#define PNP_VM_REPORT_KEYS 6

/** Most characters of an identifier string that the machine hands over: a longer one is cut. */
#define PNP_VM_STRING_MAX 32

/** Number of reserved variables. */
#define PNP_VM_RESERVED_COUNT 44

/**
 * @name Ids of reserved variables that a caller is likely to need
 * @{
 */
/** The button is enabled. */
#define PNP_VM_ID_BUTTON_ENABLED      0x4280U
/** The payload has defined a button handler. */
#define PNP_VM_ID_BUTTON_USER_DEFINED 0x4281U
/** The device shows its own states on the LED. */
#define PNP_VM_ID_SYSTEM_LEDS_ENABLED 0x4286U
/**
 * While this variable is not 0 and the port has a random member, the gap
 * before every key press is a random time from 0 to the value of
 * #PNP_VM_ID_JITTER_MAX milliseconds, both included, in place of
 * #PNP_VM_KEY_GAP_MS: one draw for each gap, made in the step that lets go.
 * The machine uses the value that it keeps and does not ask reserved_get.
 */
#define PNP_VM_ID_JITTER_ENABLED      0x42A2U
/**
 * The longest gap before a key press while #PNP_VM_ID_JITTER_ENABLED is not
 * 0 and the port has a random member, in milliseconds. The machine uses the
 * value that it keeps and does not ask reserved_get.
 */
#define PNP_VM_ID_JITTER_MAX          0x42A3U
/** @} */

/** What pnp_vm_step() tells its caller to do next. */
enum pnp_vm_status {
	/** Call pnp_vm_step() again. */
	PNP_VM_RUNNING,
	/** Call pnp_vm_step() again at the time pnp_vm_deadline() gives. */
	PNP_VM_WAITING,
	/**
	 * The payload waits for an event: the machine is blocked until
	 * pnp_vm_event() delivers one of those that pnp_vm_blocked_on() gives.
	 * A step returns this exactly when the machine is blocked as the step
	 * returns, and a step while it is blocked changes nothing, unless a
	 * request for the button handler waits: see pnp_vm_request_handler().
	 * The wait has no time-out, and pnp_vm_deadline() has no meaning while
	 * it lasts.
	 */
	PNP_VM_BLOCKED,
	/**
	 * The payload restarted itself. Do what a start of the payload needs:
	 * when pnp_vm_mode_first() returns false, present the keyboard again,
	 * as before the first step. Then call pnp_vm_step() again.
	 */
	PNP_VM_RESTART,
	/**
	 * The payload has ended. Further steps do nothing, until
	 * pnp_vm_request_handler() takes a request: the steps after it run the
	 * payload's button handler.
	 */
	PNP_VM_DONE,
};

/**
 * @brief What can end a wait of the payload.
 *
 * A wait for "on" or "off" waits for the change into that state: a lock key
 * that is on already does not end a wait for "on".
 */
enum pnp_vm_event {
	/** The button was pressed. */
	PNP_VM_EVENT_BUTTON,
	/** The host sent a command to the drive. */
	PNP_VM_EVENT_STORAGE_ACTIVE,
	/** The drive became inactive. */
	PNP_VM_EVENT_STORAGE_IDLE,
	/** Caps Lock went on. */
	PNP_VM_EVENT_CAPS_ON,
	/** Caps Lock went off. */
	PNP_VM_EVENT_CAPS_OFF,
	/** Num Lock went on. */
	PNP_VM_EVENT_NUM_ON,
	/** Num Lock went off. */
	PNP_VM_EVENT_NUM_OFF,
	/** Scroll Lock went on. */
	PNP_VM_EVENT_SCROLL_ON,
	/** Scroll Lock went off. */
	PNP_VM_EVENT_SCROLL_OFF,
};

/**
 * @brief Why a payload ended before its end, for diagnosis.
 *
 * The keys that a payload holds stay held when it ends. Two faults are the
 * exception, as they say.
 */
enum pnp_vm_fault {
	/** No fault. */
	PNP_VM_FAULT_NONE,
	/** The operands of an instruction run past the end of the image. */
	PNP_VM_FAULT_TRUNCATED,
	/** The register pool has no closing bracket. */
	PNP_VM_FAULT_POOL,
	/** A false block, or the definition of the button handler, has no close. */
	PNP_VM_FAULT_BLOCK,
	/** The target of a jump or a call lies beyond the end of the image. */
	PNP_VM_FAULT_TARGET,
	/**
	 * A call found every call frame in use. The machine lets every key go:
	 * it empties the hold table and sends an empty report.
	 */
	PNP_VM_FAULT_STACK,
	/**
	 * The machine cannot carry out the instruction: it waits for an event and
	 * the port has no wait member, it saves or restores the host's lock state
	 * and the port has no lock_save member, it hides or restores the
	 * payload's file and the port has no payload_file member, it saves or
	 * restores the attack mode and the port has no mode_slot member, or it
	 * needs a random value that the caller does not supply and the machine
	 * cannot draw. The machine lets every key go, as for #PNP_VM_FAULT_STACK.
	 */
	PNP_VM_FAULT_UNSUPPORTED,
};

/** The colours of the status LED that a payload can ask for. */
enum pnp_vm_led {
	/** The LED is off. */
	PNP_VM_LED_OFF,
	/** Green. */
	PNP_VM_LED_GREEN,
	/** Red. */
	PNP_VM_LED_RED,
};

/** The attack modes. The values are those of the variable that reports the mode. */
enum pnp_vm_mode {
	/** No USB function. */
	PNP_VM_MODE_OFF,
	/** A keyboard. */
	PNP_VM_MODE_HID,
	/** A mass storage device. */
	PNP_VM_MODE_STORAGE,
	/** A keyboard and a mass storage device. */
	PNP_VM_MODE_HID_STORAGE,
};

/** One identifier string of an attack mode statement. */
struct pnp_vm_string {
	/** The statement has this string. */
	bool present;
	/** Number of characters. */
	uint8_t length;
	/**
	 * The characters, one value of the image per character. The entries
	 * from the length on are zero.
	 */
	uint16_t text[PNP_VM_STRING_MAX];
};

/**
 * @brief An attack mode statement with its operands resolved.
 *
 * The machine does not interpret the identifiers: it hands over the values
 * that the image holds.
 */
struct pnp_vm_attackmode {
	/** The mode that the statement asks for. */
	enum pnp_vm_mode mode;
	/** The statement has a vendor id. */
	bool has_vid;
	/** The statement has a product id. */
	bool has_pid;
	/** The vendor id: the value of its operand, as the image holds it. */
	uint16_t vid;
	/** The product id, in the same way. */
	uint16_t pid;
	/** The manufacturer string. */
	struct pnp_vm_string manufacturer;
	/** The product string. */
	struct pnp_vm_string product;
	/** The serial number string. */
	struct pnp_vm_string serial;
};

/** What a payload asks for its file on the card. */
enum pnp_vm_payload_file {
	/** Hide the payload's file. */
	PNP_VM_PAYLOAD_FILE_HIDE,
	/** Restore the payload's file. */
	PNP_VM_PAYLOAD_FILE_RESTORE,
};

/** What a payload asks for the saved attack mode. */
enum pnp_vm_mode_slot {
	/** Save the attack mode. */
	PNP_VM_MODE_SLOT_SAVE,
	/** Restore the saved attack mode. */
	PNP_VM_MODE_SLOT_RESTORE,
};

/** What a trace call reports. */
enum pnp_vm_trace {
	/** An instruction starts: @p at is its unit, @p value its first word. */
	PNP_VM_TRACE_INSTRUCTION,
	/**
	 * A delay starts: @p at is the unit of its instruction, @p value its
	 * length in milliseconds. A delay that the button handler interrupts is
	 * not traced again when it goes on.
	 */
	PNP_VM_TRACE_DELAY,
	/**
	 * A keystroke starts: @p at is the unit of its instruction, @p value the
	 * usage, with the modifiers in the high byte. Each stroke of a restore of
	 * the lock state is traced as a keystroke, with the unit of the restore.
	 */
	PNP_VM_TRACE_STROKE,
	/**
	 * The button handler starts or ends. At its entry @p at is the first
	 * unit of its body and @p value 1; at the close that ends it, @p at is
	 * the unit of the close and @p value 0. A handler that a stop, a
	 * restart, a fault or the end of the image ends is not traced at its
	 * end.
	 */
	PNP_VM_TRACE_HANDLER,
};

/**
 * @brief The port: what the machine asks of its caller.
 *
 * Every member may be NULL: the effect then does not happen, and a read of a
 * reserved variable takes the value that the machine keeps. Five things end
 * the payload with #PNP_VM_FAULT_UNSUPPORTED instead: a read of a random
 * value, which the machine does not keep, while random is NULL and
 * reserved_get gives no value; a wait for an event while wait is NULL; a save
 * or a restore of the lock state while lock_save is NULL; a hide or a restore
 * of the payload's file while payload_file is NULL; and a save or a restore
 * of the attack mode while mode_slot is NULL. While random is NULL, the gap
 * before a key press stays #PNP_VM_KEY_GAP_MS.
 *
 * The machine calls these functions only from inside pnp_vm_step(). A
 * function of the port must not call pnp_vm_init() or pnp_vm_step() on the
 * machine that called it; it may call pnp_vm_event(),
 * pnp_vm_request_handler() and pnp_vm_blocked_on(). A pointer that a function
 * receives is valid only during the call: a caller that needs the report or
 * the statement later copies it.
 */
struct pnp_vm_port {
	/**
	 * @brief Send one keyboard report.
	 *
	 * Returns once the host has taken the report, or cannot take it. The
	 * machine does not send a report again when the host could not take
	 * it. Two reports in a row can be equal. A wait that the same step
	 * starts counts from the time given to pnp_vm_step(), not from the
	 * return of this call.
	 */
	void (*report)(void *ctx, const uint8_t report[PNP_VM_REPORT_SIZE]);
	/** @brief Set the status LED. */
	void (*led)(void *ctx, enum pnp_vm_led led);
	/** @brief Take one value that the payload exfiltrates. */
	void (*exfil)(void *ctx, uint16_t value);
	/** @brief Carry out an attack mode statement. */
	void (*attackmode)(void *ctx, const struct pnp_vm_attackmode *mode);
	/**
	 * @brief Supply the value of a reserved variable.
	 *
	 * Called for every read of a reserved variable by the payload. The
	 * machine never changes a variable that a payload cannot write and that
	 * is not random, such as the lock-key states or the current attack mode,
	 * vendor id and product id: when this function gives no value, such a
	 * variable reads its start value, zero.
	 *
	 * A draw is no such read: for the bounds of the random integer, 0x42F0
	 * and 0x42F1, and for the two variables of jitter, the machine uses the
	 * values that it keeps and does not call this function.
	 *
	 * @retval true @p value holds the variable's value.
	 * @retval false The machine uses the value it keeps. It keeps none for
	 *               a random value, 0x42A8 and 0x42F3 to 0x42FF: such a
	 *               value is drawn with random, and without random the
	 *               payload ends with #PNP_VM_FAULT_UNSUPPORTED. The seed,
	 *               0x42F2, is a kept value like any other: without a value
	 *               from the caller it reads 0 and does not end the payload.
	 */
	bool (*reserved_get)(void *ctx, uint16_t id, uint16_t *value);
	/**
	 * @brief Learn that the payload wrote a reserved variable.
	 *
	 * Called after the machine has kept the value, also when the value is
	 * the one that the variable had.
	 */
	void (*reserved_set)(void *ctx, uint16_t id, uint16_t value);
	/** @brief Follow the execution, for tests and diagnosis. */
	void (*trace)(void *ctx, enum pnp_vm_trace what, uint32_t at, uint32_t value);
	/**
	 * @brief Learn that a wait for an event began.
	 *
	 * Called once for each wait instruction that blocks the machine, and
	 * for nothing else. @p events has the bit (1U << event) of every enum
	 * pnp_vm_event that ends the wait. The machine is blocked before the
	 * call: inside it pnp_vm_blocked_on() gives @p events, and an event
	 * that the call delivers with pnp_vm_event() ends the wait at once.
	 *
	 * Without this function a wait instruction ends the payload with
	 * #PNP_VM_FAULT_UNSUPPORTED: a caller that delivers no events never
	 * gets a payload that waits for ever.
	 */
	void (*wait)(void *ctx, uint32_t events);
	/**
	 * @brief Copy the host's present lock state to the saved one.
	 *
	 * Called once for each save statement of the payload. The lock state is
	 * the caller's, and the machine never changes it: the present state of
	 * Caps Lock, Num Lock and Scroll Lock is 0x4290 to 0x4292, the saved
	 * state 0x4293 to 0x4295, each read as a payload reads it, the value
	 * from reserved_get first. After this call the saved state is to read
	 * as the present state does.
	 *
	 * A restore statement does not call this function. In its first step,
	 * before it waits for the gap before a press, it reads the six
	 * variables once each, and then strikes the key of every lock whose two
	 * values differ, one of them 0 and the other not: Caps Lock, Num Lock,
	 * then Scroll Lock, each as a keystroke with no modifier of its own
	 * that leaves the modifier flag as it is.
	 *
	 * Without this function both statements end the payload with
	 * #PNP_VM_FAULT_UNSUPPORTED: a caller that keeps no lock state cannot
	 * save or restore it, and the payload must not run on as if it had.
	 */
	void (*lock_save)(void *ctx);
	/**
	 * @brief Draw a number from 0 to @p bound - 1, each equally likely.
	 *
	 * @p bound is from 1 to 65,536. Called once for each read of a random
	 * value, 0x42A8 or 0x42F3 to 0x42FF, that reserved_get does not supply,
	 * and once for each gap before a key press while jitter is on: see
	 * #PNP_VM_ID_JITTER_ENABLED. Each call is a new draw. The machine turns
	 * the number into the value: an integer between the kept values of
	 * 0x42F0 and 0x42F1, in either order; 16 bits; a character; or a key from
	 * the map of the random keys, the last 36 registers of the register pool.
	 * A read of a key from a pool of fewer than 36 registers calls nothing
	 * and ends the payload with #PNP_VM_FAULT_UNSUPPORTED.
	 *
	 * The number must be below @p bound: the machine takes any other
	 * number modulo @p bound, so that it reads nothing outside the map of
	 * the random keys and its own tables.
	 *
	 * Without this function a read of a random value that reserved_get does
	 * not supply ends the payload with #PNP_VM_FAULT_UNSUPPORTED, and the gap
	 * before a key press stays #PNP_VM_KEY_GAP_MS.
	 *
	 * @return The number drawn.
	 */
	uint32_t (*random)(void *ctx, uint32_t bound);
	/**
	 * @brief Hide or restore the payload's file on the card.
	 *
	 * Called once for each statement that hides or restores the payload's
	 * file, with @p what the statement asks for. The machine keeps no state
	 * for these statements: a second hide calls again, and so does a
	 * restore without a hide; what a repeated or an empty request means is
	 * the caller's. The call returns when the caller has done what it does
	 * at once, which may take long, such as a write to the card: the machine
	 * reads no clock, and the step does nothing after the call.
	 *
	 * Without this function both statements end the payload with
	 * #PNP_VM_FAULT_UNSUPPORTED: the file is the device's, and a payload
	 * that asks for it must not run on as if the statement had happened.
	 */
	void (*payload_file)(void *ctx, enum pnp_vm_payload_file what);
	/**
	 * @brief Save the attack mode, or restore the saved one.
	 *
	 * Called once for each statement that saves or restores the attack
	 * mode, with @p what the statement asks for. As for payload_file, the
	 * machine keeps no state for these statements, and the call may take
	 * long, such as for a new presentation on the bus. Neither statement is
	 * an attack mode statement: the machine does not call attackmode for a
	 * restore, the caller changes what it presents inside this call, and
	 * pnp_vm_mode_first() returns false for an image that starts with
	 * either.
	 *
	 * Without this function both statements end the payload with
	 * #PNP_VM_FAULT_UNSUPPORTED, also when the port has payload_file: the
	 * saved attack mode is the device's as well.
	 */
	void (*mode_slot)(void *ctx, enum pnp_vm_mode_slot what);
};

/** One call frame. */
struct pnp_vm_frame {
	/** The unit to return to. */
	uint16_t resume;
	/** The id of the function's block. */
	uint16_t id;
};

/**
 * @brief The state of one machine.
 *
 * The caller provides the storage and reads no member: the functions below
 * are the interface.
 */
struct pnp_vm {
	/** @cond INTERNAL_HIDDEN */
	const struct pnp_vm_port *port;
	void *ctx;
	uint8_t *image;
	/* Number of units in the image. */
	uint32_t units;
	/* Number of registers in the pool. */
	uint32_t registers;
	/* First instruction. */
	uint32_t start;
	/* The next instruction. */
	uint32_t pc;
	/* While the machine is blocked: the events that end its wait. */
	uint32_t events;
	/* When the present wait ends. */
	int64_t deadline;
	/* The earliest time of the next report that presses a key. */
	int64_t next_press;
	uint8_t state;
	uint8_t fault;
	/* The modifier flag. */
	bool flag;
	/*
	 * An operand of the present instruction reads a random value that nobody
	 * supplies or draws.
	 */
	bool unsupported;
	/* The hold table. */
	uint8_t held_modifiers;
	uint8_t held_keys[PNP_VM_REPORT_KEYS];
	/*
	 * The modifiers that the keystroke in progress added before its key: its
	 * release lets them go after the key. 0 when they go together.
	 */
	uint8_t stroke_modifiers;
	/*
	 * A restore of the lock state: the locks whose keys it has still to
	 * strike, bit 0 Caps Lock, bit 1 Num Lock and bit 2 Scroll Lock, and the
	 * unit of the restore.
	 */
	uint8_t restore_locks;
	uint32_t restore_at;
	/* The call stack. */
	uint16_t depth;
	struct pnp_vm_frame frames[PNP_VM_CALL_DEPTH];
	/* The values of the reserved variables. */
	uint16_t reserved[PNP_VM_RESERVED_COUNT];
	/* A definition registered the button handler: the first unit of its body, and its id. */
	bool has_handler;
	uint32_t handler;
	uint16_t handler_id;
	/* A request for the handler waits for the step that enters it. */
	bool requested;
	/* The handler runs. The members below hold what it interrupted. */
	bool handling;
	/* The id of the running handler: its close with this id ends it. */
	uint16_t saved_id;
	/* The depth of the call stack at the entry: the handler's calls stay above it. */
	uint16_t saved_depth;
	/* The state, the next instruction and the modifier flag at the entry. */
	uint8_t saved_state;
	bool saved_flag;
	uint32_t saved_pc;
	/* The time that an interrupted delay has left. */
	int64_t saved_left;
	/* The events of an interrupted wait, and whether one of them came since. */
	uint32_t saved_events;
	bool saved_over;
	/** @endcond */
};

/**
 * @brief Prepare a machine for an image.
 *
 * The image is used in place and is written to: the registers of a payload
 * live in it. It must stay valid, and untouched by others, for as long as the
 * machine is used, and so must the port. Nothing in the content of an image
 * makes this call fail.
 *
 * @param vm The machine.
 * @param port The port; may be NULL.
 * @param ctx Passed to every function of @p port.
 * @param image The image.
 * @param size Its size in bytes.
 *
 * @retval 0 The machine is ready for its first step.
 * @retval -EINVAL @p vm or @p image is NULL, or @p size is zero, odd or
 *                 larger than #PNP_VM_IMAGE_MAX. A machine that was given
 *                 holds no payload then: a step returns #PNP_VM_DONE, and
 *                 the reserved variables have their start values.
 */
int pnp_vm_init(struct pnp_vm *vm, const struct pnp_vm_port *port, void *ctx, uint8_t *image,
		size_t size);

/**
 * @brief Do the next piece of work.
 *
 * One step executes one instruction, or one half of a keystroke. A step
 * before the end of a wait changes nothing, and so does a step while the
 * machine waits for an event, unless a request for the button handler
 * waits: that step enters the handler, as pnp_vm_request_handler()
 * describes, and executes the handler's first instruction. A late step
 * counts from its own time: the machine does not catch up.
 *
 * A step sends at most two keyboard reports, one after the other. An
 * instruction that presses a key together with modifiers that are not held
 * yet sends two: the first adds the modifiers, the second the key as well.
 * When it is a keystroke, its release sends two as well: the first without
 * the key, the second without the modifiers that the keystroke added. A
 * release or an up instruction that names a key and modifiers sends two in the
 * same way: the key goes first, then the modifiers. Other modifiers that are
 * held stay down throughout.
 *
 * The work of one step is bounded by the size of the image, not by a
 * constant: a false block and the body of the button handler's definition
 * are walked to their close, and an attack mode statement is read whole,
 * within one step.
 *
 * @param vm The machine.
 * @param now_ms The present time in milliseconds, from any origin, never
 *               earlier than in the step before. A wait that the step
 *               starts (a delay, the key-down time or the gap before the
 *               next press) counts from this time, also when a report call
 *               of the port took time. A wait that would end after
 *               INT64_MAX ends there.
 *
 * @return What the caller does next.
 */
enum pnp_vm_status pnp_vm_step(struct pnp_vm *vm, int64_t now_ms);

/**
 * @brief The time at which the present wait ends.
 *
 * Valid after a step returned #PNP_VM_WAITING.
 *
 * @param vm The machine.
 *
 * @return The time, on the scale of the times that the steps are given.
 */
int64_t pnp_vm_deadline(const struct pnp_vm *vm);

/**
 * @brief Deliver an event to a machine.
 *
 * Call it from the thread that steps the machine: between two steps, or from
 * inside a call of the port. When the machine is blocked on a wait that
 * @p event ends, the wait is over, and the payload goes on after it, after
 * the button handler when a request for it waits. In every other case the
 * call changes nothing: an event is never kept for a later wait, so only an
 * event that is delivered after a wait began ends it. Inside a call of the
 * port other than wait the machine is in the middle of an instruction, and so
 * not blocked.
 *
 * The one other case: while the button handler runs, the wait of the payload
 * that it interrupted is kept, and an event that ends that wait marks it as
 * over, from inside any call of the port as well. The payload goes on after
 * the wait once the handler has ended. The same event can end a wait of the
 * handler and the kept wait of the payload.
 *
 * @param vm The machine; may be NULL.
 * @param event The event.
 *
 * @retval true The event ended the wait that blocked the machine, or the
 *              wait that the handler interrupted.
 * @retval false It did not: neither the wait that blocks the machine nor a
 *               wait that the handler interrupted and that is not over
 *               ends at @p event, or @p vm is NULL, or @p event is not one
 *               of enum pnp_vm_event. A machine that has ended, or that
 *               holds no payload, is not blocked.
 */
bool pnp_vm_event(struct pnp_vm *vm, enum pnp_vm_event event);

/**
 * @brief The events that end the wait that blocks a machine.
 *
 * A caller that needs them reads them after a step that returned
 * #PNP_VM_BLOCKED. The function may be called wherever pnp_vm_event() may.
 *
 * @param vm The machine; may be NULL.
 *
 * @return The bit (1U << event) of every enum pnp_vm_event that ends the
 *         wait; 0 when the machine is not blocked or @p vm is NULL.
 */
uint32_t pnp_vm_blocked_on(const struct pnp_vm *vm);

/**
 * @brief Ask for the payload's button handler.
 *
 * Call it from the thread that steps the machine: between two steps, or from
 * inside a call of the port. Requests are not queued: while one waits for its
 * entry or the handler runs, another is dropped. The handler is the one whose
 * definition the payload executed last.
 *
 * The handler is entered at the start of the first step at which the machine
 * is ready for the next instruction (also while that instruction waits for the
 * gap before a press, and when no instruction is left), in a delay, blocked on
 * a wait that does not end at #PNP_VM_EVENT_BUTTON, or ended without a fault.
 * While a keystroke is down, the step lets the key go and the next step
 * enters. A restore of the lock state is one instruction: from its first step
 * to the release of its last stroke a request waits, also while the restore
 * waits for the gap before a stroke, and the first step after that release
 * enters. The entry saves what the handler interrupts: the next instruction,
 * the modifier flag, the depth of the call stack, and the time left of a delay
 * or the events of a wait. It clears the modifier flag, and the same step
 * executes the handler's first instruction. The gap before a press, the hold
 * table and every variable stay as the payload left them.
 *
 * The handler's calls stay above the frames of the payload: a return or a
 * function's close that would end a call of the payload is passed over. The
 * handler's close ends the handler wherever it is executed, inside a function
 * that the handler called as well; the call stack falls back to its depth at
 * the entry, and the machine returns to what the handler interrupted. The step
 * that executes the close returns #PNP_VM_RUNNING to go on, #PNP_VM_WAITING
 * for the rest of a delay, #PNP_VM_BLOCKED for a wait that is not over yet,
 * without a new call of the port's wait, or #PNP_VM_DONE for a payload that
 * had ended. A stop, a restart, a fault or the end of the image inside the
 * handler ends or restarts the payload as anywhere else, and the handler with
 * it.
 *
 * While the handler of a payload that has ended runs, its steps return
 * #PNP_VM_RUNNING, #PNP_VM_WAITING or #PNP_VM_BLOCKED as for a payload that
 * runs, and pnp_vm_fault() stays #PNP_VM_FAULT_NONE; the step that ends it
 * returns #PNP_VM_DONE. A caller that got true steps the machine again, also
 * after #PNP_VM_DONE.
 *
 * @param vm The machine; may be NULL.
 *
 * @retval true The request is taken: the handler runs once the machine is at
 *              one of the places of entry above.
 * @retval false The request is dropped and changes nothing: @p vm is NULL or
 *               holds no payload, the payload has executed no definition of a
 *               handler, the handler runs or a request waits for its entry
 *               already, the payload ended with a fault, or the machine waits
 *               for the button.
 */
bool pnp_vm_request_handler(struct pnp_vm *vm);

/**
 * @brief The reason why the payload ended early.
 *
 * @param vm The machine.
 *
 * @return The fault, or #PNP_VM_FAULT_NONE.
 */
enum pnp_vm_fault pnp_vm_fault(const struct pnp_vm *vm);

/**
 * @brief Whether the payload starts with its attack mode.
 *
 * Says whether the image's first instruction, the one at pnp_vm_start(), is
 * an attack mode statement. A payload whose first instruction is any other
 * runs as a keyboard from its start: after a successful pnp_vm_init(), when
 * this function returns false, the caller presents the keyboard,
 * #PNP_VM_MODE_HID, before the first step. When it returns true, the first
 * step carries out the statement through the port, or ends the payload when
 * the statement needs a random value that nobody supplies or draws. A later
 * attack mode statement changes the mode in either case.
 *
 * The answer belongs to the image: it does not change while the payload
 * runs, a restart included. The function changes nothing and calls no
 * function of the port.
 *
 * @param vm The machine.
 *
 * @retval true The first instruction is an attack mode statement.
 * @retval false The first instruction is another one, or an attack mode
 *               statement that runs past the end of the image, which ends
 *               the payload at its first step; or the machine holds no
 *               payload: its image was refused, or no instruction was found
 *               in it.
 */
bool pnp_vm_mode_first(const struct pnp_vm *vm);

/**
 * @brief The value that the machine keeps for a reserved variable.
 *
 * @param vm The machine.
 * @param id The variable's id.
 *
 * @return The kept value; 0 for a random value, of which the machine keeps
 *         none, and for an id that is not a reserved variable.
 */
uint16_t pnp_vm_reserved(const struct pnp_vm *vm, uint16_t id);

/**
 * @brief The unit of the first instruction.
 *
 * @param vm The machine.
 *
 * @return The unit after the register pool; 0 for an image without a pool,
 *         and for one whose pool has no closing bracket.
 */
uint32_t pnp_vm_start(const struct pnp_vm *vm);

/**
 * @brief The number of units of the instruction that starts at a unit.
 *
 * Together with pnp_vm_start() it frames an image without running it.
 *
 * @param vm The machine.
 * @param at The unit.
 *
 * @return The number of units, or 0 when the instruction runs past the end
 *         of the image or @p at is no unit of the image.
 */
uint32_t pnp_vm_width(const struct pnp_vm *vm, uint32_t at);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_VM_H_ */
