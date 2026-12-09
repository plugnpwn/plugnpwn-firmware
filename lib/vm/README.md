<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# The PnP Script virtual machine

A library that runs one PnP Script image, the content of an `inject.bin` file. It is plain
C: it includes no Zephyr header, allocates nothing and keeps no global state. It never
waits and never reads a clock. The caller owns the image and the machine's state, gives the
time to every step and carries out what the payload does through a table of functions. The
interface is [`include/plugnpwn/vm.h`](../../include/plugnpwn/vm.h); `CONFIG_PNP_VM` builds
the library.

## State

The machine checks an image and frames every instruction of the format. It executes no
instruction yet.

An instruction that the machine does not execute ends the payload with the fault
`PNP_VM_FAULT_UNSUPPORTED`; the payload never runs on as if the instruction had no effect.
Not built yet: the execution of the button handler, the draw of random values, and the
instructions that need the device: the waits, the commands for the lock-key state, hiding
and restoring the payload, saving and restoring the attack mode.

The machine has run on a host and in QEMU, against the test vectors below. It has not run
on the device, and the application under `app/` does not use it yet.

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

		if (status == PNP_VM_DONE) {
			break;
		}

		if (status == PNP_VM_WAITING) {
			wait_until(pnp_vm_deadline(&vm));
		}
	}
}
```

`now_ms()` and `wait_until()` stand for the caller's clock, and `present_keyboard()` for
the way it presents the keyboard to the host. One step executes one instruction, or one
half of a keystroke, and returns what the caller does next. A step before a deadline
changes nothing, so the caller may step early when it has something else to do between two
steps. A step after a deadline counts from its own time: the machine does not catch up.

`port` is a `struct pnp_vm_port`: the functions that send a keyboard report, set the LED,
take an exfiltrated value, carry out an attack mode statement, supply or learn the value of
a reserved variable, and follow the execution for tests and diagnosis. Every member may be
`NULL`: its effect then does not happen. Keystroke reflection (`$_EXFIL_MODE_ENABLED`) is
the caller's as well: a write of the variable reaches it through `reserved_set`, and
capturing the changes that the host makes to its lock keys is not the machine's work.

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
  targets, block ids and the operator of an assignment.
- Jump and call targets are words that count units from the start of the image. Register
  indices and block ids are big-endian.
- A value is a 16-bit number without a sign, from 0 to 65,535.

[`vm_decode.c`](vm_decode.c) holds the table of the instruction words and their widths,
[`vm_reserved.c`](vm_reserved.c) the table of the reserved variables: which of them a
payload can write, and the values they start with.

## Rules where the format leaves a choice

Where the format says nothing, or can be read in two ways, the machine follows the rules
below. A test vector whose point is one of them names it in its `ruling` member. A number
that is missing here belongs to a part of the machine that is not built yet.

| # | Point | Rule | Why |
|---|---|---|---|
| R11 | A unit that is no instruction, and a pool bracket among the instructions | Passed over, one unit; there is no second pool | A unit that means nothing must not stop a payload |
| R12 | An image that breaks off | An instruction whose operands run past the end and a pool without its close end the payload | The format's own way out is the end |
| R13 | An image of odd length | Refused. Units are read from the first byte and never re-aligned | No decoder can find a lost byte |
| R14 | The largest image | 65,535 units. From 26,434 registers on, a pool has registers that no slot can name: their index reads as a constant or a reserved variable | A target is one word, and the unit count itself means the end; a slot is read by its shape |
| R15 | An image of no bytes | Refused | It holds no payload |
| R22 | A keystroke unit with a modifier byte of `E8` or above | There is none: such a unit is an instruction word | The classification of a unit comes first |
| R29 | An attack mode statement that no compiler writes | A unit that is no part of it is passed over | The statement must still frame |

## Testing

The test vectors are in JSON files under [`tests/vectors/vm`](../../tests/vectors/vm), many
to a file. A vector, a case of its file, is an image with what the machine must do with it.
The module text of [`scripts/vm_vectors.py`](../../scripts/vm_vectors.py) describes the
format. There is one file per group of instructions.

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
ended after 300 seconds, or after the seconds that `--timeout` gives. The second builds the
same cases into a ztest suite and runs it in QEMU. It builds the suite twice more, once with
another call depth and other key times and once with the most call frames that the option
allows: there only the checks of the interface run, since a vector may depend on the
defaults.

With `--build-dir <directory>` the host program stays in that directory; `vm_host trace`
then prints, step by step, what the machine does with an image
([`tests/host/vm/trace.c`](../../tests/host/vm/trace.c) describes its input).
