<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Start records

Prints at every start what the chip records about the reset that led to it, and the cause
of the start that the product's supervisor library derives from those records. The image
uses the library with the options that the application sets, so the cause it prints is the
one the application starts from. A build can also make the image start again by itself, a few
seconds after its first lines, in one of four ways: a fatal error, after which the library
restarts the chip once the button is released, a hang that the watchdog ends, a reboot of the
core, or the library's restart, which waits for the button's release as well.
What the chip records after each of them is still to be read at the bench, and this image is
for that reading.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/start_cause bringup/start_cause
west build -b rpi_pico2/rp2350a/m33_0 -d build/start_cause_pico2 bringup/start_cause
```

The image to program is `zephyr/zephyr.uf2` in the build directory. Its options, given after
`--` as `-D<option>=<value>`:

| Option | Default | Effect |
|---|---|---|
| `CONFIG_BRINGUP_START_CAUSE_ACTION_NONE`, `_PANIC`, `_HANG`, `_REBOOT`, `_RESTART` | `_NONE` | The start that the image makes by itself, one of five (see "The actions"). `_NONE` makes none |
| `CONFIG_BRINGUP_START_CAUSE_DELAY_MS` | `5000` | The time from line 3 to the action, in ms, 1000 to 60000 |
| `CONFIG_BRINGUP_START_CAUSE_AFTER_OTHER` | `n` | With `y` an action's first run also follows a start that reads as `other` or `debug` (see "The first run") |

To build the panic for PlugnPwn:

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/start_cause_panic bringup/start_cause -- -DCONFIG_BRINGUP_START_CAUSE_ACTION_PANIC=y
```

A `-D` option stays in the cache of its build directory until a pristine build, so each
action gets a directory of its own. `west twister -T bringup/start_cause --integration`
builds the default and the four actions for both boards. Nothing runs there: the records,
the boot ROM and the watchdog are the chip's, and no emulated board has them.

Whether a start acts needs none of them. That decision, which line 3 prints, is in a header
of its own, `src/decision.h`, and the test suite under `tests/bringup/start_cause` checks
its table and the record's layout in emulation, on `qemu_cortex_m3`
(`west twister -T tests/bringup/start_cause --integration`). Everything else of the image
needs the chip and is built only.

## The lines

Every line has the form of the other images (`start_cause: key=value ...`, registers as
`0x%08x`), with one exception: the lines of a fatal error, after the `panic` action, are the
kernel's own and do not carry the image's name. The image guards its stacks as the
application does: an overflow of a stack faults at once, through the core's stack limit
registers, and is then a fatal error like the panic, with the kernel's own lines for it. A
lock around every line keeps the lines of the image's two threads whole.

Line 1, once per start. It starts with a newline: a reset can cut the line that was being
sent, and this one must not continue it.

