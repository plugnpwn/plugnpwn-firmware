<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Button press test

A bring-up image for the press test of the button. The button pulls the chip-select line of
the flash to ground, and the chip runs from that flash: a press loads the line while the chip
fetches code and constants from it, and a fetch that a press disturbed would show as wrong
data or as a fault. Once two checks of the start have passed (the button's device is ready,
and a table of constants lies in flash), the image counts the events that the button's driver
reports, as presses and releases or as lost when the image's queue has no room for them, while
a thread keeps reading the table and checks its CRC. While the image can drive the LED, the LED
then follows the presses and releases that the image counts, on a board with a two-colour LED
until a failure turns it red; on a board with one LED the console alone shows a failure.

## What the image does

- The button's driver reports each change of its debounced level, a press or a release, as an
  input event, from its poll on the system work queue. The image takes the events as the
  application does: a callback of the input subsystem on the button that the devicetree
  chooses as `plugnpwn,button`, which runs inside the driver's poll. The callback queues the
  event with its uptime, without waiting, in a queue of 32 events; an event that finds the
  queue full is counted as lost instead.
- After its first line, the main thread checks that the button's device is ready, and then
  that the table lies in the flash's address range, and it stops at the first check that
  fails: a button that is not ready reports no event, and a table that is not read from the
  flash tests nothing. It then prints the check's result line, applies the LED's rule with the
  test failed (see "The LED"), and starts neither the reader nor the count of presses.
- When both checks pass, the main thread starts the reader and takes the events from the
  queue: for each one it counts a press or a release and prints a line. Once in each report
  period it prints a line of counts. Each time it reads the counts of failed passes and of
  lost events, and applies the LED's rule.
- The reader, a thread at the lowest application priority, reads the table without a pause.
  The table, 64 KiB, is four times the size of the flash cache, so that every pass refills the
  cache from the flash. The reader compares the CRC-32 of each pass with that of the first
  pass, which the main thread makes before its first line.

The image has no watchdog and no supervisor: a fault stops it where it happened, with the
kernel's own lines on the console. The stack guard is on, so that an overflow of a stack faults
at once instead of passing as a failed CRC.

## The LED

The image drives the LED through its PWM channels, at full duty or off. If the LED cannot be
driven, because a PWM device is not ready or a write fails, the image prints
`button: led_error=<errno>` once, after its first line, and from then on leaves the LED alone;
the lines go on. Otherwise it sets the LED at the start, after a failed check of the start,
with every event that it takes and at every counts line, by one rule of three facts: whether
the board has two colours, whether the test has failed, and whether the button is pressed.

| Board | Until a failure | After a failed pass or a lost event |
|---|---|---|
| `plugnpwn/rp2350a/m33_0` | green while the button is pressed, else off | red, until the next start: the LED no longer follows the button |
| `rpi_pico2/rp2350a/m33_0` | the board's one LED while the button is pressed, else off | no change: the LED follows the button, and the console alone shows the failure |

Whether the button is pressed is what the last press or release that the main thread took
says, and released before the first: a press that the driver missed leaves the LED as it was,
and on the Pico 2 a lost event can leave the LED out of step with the button until the main
thread takes its next event.

A failure is a pass over the table whose CRC differed from the first, an event that was lost,
or a failed check of the start. The main thread reads the counts of failed passes and of lost
events with every event that it takes and at every counts line, so on PlugnPwn the LED turns
red once the main thread sees the first failed pass or lost event, at its next event or counts
line, up to one report period later, and stays red. After a failed check of the start the main
thread takes no event, so the LED does not follow the button on either board: it is red on
PlugnPwn and off on the Pico 2, until the next start. The image switches off what the rule does
not light before it lights what it does: the two halves of the LED are never lit together.

## Options

Given after `--` as `-D<option>=<value>`:

| Option | Default | Effect |
|---|---|---|
| `CONFIG_BRINGUP_BUTTON_TARGET` | `1000` | The count of presses at which the result line comes, 1 to 1000000 |
| `CONFIG_BRINGUP_BUTTON_REPORT_SEC` | `10` | The period of the counts line, in seconds, 1 to 3600 |

For example, a short test of 20 presses, with a counts line every 2 seconds:

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/button_short bringup/button -- \
  -DCONFIG_BRINGUP_BUTTON_TARGET=20 -DCONFIG_BRINGUP_BUTTON_REPORT_SEC=2
```

A `-D` option stays in the cache of its build directory until a pristine build, so a variant
gets a directory of its own: a plain build in `build/button` keeps the defaults.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/button bringup/button
west build -b rpi_pico2/rp2350a/m33_0 -d build/button_pico2 bringup/button
```

