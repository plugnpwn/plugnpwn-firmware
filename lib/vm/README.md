<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# The PnP Script virtual machine

A library that runs one PnP Script image, the content of an `inject.bin` file. It is plain
C: it includes no Zephyr header, allocates nothing and keeps no global state. It never
waits and never reads a clock. The caller owns the image and the machine's state, gives the
time to every step, delivers the events that a payload waits for, asks for the payload's
button handler and carries out what the payload does through a table of functions. The
interface is
[`include/plugnpwn/vm.h`](../../include/plugnpwn/vm.h); `CONFIG_PNP_VM` builds the library.

## State

The machine checks an image and frames every instruction of the format. It executes:

- keystrokes and delays, with the timing of the keyboard; a key that goes down together
  with modifiers that are not held yet comes in a report after theirs, and goes up in a
  report before theirs
- assignments with their operators, on registers and reserved variables
- blocks, jumps and functions
- the button handler: its definition is passed over, registers the handler and sets the
  reserved variable that tells of it; at the caller's request the handler interrupts the
  payload, and its close gives control back (R35, R39 to R42)
- the hold table: hold and release, the key and modifier commands, the keyboard reset
- the attack mode statement, the LED commands, the on and off commands, exfiltration, stop
  and restart
- the waits for an event: for the button, for activity of the drive and its end, and for
  the lock keys, when the caller has a `wait` function in its port (R32 to R34)
- the save and the restore of the host's lock state, when the caller has a `lock_save`
  function in its port: the restore strikes the key of each lock whose state differs from
  the saved one (R36)
- random values that the caller does not supply, when it has a `random` function in its
  port: the machine asks for a number below a bound and turns it into an integer, a
  character or a key of the map of the random keys (R23, R28, R37)
- jitter, with the same function: while `$_JITTER_ENABLED` is not 0, the gap before every
  key press is a random time of at most `$_JITTER_MAX` milliseconds (R38)
- hiding and restoring the payload's file when the caller has a `payload_file` function in
  its port, and saving and restoring the attack mode when it has a `mode_slot` function:
  each statement is one call of the function that serves it, and the machine keeps nothing
  of it (R43)

An instruction that the machine does not execute ends the payload with the fault
`PNP_VM_FAULT_UNSUPPORTED`; the payload never runs on as if the instruction had no effect.

The machine has run on a host and in QEMU, against the test vectors below. The application
under `app/` runs payloads with it: that has run only in emulation, in QEMU on Zephyr's
virtual USB controllers against a disk in RAM. Nothing has run on the device.

## Using it

```c
static struct pnp_vm vm;

void run(uint8_t *image, size_t size)
{
	if (pnp_vm_init(&vm, &port, ctx, image, size) != 0) {
		/* Not an image: no bytes, an odd number of bytes, or too many. */
		return;
	}

	if (!pnp_vm_mode_first(&vm)) {
		/* The payload runs as a keyboard from its start. */
		present_keyboard();
	}

	for (;;) {
		enum pnp_vm_status status = pnp_vm_step(&vm, now_ms());

		if (status == PNP_VM_RESTART && !pnp_vm_mode_first(&vm)) {
			/* The payload is a keyboard again, as before its first step. */
			present_keyboard();
		}

		if (pressed() && pnp_vm_request_handler(&vm)) {
			/* Step again: the handler runs, also after the end of the payload. */
			continue;
		}

		if (status == PNP_VM_DONE) {
			break;
		}

		if (status == PNP_VM_WAITING) {
			wait_until(pnp_vm_deadline(&vm));
		}

		if (status == PNP_VM_BLOCKED) {
			/* The payload waits for an event: sleep until one comes. */
			pnp_vm_event(&vm, next_event());
		}
	}
}
```

