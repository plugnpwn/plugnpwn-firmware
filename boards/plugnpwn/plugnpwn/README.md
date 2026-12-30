<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# PlugnPwn

The PlugnPwn board: an RP2350A with 2 MiB of flash in its package. Zephyr runs
on the chip's first Cortex-M33 core, and the board has one target with files:

```text
plugnpwn/rp2350a/m33_0
```

The devicetree enables the console UART, the GPIO port, the PWM block for the
two-colour status LED (aliases `pwm-led0`, red, and `pwm-led1`, green), the USB
device controller, the watchdog, the random number generator and timer 0.
The microSD socket is an SD host on PIO 0 (alias `sdhc0`, disk `SD`). The host
reads the card detect through a debounce filter (node `card_detect`), so the
host, and every reader of the card's presence that asks it, see a change of the
card detect only once it has held for 5 ms; the filter's driver is tested in
emulation and builds for the board, but has not run on it.
The card's supply has no switch, so the board's defaults make the host deselect
an idle card, which then draws its stand-by current.
The button is an input device (node `bootsel_button`) that reports
`INPUT_KEY_0`; its driver is tested in emulation and builds for the board, but
has not run on it. The devicetree chooses it as `plugnpwn,button`: a chip
reset while the button is held starts the USB boot loader, so the supervisor
library waits for its release before it restarts the chip.
By the board's defaults the device ID that Zephyr's hardware information driver
reports is the chip's own ID. The driver's other source is the unique ID of the
flash chip, read with a command that stops execution from flash and sets up the
flash's pads, among them the chip-select line, which the button shares.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/plugnpwn app
```

Besides `zephyr.elf` the build writes `zephyr.hex` and `zephyr.uf2`.

## Programming

`west flash` uses the `uf2` runner. Start the chip in its USB boot mode, so
that it shows up as a USB drive; the runner copies `zephyr.uf2` to the drive
whose `INFO_UF2.TXT` names the board ID `RP2350`.

```sh
west flash -d build/plugnpwn
```

An image built for another RP2350 board loads on this board as well, because
nothing that the boot loader checks in an image names the board; it must never
be loaded: it lacks this board's start-up code for the core supply and runs
other clock settings.

## Console

UART0 at 115200 baud: the board transmits on GPIO14 and receives on GPIO13.

## Debugging

`west debug` uses the `blackmagicprobe` runner, for a Black Magic Probe. The
runner looks for the probe's GDB serial port by itself; name the port with
`--gdb-serial` when it does not find it.

```sh
west debug -d build/plugnpwn --gdb-serial <port>
```
