<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# USB transceiver test

A bring-up image that drives the USB data lines, D+ and D-, from the chip's own
USB transceiver, with no USB controller behind them. A line holds a known level
for as long as an instrument needs: for output levels, for edges, and for the
behaviour of a driven line under a short, on a board set aside for that test.

**Connect the USB port to a supply or a test fixture, not to a computer.** The
image does not speak USB: a host sees a line go high and then a device that
never answers.

## What the image does

At start it:

1. takes the USB controller out of reset through the reset line of the SoC's
   `usbd` node, so that every register of the block starts from its reset
   value, whatever ran before;
2. connects the on-chip transceiver to the pins (`muxing`) as Zephyr's USB
   controller driver does;
3. hands the transceiver to the two direct-control registers: with
   `phy_direct` already at `release`, it sets in `phy_direct_override` the
   override bit of every control of the transmitter (data, output enables,
   differential mode, slew rate, power-down), of the receiver's power-down and
   of the four resistors. The receiver's own override fields stay untouched;
4. removes the isolation of the transceiver (`PHY_ISO` in `main_ctrl`), which
   the reset sets;
5. enters the start mode.

The controller stays disabled: the image never sets its enable bit and enables
none of its interrupts, and no USB stack or controller driver is built in.

In every mode the transmitter and the receiver are powered, the edges have the
full-speed slew rate, and every pull-up and pull-down is off.

## Modes

One key on the console changes the mode at any time. The key of the mode that
runs already changes nothing, so a held line stays driven; other keys are
ignored.

| Key | Mode | Lines | `phy_direct` written |
|---|---|---|---|
| `z` | `release` | no line driven | `0x00004000` |
| `j` | `j` | differential mode, D+ high and D- low: the idle level of a full-speed device | `0x0000c500` |
| `k` | `k` | differential mode, D+ low and D- high | `0x0000c100` |
| `0` | `se0` | single-ended mode, both lines driven low | `0x00004300` |
| `a` | `alternate` | `j` and `k` in turn, each for the half period | `0x0000c500`, `0x0000c100` |
| `?` | | prints the state line again | |

`phy_direct_override` is `0x00009ffc` in every mode. A change of mode first
releases both lines, then sets the data and mode fields, then enables the
outputs. In `alternate` a kernel timer turns the pair over every half period,
with one write that changes only the data bit.

The green LED is on while a line is driven, in every mode but `release`. On the
Raspberry Pi Pico 2 the board's one LED takes its place; an overlay of the
image enables the PWM block and the LED there.

On the Raspberry Pi Pico 2 the same overlay changes one pad: it gives the
console's receive pin, GP1, a pull-up and input hysteresis, which the board's
files leave off. Without a serial adapter the pin would float, and noise on it
could arrive as a key and change the mode during a long test.

## Options

- `CONFIG_BRINGUP_USB_PHY_START_MODE_<MODE>`: the mode at start, one of
  `RELEASE` (the default), `J`, `K`, `SE0` and `ALTERNATE`, so that a board can
  run a long test without a serial adapter.
- `CONFIG_BRINGUP_USB_PHY_HALF_PERIOD_US`: how long `j` and `k` each last in
  `alternate`, 500 us by default. The timer rounds the time up to whole ticks
  of the system clock, 100 us on both boards
  (`CONFIG_SYS_CLOCK_TICKS_PER_SEC=10000`).

For example, an image that alternates from the start, every 200 us:

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/usb_phy_alternate bringup/usb_phy -- \
  -DCONFIG_BRINGUP_USB_PHY_START_MODE_ALTERNATE=y -DCONFIG_BRINGUP_USB_PHY_HALF_PERIOD_US=200
```

A `-D` option stays in the cache of its build directory until a pristine
build, so a variant gets a directory of its own: a plain build in
`build/usb_phy` keeps the defaults.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/usb_phy bringup/usb_phy
west build -b rpi_pico2/rp2350a/m33_0 -d build/usb_phy_pico2 bringup/usb_phy
```

The image to program is `zephyr/zephyr.uf2` in the build directory.
[The board's page](../../boards/plugnpwn/plugnpwn/README.md) says how to
program the PlugnPwn board.

## What to look at

The console is UART0 at 115200 baud, as the board sets it. The first line names
the commit that was built, as `git describe` names it (where that gives no text,
as outside a git repository, the version of the image's `VERSION` file), the
start mode and the half period:

```text
usb_phy: build=<version> start_mode=release half_period_us=500
```

After every change of mode, the start included, the image waits a millisecond
and prints the state line:

```text
usb_phy: mode=<name> direct=0x<...> override=0x<...> rx_dp=<0|1> rx_dm=<0|1>
```

- `direct`, `override`: `phy_direct` and `phy_direct_override` as read. The low
  16 bits of `direct` are what the mode wrote (see the table). Bits 16 to 22
  are read-only: the differential receiver (16), the receivers of D+ (17) and
  D- (18), the overcurrent flags of D+ (19) and D- (20), and the overvoltage
  flags of D+ (21) and D- (22).
- `rx_dp`, `rx_dm`: the receiver's view of each pin, bits 17 and 18 of
  `direct`. In `j` expect `rx_dp=1 rx_dm=0`, in `k` the reverse, and in `se0`
  both `0`.

In `alternate` the line is printed once, when the mode starts, and shows the
half period that runs at that moment. `?` reads both registers again at any
time, for example while a line is held in a test.

If the PWM device of the LED or the reset controller is not ready, or the
reset fails, the image prints `usb_phy: led_error=<negative errno>` or
`usb_phy: reset_error=<negative errno>` and stops before it drives a line. If
the console's UART is not ready, it prints
`usb_phy: console_error=<negative errno>` and stays in the start mode. A later
failure to set the LED prints `usb_phy: led_error=<negative errno>`, and the
test goes on.