`now_ms()` and `wait_until()` stand for the caller's clock, `next_event()` for the events
that it learns of, such as a press of the button, `pressed()` for whether the button was
pressed since the caller last asked, and `present_keyboard()` for the way it presents the
keyboard to the host. One step executes one instruction, or one half of a
keystroke, and returns what the caller does next. A step before a deadline changes nothing,
unless a request for the button handler waits (R40), so the caller may step early when it
has something else to do between two steps. A step after a deadline counts from its own
time: the machine does not catch up. A wait counts from the time given to the step that
starts it, also when a function of the port took time in that step.

A wait for an event has no deadline: a step changes nothing while the machine is blocked
(`PNP_VM_BLOCKED`), unless a request for the button handler waits (R40). The wait ends when
`pnp_vm_event()` delivers an event that `pnp_vm_blocked_on()` names, or when
`pnp_vm_init()` prepares the machine again. Once the button handler has interrupted a wait,
an event of that wait that comes while the handler runs ends it as well, and a stop, a
restart, a fault or the end of the image in the handler drops it (R35, R42). The caller
delivers events from the thread that steps the machine, between two steps or from inside a
function of the port. An event that no wait is waiting for is dropped, also one that a
later wait would take.

A payload that defines a button handler has it run when the caller asks with
`pnp_vm_request_handler()`, from the same thread and in the same places as an event. A
request that returns true is carried out at the start of the first step at which the machine
can enter the handler (R40); the caller steps the machine again, also after `PNP_VM_DONE`.
The handler interrupts the payload and gives control back at its close; the steps of the
handler of a payload that has ended return `PNP_VM_DONE` again when it is over. While the
payload waits for the button, a press is the event that ends the wait, and a request is
dropped (R35, R39 to R42). In the loop above, `wait_until()` and `next_event()` also return
at a press, so that the handler can interrupt a delay or a wait, and a press that ends a
wait does not count for `pressed()`. A caller that keeps the handler of an ended payload
available waits for a press at `PNP_VM_DONE` instead of leaving the loop.

`port` is a `struct pnp_vm_port`: the functions that send a keyboard report, set the LED,
take an exfiltrated value, carry out an attack mode statement, supply or learn the value of
a reserved variable, follow the execution for tests and diagnosis, learn that a wait for an
event began, copy the host's lock state to the saved one, draw a random number, hide or
restore the payload's file, and save or restore the attack mode. Every member may be
`NULL`: its effect then does not happen, with five exceptions that end the payload as
unsupported: a wait for an event without `wait` (R32), a save or a restore of the lock
state without `lock_save` (R36), a read of a random value that `reserved_get` does not
supply without `random` (R28), a hide or a restore of the payload's file without
`payload_file`, and a save or a restore of the attack mode without `mode_slot` (R43).
Without `random` the gap before a key press stays fixed, also while jitter is on (R38).
Keystroke reflection (`$_EXFIL_MODE_ENABLED`) is the caller's as well: a write of the
variable reaches it through `reserved_set`, and capturing the changes that the host makes
to its lock keys is not the machine's work.

The image is used in place and written to: the registers of a payload live in it.

## How an image is read

An image is a run of units of two bytes, with no header. A word is a unit read as a
little-endian number.

- If the first unit is `E8 E8`, the units up to the next `E8 E8` are the register pool:
  register *k* is unit *k*. The first instruction is the unit after the closing bracket, or
  unit 0 when there is no pool. The machine finds the pool once, when it takes the image.
- A unit where an instruction starts is, tested in this order: a delay when its first byte
  is `00`, its second byte the milliseconds; an instruction word when either byte is `E8`
  or above; a keystroke otherwise, its first byte the usage and its second byte the
  modifiers. While the modifier flag is set, a unit `00 nn` with *nn* from `01` to `0F` is
  a keystroke of the modifiers *nn* alone.
- An operand slot is one unit. With a second byte of `42` and a first byte of `67` or above
  it names a constant or a reserved variable by its word; anything else is the index of a
  register, big-endian, and `00 00` is no operand.
