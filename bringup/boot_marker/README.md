<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Boot marker

Counts the starts of the chip and shows why it restarted. On a slow or sagging supply the
chip can restart many times, each start ending a few milliseconds after it began, before a
line of text can leave the UART. The image therefore gives two signs of every start: a pulse
on the marker pins, and a line on the console.

## Building

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/boot_marker bringup/boot_marker
west build -b rpi_pico2/rp2350a/m33_0 -d build/boot_marker_pico2 bringup/boot_marker
```

The image to program is `zephyr/zephyr.uf2` in the build directory.

## The pulse

Before any driver starts, with the chip still on its ring oscillator, the image drives the
marker pins high as plain outputs. This is also before the board's own start-up code, which
on PlugnPwn is the core-supply sequence, so a start that ends there still shows a pulse. The
board overlay under `boards/` names the pins, as `early-marker-pins` in `/zephyr,user`:

| Board | Marker pins |
|---|---|
| `plugnpwn/rp2350a/m33_0` | GPIO14, the console's transmit pad, on the debug pads; GPIO25, the green half of the LED |
| `rpi_pico2/rp2350a/m33_0` | GPIO25, the LED |

Only the rising edge marks a start. Shortly after it the clock driver resets the I/O blocks:
a pin can fall there, or stay high until the driver that owns it configures it. Both are
possible. On the transmit pad the pulse reaches the serial adapter as noise, so the first
line starts with a newline.

## The line

Once per start:

```text
boot_marker: build=<version> chip_reset=0x<hex> cause=<names> bod=0x<hex> vreg_ctrl=0x<hex> vreg=0x<hex> vreg_sts=0x<hex> core_supply=<status> clk_sys=<Hz> uptime_us=<n>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `chip_reset`, `bod`, `vreg_ctrl`, `vreg`, `vreg_sts` | The power manager's registers of these names, read once and printed raw |
| `cause` | The reset causes that the hwinfo driver decodes from the same reset register, joined by `+`; `none` when there is none |
| `core_supply` | `ok` or `timeout`: the outcome of the board's core-supply sequence; `n/a` on a board without one |
| `clk_sys` | The system clock in Hz, as the clock controller reports it |
| `uptime_us` | The system timer, in microseconds, when the line is printed |

The names in `cause` are those of the hwinfo reset cause flags: `pin`, `software`,
`brownout`, `por`, `watchdog`, `debug`, `security`, `low_power_wake`, `cpu_lockup`, `parity`,
`pll`, `clock`, `hardware`, `user`, `temperature`, `bootloader`, `flash`; a flag without a
name prints as a hex value. The driver cannot clear them, and the image does not try.
`cause` prints `n/a` when the hwinfo driver cannot report the reset cause, and `clk_sys`
when the clock controller is not ready or cannot report the rate.

Then the LED (its green half on PlugnPwn) lights for 100 ms. From then on the image prints
`boot_marker: alive=<count>` and blinks the LED for 20 ms once a second. A restart shows as
a count that starts again at 1. If the LED cannot be driven, the image prints
`boot_marker: led_error=<negative errno>` once and keeps counting.

## What to look at

- The pulses on a marker pin against the lines on the console. A pulse without a line is a
  start that ended before the line left the UART, and the next pulse follows it. A pulse
  without a line and with nothing after it is a start that stopped in the clock driver,
  which runs before the console and waits without a time limit for the crystal oscillator
  to become stable and for the PLLs to lock.
- `cause` and `chip_reset` of each start. The image does not interpret the registers: which
  reset flags a start of the board leaves is still to be read at the bench.
- On PlugnPwn, `core_supply=ok`, and in `vreg` the effect of the sequence itself: the
  high-impedance bit (`POWMAN_VREG_HIZ_BITS`) set and no update in progress
  (`POWMAN_VREG_UPDATE_IN_PROGRESS_BITS` clear).
- Whether each marker pin falls when the clock driver starts, or stays high until its owner
  configures it. Note which.