The image to program is `zephyr/zephyr.uf2` in the build directory.
[The board's page](../../boards/plugnpwn/plugnpwn/README.md) says how to
program the PlugnPwn board.

`west twister -T bringup/button --integration` builds the image for both boards. Nothing runs
there: the button shares its line with the flash's chip select, and no emulated board has such
a button. Two rules of the image need no chip: which counts make the test a failure, and what
the LED shows. They are in a header of their own, `src/verdict.h`, and the test suite under
`tests/bringup/button` checks them in emulation, on `qemu_cortex_m3`
(`west twister -T tests/bringup/button --integration`). Everything else of the image needs the
chip, and twister only builds it.

## The lines

The console is UART0 at 115200 baud, as the board sets it. Every line of the image has
`key=value` fields after its prefix. Once per start, after a leading newline, so that a line
that a reset cut short does not run into it:

```text
button: build=<version> node=<name> chip_reset=0x<hex> table=<bytes> crc=0x<hex> target=<n>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `node` | The devicetree node of the chosen button: `bootsel-button` on both boards |
| `chip_reset` | The power manager's reset register, read once at the start and printed raw, as `boot_marker` prints it |
| `table` | The size of the table in bytes |
| `crc` | The CRC-32 of the first pass over the table, which every later pass must give. The table is constant, so every start of one build prints the same value; a start that prints another value read the table wrong in its first pass |
| `target` | The count of presses at which the result line comes |

Once at most, after the line above, for an LED that cannot be driven (see "The LED"):

```text
button: led_error=<errno>
```

`<errno>` is a negative error number: that of `ENODEV` when a PWM device is not ready, else the
one that the failed write returned.

Once, for a check of the start that failed, in place of the test:

```text
button: result=fail why=button_not_ready
button: result=fail why=table_not_in_flash
```

`button_not_ready`: the button's device did not become ready, so its driver reports no event.
`table_not_in_flash`: the table does not lie in the flash's address range, so a pass over it
would not read the flash. The image then starts neither the reader nor the count of presses,
and prints no other line but, at most, the LED's.

While the test runs, for each event that the main thread takes:

```text
button: event=press n=<presses> uptime_ms=<ms>
button: event=release n=<releases> uptime_ms=<ms> held_ms=<ms>
```

`n` counts the presses in a press line and the releases in a release line. `uptime_ms` is the
uptime at which the driver reported the event, and `held_ms` the time from the last press that
the main thread took to this release, or the release's uptime when it took no press before it.

While the test runs, once in each report period, counted from the start of the test:

```text
button: presses=<n> releases=<n> passes=<n> crc_bad=<n> lost=<n> uptime_s=<s>
```

| Field | Content |
|---|---|
| `presses`, `releases` | The events of each kind that the main thread has taken |
| `passes` | The reader's passes over the table; the first pass, the main thread's, is not counted |
| `crc_bad` | The passes whose CRC differed from the first |
| `lost` | The events that found the queue full |
| `uptime_s` | The uptime in seconds |

For each of the first eight passes whose CRC differed from the first, one line: `k` is the
pass's number among the failed passes, 1 to 8, `n` the number of the pass, and `crc` the CRC
that it gave:

```text
button: crc_error=<k> pass=<n> crc=0x<hex>
```

Once, when the count of presses reaches the target: the first line when by then no pass has
read back wrong and no event was lost, else the second:

```text
button: result=pass presses=<n> passes=<n>
button: result=fail presses=<n> passes=<n> crc_bad=<n> lost=<n>
```

The image goes on after the result line, with the same counts.

## The press test

1. Plug the board in with the button released. A press held at a reset starts the USB boot
   loader instead of the firmware, so the button must not be held while the board is plugged
   in.
2. Wait for the start line, and check that no result line of a failed check follows it.
3. Press and release the button at your own pace, and count the presses yourself. The LED
   follows the button, on PlugnPwn until a failure turns it red, unless a `led_error` line
   said that the image cannot drive it.
4. Compare your count with `presses=`. The driver reports only a change of its debounced
   level, so its events alternate, a press and then a release: a press that it missed gives
   no event at all, and only your own count, and the LED while it follows the button, show it.
5. At the target the result line comes. The image goes on counting.

A test without a reset has one start line. A reset during the test shows as a second start
line, with its own `chip_reset`, and the counts start again from zero. A fault shows as the
kernel's lines of a fatal error, which do not carry the image's prefix, and then silence: the
image has no watchdog, and it does not restart by itself.

## What the image changes

Nothing but the LED. The image writes no flash and no register itself: it reads the power
manager's reset register once and drives the LED through the PWM API. The button's driver
samples the button as it does in the firmware: at each sample it takes the chip-select pad
from the memory interface for about 8 microseconds, with interrupts masked, and then hands it
back.

On the Raspberry Pi Pico 2 an overlay of the image describes the board's BOOTSEL button, which
is wired to the flash's chip-select line as the PlugnPwn button is, and chooses it as
`plugnpwn,button`. The same overlay enables the PWM block and the board's one LED, on GPIO25,
which the board's files leave disabled. At start the PWM driver then switches GPIO25 to its
PWM function.