- Not every operand is a slot. These are taken as they stand, also where they look like
  one: the key unit of the keystroke with a raw operand (`E9 E8`), of hold and release and
  of the down and up instructions, its first byte the usage and its second byte the
  modifiers (a down or up instruction takes one of the two, or both); the two words of the
  extended delay (`E8 E9`), the high one first, which counts 65,535 ms; jump and call
  targets, block ids and the operator of an assignment. The reference documents none of the
  down and up instructions: that the two which take both, `0D EA` and `0E EA`, move the key
  and the modifiers together is an assumption. The form of the extended delay is read from
  the source of the reference compiler, and no observed image carries it.
- Jump and call targets are words that count units from the start of the image. Register
  indices and block ids are big-endian.
- A value is a 16-bit number without a sign, from 0 to 65,535: arithmetic wraps around,
  and a comparison, a division, a remainder or a shift to the right reads its operands as
  such numbers.

[`vm_decode.c`](vm_decode.c) holds the table of the instruction words and their widths,
[`vm_reserved.c`](vm_reserved.c) the table of the reserved variables: which of them a
payload can write, and the values they start with.

## Rules where the format leaves a choice

Where the format says nothing, or can be read in two ways, the machine follows the rules
below. A test vector whose point is one of them names it in its `ruling` member. A number
that is missing here is not in use.