```text
start_cause: build=<version> cause=<name> chip_reset=0x<hex> reason=0x<hex> boot_type=<n> scratch0=0x<hex> scratch1=0x<hex> wdt_ctrl=0x<hex> action=<name> uptime_us=<n>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `cause` | The start's cause as the library gives it: `other`, `update`, `restart`, `debug`, `watchdog`, `power` or `fault` |
| `chip_reset` | The power manager's record of the last chip reset (`CHIP_RESET`), as the library took it |
| `reason` | The watchdog's `REASON` register, as the library took it: not zero when the watchdog reset the chip |
| `boot_type` | The boot ROM's type of the last boot, in decimal: 0 for a normal boot, 4 after a copy to the boot loader's drive; a negative value is an error of the boot ROM's call |
| `scratch0`, `scratch1` | The watchdog's `SCRATCH0` and `SCRATCH1`, as the library found them before it wrote its own values: the marker of a restart, and the marker that the firmware ran since the last chip reset |
| `wdt_ctrl` | The watchdog's `CTRL` register, read before any driver starts: whether the watchdog ran through the reset |
| `action` | This build's action: `none`, `panic`, `hang`, `reboot` or `restart` |
| `uptime_us` | The system timer, in microseconds, when the line is printed |

When the library has no records, `records=n/a` takes the place of `chip_reset` to
`scratch1`.

Line 2, once per start:

```text
start_cause: scratch2=0x<hex> scratch3=0x<hex> scratch4=0x<hex> scratch5=0x<hex> scratch6=0x<hex> scratch7=0x<hex> record=0x<hex>
```

`scratch2` to `scratch7` are the watchdog's scratch registers of these numbers, which the
library does not keep, read before any driver starts. After the library's restart they are
expected to read zero: the boot ROM's reboot writes its two parameters, zero for that
restart, to the first two of them, and the watchdog's driver cleared the last four when it
set the watchdog up in the start before.

`record` is the image's own record in the power manager's `SCRATCH4`, as found: `0xb34c` in
the upper 16 bits, the action's code in bits 15 to 8 (1 `panic`, 2 `hang`, 3 `reboot`,
4 `restart`) and the count of its runs in bits 7 to 0. A value with another upper half, or
with another action's code, is no record of this build's action and counts zero.

Line 3, once per start, says what the start will do. The first row that matches decides:

| Condition | Line 3 |
|---|---|
| The build's action is `none` | `act=none why=not_configured` |
| The record counts zero, and the cause is `power` or `update`, or with the option `other` or `debug` | `act=<name> in_ms=<n> count=1` |
| The record counts zero, another cause | `act=none why=cause` |
| The action is `panic`, the record counts one, and the cause is `fault` | `act=panic in_ms=<n> count=2` |
| The action is `panic`, the record counts one, another cause | `act=none why=cause` |
| Anything else | `act=none why=record` |

No other start acts. The record is written before the action, so a record that survives the
reset limits the runs by itself, and a lost one leaves the cause as the limit.

Then, once a second, from a thread of the image that starts after line 3:

```text
start_cause: alive=<n> button=<pressed|released|n/a>
```

`alive` counts from 1, a second after line 3. `button` is the chosen button's level as its
events last gave it: `n/a` until its first event. A start that does not act keeps printing
these lines.

At the action, after the record was written: `act=<name> now`. For `panic`, `hang` and
`reboot` it is the image's last line: the main thread keeps the lock from then on. If an
action returns, `act=<name> returned=<n>` follows.

## The actions

| Action | What the image does | What is expected next |
|---|---|---|
| `panic` | A kernel panic in the main thread | The kernel's lines of a fatal error. The library's handler first takes a device off the USB bus, which changes nothing in this image, since it never joins the bus; it then reads the button's line every 5 ms and restarts the chip through the boot ROM once the line has read released across the library's settle time, 50 ms with its defaults. A button held at the panic holds the restart back for as long as it is held, with no `alive` line meanwhile. Then a start with `cause=fault` and a record that counts one. That start panics again after the delay; this time the handler halts, because the start followed a fault, and no line comes for the rest of the watchdog's time-out. A button held in that halt holds the watchdog's reset back in the same way. Then a start with `cause=watchdog`, which does not act |
| `hang` | Locks interrupts and loops for ever | No line until the watchdog's time-out; then a start with `cause=watchdog` |
| `reboot` | Zephyr's cold reboot | A reset of the core alone, whatever the type asked for. The library's table is expected to read that start as `other`; what `reason` and `chip_reset` hold is what the run is for. The watchdog keeps running through that reset, so `wdt_ctrl` is expected to show it enabled |
| `restart` | The library's restart, which waits for the button's release | While the button is held: `alive` lines with `button=pressed`, and no restart. After the release: a start with `cause=restart` |

With the library's defaults, which the image keeps, the watchdog's time-out is 8 s and the
library feeds it every 2 s, so a halt or a hang ends 6 to 8 s after it began. A button held
in the halt after a fault moves that end to 8 s after the button was last read held. A line
that differs from this table is a result to write down, not a failure of the board.

For the `restart` action, press the button after line 3 and before the delay runs out, hold
it through some `alive` lines, then release it. For the `panic` action, hold it across the
panic, and again across the halt in the start that follows, then release it. A button held
at any other reset, such as the watchdog's after a hang, starts the USB boot loader instead
of the image, so press it only there.

## The first run

An action runs once after a power-on or an update, and the panic a second time in the start
that follows it. There are two ways to a first run:

- Start the chip in its USB boot mode and copy `zephyr.uf2` to the boot loader's USB drive,
  by hand or with the board's UF2 runner: `west flash` on PlugnPwn, `west flash -r uf2` on
  the Raspberry Pi Pico 2, whose default runner uses a debug probe. The start that follows
  reads as `update` and acts, unless line 2 shows a record of this action from an earlier
  run; unplugging clears it.
- Unplug the board and plug it in again. That start reads as `power` and acts again.

A start after a debug probe's reset is neither. The image then acts only in a build with
`CONFIG_BRINGUP_START_CAUSE_AFTER_OTHER=y`, which lets a first run also follow a start that
reads as `other` or `debug`. A power-on clears the watchdog's reason and its scratch
registers, so the library can read it only as `power`, `debug` or `other`: on a board whose
power-on it does not read as `power`, the actions run only with this option.

With the option, the starts that follow a panic, a hang and a restart still read as `fault`,
`watchdog` and `restart`, so their cause keeps those actions from running again. The start
after a reboot can read as `other` or `debug`, and there the record alone keeps the reboot
to one run. Should `record` read without `0xb34c` in its upper half after that reboot all
the same, a `reboot` build with the option resets the core at every start, until another
build is copied to the board.

## What the image changes

The library arms the watchdog at every start, through its driver, whose set-up also clears
the watchdog's `SCRATCH4` to `SCRATCH7`, and writes the watchdog's `SCRATCH0` and `SCRATCH1`.
The image writes its record to the power manager's `SCRATCH4` before an action, and the
action resets the chip, or the core alone for `reboot`. The image writes no flash. The
default build, `none`, writes no register of its own.

The record clears with what resets the power manager: a power-on, a brown-out, the RUN pin,
a reset request from the Arm debugger, a rescue reset, and a watchdog time-out configured to
reset the power manager. The image's own resets leave it: the boot ROM's reboot and the
watchdog's reset, as Zephyr's driver sets it up, reset the stages of the power-on state
machine and not the power manager, and Zephyr's reboot resets the core alone. That the
register keeps its value through them is still to be shown on a board: line 2 shows it at
every start.

On the Raspberry Pi Pico 2 the image's overlay describes the board's BOOTSEL button and
chooses it as the device's button, as PlugnPwn's devicetree does: the board's own files do
not describe it.

## What to look at

- `cause` of each start, against what made the start: power-on, a copy to the boot loader's
  drive, a probe's reset, or the image's action. `chip_reset`, `reason`, `boot_type`,
  `scratch0` and `scratch1` are the records behind it.
- `record` on line 2 in the start after each action: the value written before the action,
  if the register kept it through that reset.
- After `reboot`: `wdt_ctrl` with the watchdog enabled, and what `reason` and `chip_reset`
  hold.
- After `restart` and `panic`: `scratch2` to `scratch7` at zero.
- For `restart`: `button=pressed` in the `alive` lines while the button is held, and no
  restart until its release.
- For `panic` with the button held: no restart and no line until its release, then a start
  with `cause=fault`; with the button held in that start's halt, no reset by the watchdog
  until 8 s after its release.