| # | Point | Rule | Why |
|---|---|---|---|
| R1 | How long the modifier flag (`E6 E9`) lasts | Until an instruction that presses or releases a key, the keyboard reset or a restart. A delay, a computation, a branch or a command between the flag and the unit `00 nn` leaves it set, and so does a save or a restore of the lock state, whether the restore strikes keys or not (R36) | A source may put a wait between the two, and the compiler keeps their order |
| R2 | `00 00` while the flag is set | A wait of zero; the flag stays set | The modifiers of such a unit are `01` to `0F` |
| R3 | A raw key unit with usage 0 (`E9 E8 00 mm`) | A keystroke of the modifiers alone | It is what the unit says |
| R4 | Short waits | No delay has a minimum | The image decides: the reference documents a minimum of 20 ms and does not say what applies it; its compiler accepts 16 ms, and nothing shows that a device lengthens a shorter wait |
| R5 | What an operand slot may hold | One rule for every slot of every instruction: a register, a constant or a reserved variable | A slot has one shape |
| R6 | Jump and call targets, and the close that ends a call | A target may be anywhere. A call takes the unit before its target as its block id, or 0 for a call to unit 0: a close with that id ends the call while it is the innermost one, and any other close is passed over | Nothing in the machine assumes an order. In a compiled image a function's body comes right after the open of its block, whose last unit is the block id |
| R7 | The depth of calls | 64 frames (`CONFIG_PNP_VM_CALL_DEPTH`). A call beyond ends the payload and lets every key and modifier go | A program whose calls are dropped must not go on typing |
| R8 | Division by zero | The quotient is 0 and the remainder is the left value; the payload goes on | Every operation has a result |
| R9 | A shift by 16 or more | 0 | Values are 16 bits wide |
| R10 | An assignment that names what is not there | A slot outside the pool reads 0 and a write to it is dropped; an operator unit that is no operator copies the left value | Existing images carry such assignments |
| R11 | A unit that is no instruction, and a pool bracket among the instructions | Passed over, one unit; there is no second pool | A unit that means nothing must not stop a payload |
| R12 | An image that breaks off | An instruction whose operands run past the end, a pool without its close, a false block or a handler definition without its close, and a jump or call beyond the image end the payload. A call whose target is beyond the image ends the payload as a bad target whatever the depth of calls: R7 does not apply to it. A return without a call is passed over | The format's own way out is the end |
| R13 | An image of odd length | Refused. Units are read from the first byte and never re-aligned | No decoder can find a lost byte. The reference compiler writes a raw operand of two hex digits as one byte: one such operand makes the length odd, and the image is refused; two make it even, and the machine reads the image as it stands |
| R14 | The largest image | 65,535 units. From 26,434 registers on, a pool has registers that no slot can name: their index reads as a constant or a reserved variable | A target is one word, and the unit count itself means the end; a slot is read by its shape |
| R15 | An image of no bytes | Refused | It holds no payload |
| R16 | What a restart keeps | Registers, reserved variables, held keys and the registration of the button handler (R39) stay, and so does a gap that has not passed; control starts over at the first instruction, with the call stack and the modifier flag cleared. The pool is not looked for again. The mode is the caller's: a payload without a leading attack mode statement is a keyboard again after a restart, and the caller presents the keyboard as before the first step (R21) | The image's own code sets its variables again |
| R17 | Keys held when the payload ends | They stay held. Two ends let every key and modifier go instead, with an empty report: a call beyond the last frame (R7) and an instruction that the machine does not execute | The payload asked for them; where the machine stops a payload that could have gone on, no key may stay down |
| R19 | Writes to reserved ids | A write to a constant, to a read-only variable or to an id that names nothing is dropped; an id that names nothing reads 0 | Such an id cannot hold a value |
| R21 | A payload whose first instruction is not an attack mode statement | It runs as a keyboard from its start: `pnp_vm_mode_first()` tells the caller, which presents the keyboard before the first step. A later statement changes the mode | The reference documents that a payload starts as a keyboard when its first command is not an attack mode statement; a comment leaves nothing in an image |
| R22 | A keystroke unit with a modifier byte of `E8` or above | There is none: such a unit is an instruction word | The classification of a unit comes first |
| R23 | Where the map of the random keys is, and how a key comes from it | The last 36 registers of the pool: with *n* registers, slot *s* is register *n* - 35 + *s*. Slots 0 to 25 hold the keys of a to z, slots 26 to 35 those of 1 to 9 and 0, each a usage with its modifiers in the high byte. The word `EE EE` that a compiler writes before them is not looked for. A drawn key (R37) is the word of its slot with Shift (`02` in the modifier byte) as stored, or cleared; the machine never sets a bit. A read of a key from a pool of fewer than 36 registers is not executed, as in R28, and asks for no draw. An assignment from a key stores the finished word, so later strokes of that register type the same key | An existing image has that word elsewhere in its pool |
| R24 | A keystroke while six keys are held | Its modifiers are sent, its key is not. When they are not held yet, its press still sends two reports (R31), and the two are the same | A report holds six keys; a seventh held key is dropped in the same way |
| R25 | How a false block and a handler's body find their close | By walking forward one instruction at a time | The two bytes of a close may also stand in an operand |
| R26 | The gap before a key goes down | Every instruction that lets keys go starts a gap of `CONFIG_PNP_VM_KEY_GAP_MS`, or of a random time while jitter is on and the port has `random` (R38), also when it lets nothing go: the release of a keystroke, a release, an up instruction and the keyboard reset. The gap counts from the time given to the step that lets go, also when a report of that step took time. An instruction that presses (a keystroke, a hold, a down instruction) waits for the end of the gap before it does anything else, also when what it presses is down already, and reads its operand after the gap. One whose operands run past the end of the image does not wait: the payload ends at once (R12). The strokes of a restore of the lock state (R36) are keystrokes here: each press waits for the gap and each release starts one, but the restore reads its variables in its first step, before it waits | Where the caller's report function takes no time, a host sees each released key up for at least the gap |
| R27 | Keystrokes that wait behind others | There is no queue: a report is sent when its instruction runs, so the keyboard reset has nothing to flush | The machine does not run ahead of the keyboard |
| R28 | A random value that nobody supplies | A value that `reserved_get` supplies is used as it is; otherwise the port's `random` draws it (R37). With neither, the instruction is not executed: the payload ends as unsupported, and every key and modifier is let go | A draw that reads 0 would type the wrong key or wait the wrong time, and nothing would show it. The application of the product is to supply every draw; the rule covers a caller that does not |
| R29 | An attack mode statement that no compiler writes | A unit that is no part of it is passed over; a second id or string of one kind replaces the first; a string is cut at 32 characters: the characters beyond the cut are not read, so a random value among them does not end the payload, and the string still ends at its closing word | The statement must still frame |
| R30 | A payload that never ends | The machine has no step limit; the caller stops it | A loop is a payload like any other |
| R31 | The order of the keys and the modifiers | A report holds the held keys in the order in which they went down, without an empty place between two of them, then the key of the keystroke in progress. An instruction that presses a key together with modifiers that are not held yet sends two reports: the modifiers, then the key as well. The release of such a keystroke sends two: without the key, then without the modifiers that its press added, while those that were held before stay down. A release or an up instruction that names a key and modifiers sends two in the same way: without the key, then without the modifiers. A keystroke whose modifiers are all held already, or that has none, and a keystroke of modifiers alone send one report each way. Both reports of a pair come from one step | A host gives the order of the keys no meaning; with a fixed one a report can be compared as a whole. The reference documents an uppercase letter as four steps: the shift, the letter, the letter's release and the shift's release |
| R32 | A wait for an event | The machine is blocked until the caller delivers an event that ends the wait (R33). Only an event delivered after the wait began counts: none is kept for a later wait, and a wait has no time-out. A wait presses nothing: it does not wait for the gap, and it leaves the gap, the hold table and the modifier flag as they are. Without the `wait` function of the port the payload ends as unsupported, and every key and modifier is let go | The machine reads no clock and no device, so the caller delivers the events, and a caller that delivers none must not get a payload that waits for ever |
| R33 | Which events end which wait | `EA EA`: a press of the button. `EE EA`: a command of the host to the drive. `EF EA`: the drive becoming inactive. `01 EA`, `02 EA`, `03 EA`: Caps Lock going on, going off, either; `04 EA` to `06 EA` the same for Num Lock, `07 EA` to `09 EA` for Scroll Lock. On and off are changes: a lock key that is on already does not end a wait for on | The events are what the caller delivers; the machine does not read the lock variables for a wait |
| R34 | A wait for an inactive drive while the drive is inactive | Over at once when the storage flag (`$_STORAGE_ACTIVE`) reads 0: `wait` is not called. The flag is read as a payload reads it, the caller's value first | The event tells of a change from active to inactive, which an inactive drive does not make |
| R35 | A wait and the button handler | A request while the machine waits for the button is dropped. During any other wait the handler is entered at the next step, out of the wait as out of a delay, and the wait is kept: an event of it that comes while the handler runs ends it, also when the same event ends a wait of the handler itself. After the handler's close the payload goes on after the wait when such an event came, and is blocked in the wait again otherwise: that step returns `PNP_VM_BLOCKED`, and `wait` is not called again. A stop or a restart in the handler drops the kept wait | The wait owns the button, and the wait instruction began once, so the port hears of it once |
| R36 | Saving and restoring the host's lock state (`EA EB`; `EB EB` and three units) | The lock variables, `$_CAPSLOCK_ON` to `$_SCROLLLOCK_ON` and their saved copies `$_SAVED_CAPSLOCK_ON` to `$_SAVED_SCROLLLOCK_ON`, stay read-only: the caller supplies them through `reserved_get`, and the machine never changes them. The save calls `lock_save`. The restore does not look at its three units. In its first step, before it waits for the gap, it reads the six variables once each, as a payload reads them, the caller's value first, and none of them later; a lock differs when one of its two values is 0 and the other is not. It strikes the key of each lock that differs, in the order Caps Lock (usage `39`), Num Lock (`53`), Scroll Lock (`47`), as a keystroke with no modifier of its own on top of the hold table (R24, R31): each press waits for the gap, and each release starts one (R26). It is over after the release of its last stroke, or in its one step when no lock differs; a request for the button handler waits until then (R40). It leaves the modifier flag as it is (R1), and it neither waits for the host to report the change nor checks it: a payload that wants to know reads the variables afterwards. Without `lock_save` both statements end the payload as unsupported, and every key and modifier is let go | The machine reads no device, so the lock state is the caller's, and what follows a restore must not depend on it |
| R37 | Random values: `$_RANDOM_INT` (`42A8`) and `42F3` to `42FF` | Each read that `reserved_get` does not supply is one call of `random`, a new draw: the machine asks for a bound and turns the number *d* below it into the value. A number from `random` must be below the bound: the machine takes any other number modulo the bound, so that it reads nothing outside the map of the random keys and its own tables. `$_RANDOM_INT`: the bound is *hi* - *lo* + 1 and the value *lo* + *d*, where *lo* and *hi* are the smaller and the larger of the values that the machine keeps of `$_RANDOM_MIN` and `$_RANDOM_MAX` at the read, 0 and 9 at the start: the bounds may come in either order. `42F3`, 16 bits: 65,536, *d*. `42F4` and `42F5`, a lower-case and an upper-case letter: 26, `a` + *d* and `A` + *d*. `42F6`, a letter: 52, the lower-case letters, then the upper-case ones. `42F7`, a digit: 10, `0` + *d*. `42F8`, a special character: 10, character *d* of `!@#$%^&*()`. `42F9`, any of them: 72, the letters as for `42F6`, then the digits, then the special characters. The keys come from the map (R23): `42FA` and `42FB`, a lower-case and an upper-case letter: 26, slot *d* with Shift cleared and as stored. `42FC` and `42FD`, a digit and a special character: 10, slot 26 + *d* with Shift cleared and as stored. `42FE`, any key: 72, slot *d* mod 36, with Shift cleared for *d* below 36 and as stored above. `42FF`, a letter key: 52, slot *d* mod 26, with Shift cleared for *d* below 26 and as stored above. The seed, `$_RANDOM_SEED` (`42F2`), is a value that the machine keeps: reading it is no draw | The caller holds the generator and the machine holds the map and the variables, so the caller draws a number below a bound and the machine turns it into the value |
| R38 | Jitter (`$_JITTER_ENABLED`, `$_JITTER_MAX`) | Wherever a gap starts (R26), at the release of each stroke of a restore of the lock state as well (R36): while the value that the machine keeps of `$_JITTER_ENABLED` is not 0 and the port has `random`, the gap is one draw from 0 to the value that the machine keeps of `$_JITTER_MAX` milliseconds, both included, made in the step that lets go, also when no press follows; otherwise it is `CONFIG_PNP_VM_KEY_GAP_MS`. A gap of 0 lets the next press come in the next step, at the same time. The key-down time does not vary. The machine does not ask `reserved_get` for either variable | A gap is armed in the step that lets go, so its length is drawn there, once, and a step inside the gap changes nothing |
| R39 | The request for the button handler (`pnp_vm_request_handler()`) | A definition that executes registers its handler: the first unit of its body and its id. A later one replaces it, a restart keeps it, and `pnp_vm_init()` forgets it. The machine looks at the registration, not at `$_BUTTON_USER_DEFINED`, which a payload can write. A request is dropped, and changes nothing, when the machine holds no payload, no definition has executed, the handler runs or a request already waits for its entry, the payload ended with a fault, or the machine waits for the button. Requests are not queued: one request that is taken, one run | A wait for the button owns the button, and after a restart the image's own code defines its handler again |
| R40 | Where the handler is entered, and what is saved | At the start of the first step at which the machine is ready for its next instruction (also one that waits for the gap, and when no instruction is left), in a delay, blocked in a wait that the button does not end (R35), or ended without a fault. While a keystroke is down the step lets the key go, and the next step enters. A restore of the lock state (R36) is one instruction: from the step that reads its variables to the release of its last stroke a request waits, also while the restore waits for the gap, and the first step after that release enters. The entry saves the next instruction, the modifier flag, the depth of the call stack and the id of the handler, with the time left of a delay or the events of a wait. A delay whose deadline has come is over. The entry clears the modifier flag, and the same step executes the handler's first instruction. The gap, the hold table and every variable stay as the payload left them | So the handler never starts between the two halves of a keystroke or between the strokes of a restore, and a delay that is over leaves nothing to resume |
| R41 | Inside the handler | The handler uses the call stack above the depth saved at its entry: a return or a close of a function that would end a call below that depth is passed over, and a call beyond the last frame ends the payload (R7), the frames of the payload counted. The close of the handler with the saved id ends it wherever it is executed while the handler runs, inside a function that it called as well: the call stack falls back to the saved depth, the saved instruction and flag come back, and the payload goes on where it was: ready (`PNP_VM_RUNNING`), in the rest of its delay, which is not traced again (`PNP_VM_WAITING`), after or in its wait (R35), or ended again (`PNP_VM_DONE`). A close with another id, and a handler close while no handler runs, is passed over. A definition inside the handler registers a handler for the next request and does not end the one that runs. A request is dropped while the handler runs | The payload goes on where the handler interrupted it, so its calls must survive whatever the handler executes |
| R42 | Other ways out of the handler, and the handler of a payload that has ended | A stop or the end of the image inside the handler ends the payload without a fault, a fault ends it with the fault, and a restart starts it over (R16). Each drops what the handler interrupted and keeps the registration, so a later request runs the handler again after a stop or the end of the image. While the handler of a payload that has ended runs, its steps return what the steps of a running payload return, and `pnp_vm_fault()` stays `PNP_VM_FAULT_NONE`; the step that ends it returns `PNP_VM_DONE` | Inside the handler every instruction does what it does anywhere else, and only the handler's close gives control back |
| R43 | Hiding and restoring the payload's file (`F8 E9`, `F9 E9`), saving and restoring the attack mode (`EA E9`, `EB E9`) | Each statement is one call of the port with the statement's value, `payload_file` for the file and `mode_slot` for the attack mode, and the payload goes on. The machine keeps no state for them: a second hide calls again, and so does a restore without a save. Neither a save nor a restore of the attack mode is an attack mode statement: a restore makes no `attackmode` call, and `pnp_vm_mode_first()` returns false for an image that starts with either (R21). A statement presses nothing: it neither waits for the gap nor starts one, and it leaves the hold table and the modifier flag as they are (R1, R26). It does the same in the button handler, also in the handler of a payload that has ended. Without the function that serves it, a statement ends the payload as unsupported, and every key and modifier is let go: one function does not stand for the other | What the file and the slot are belongs to the device, and a payload that asks for them on a caller without them must not run on as if they had happened |

## Testing

The test vectors are in JSON files under [`tests/vectors/vm`](../../tests/vectors/vm), many
to a file. A vector, a case of its file, is an image with what the machine must do with it.
The module text of [`scripts/vm_vectors.py`](../../scripts/vm_vectors.py) describes the
format. There is one file per group of instructions, and `compiled.json`: images that
compilers produced from short sources, each image once, with the results of the byte-code
model of PlugnPwn Studio.

One comparison in C, [`tests/lib/vm/src/vm_check.c`](../../tests/lib/vm/src/vm_check.c),
runs a case with a virtual clock and compares what the case states: the keyboard reports
with their times, the calls to the caller and the state at the end. The same file checks
the interface directly, without a vector. Two programs use it:

```sh
python3 scripts/vm_vectors.py run --sanitize
west twister -T tests/lib/vm --integration
```

The first builds the machine with the C compiler of the host, without Zephyr, and runs
every case with the address and undefined-behaviour sanitisers. It stops a run that has not
ended after 300 seconds, or after the seconds that `--timeout` gives. The host program also
steps the largest image, for which the QEMU machine has no room (R14). The second builds the
same cases into a ztest suite and runs it in QEMU. It builds the suite twice more, once with
another call depth and other key times and once with the most call frames that the option
allows: there only the checks of the interface run, since a vector may depend on the
defaults.

With `--build-dir <directory>` the host program stays in that directory; `vm_host trace`
then prints, step by step, what the machine does with an image
([`tests/host/vm/trace.c`](../../tests/host/vm/trace.c) describes its input).
