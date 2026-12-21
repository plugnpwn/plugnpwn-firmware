<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Crystal start marker

This image measures how long the crystal oscillator takes to start, from the
moment the firmware enables it to a stable oscillation. One oscilloscope channel
goes on a marker pin, the other on the crystal.

## What the image does

An init function runs where a normal start enables the oscillator: after the
board's own start-up code, which on PlugnPwn is the core-supply sequence, and
just before the clock driver. The chip still runs from its ring oscillator. It:

1. takes the I/O bank and its pads out of reset, and makes the marker pin a
   plain output, low;
2. reads the oscillator's status. If the oscillator is already enabled, the
   function stops there, and this start measures nothing. It never disables a
   running oscillator, because the chip may be running from it;
3. writes the oscillator's frequency range and start-up delay as the HAL's
   `xosc_init()` does, with the `startup-delay-multiplier` of the board's
   `xosc` node;
4. raises the marker pin, and in the next statement enables the oscillator. It
   does not wait for the oscillation to become stable.

The clock driver's init then runs as always. Its own `xosc_init()` writes the
control register again, with an enable field that is neither "enable" nor
"disable". The chip keeps the previous setting for such a value, so the
oscillator keeps running through that write.

`main()` prints one line on the console, UART0 at 115200 baud, and then blinks
the green LED slowly, one second on and one second off:

```text
xosc_marker: build=<version> enabled_at_entry=<0|1> ctrl=0x<...> status=0x<...> startup=0x<...>
```

- `build`: the repository's `git describe` at build time, which names the
  commit; where that gives no text, as outside a git repository, the version of
  the image's `VERSION` file.
- `enabled_at_entry`: `1` when the oscillator was already enabled as the init
  function ran, so that this start measured nothing; `0` when the image enabled
  it.
- `ctrl`, `status`, `startup`: the oscillator's registers of those names, read
  when the line is printed. Expect `status` to carry the invalid-write flag as
  well, `0x01000000` (`XOSC_STATUS_BADWRITE_BITS`): this image and the clock
  driver's `xosc_init()` write the control register with an enable field of
  zero, which is neither "enable" nor "disable", and nothing clears the flag.
  It is not a fault of the oscillator.

The line starts with a newline. On the product board the marker pin is the
console's transmit pad, and the marker's edges reach the serial adapter as
noise; the newline puts the line on a line of its own after that noise.

If the LED cannot be driven, the image prints
`xosc_marker: led_error=<negative errno>` and stops the blink.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/xosc_marker bringup/xosc_marker
west build -b rpi_pico2/rp2350a/m33_0 -d build/xosc_marker_pico2 bringup/xosc_marker
```

The image to program is `zephyr/zephyr.uf2` in the build directory.

## The marker pin

The pin is a number, `marker-pin` in `/zephyr,user` of the board's overlay in
`boards/`. It is not a GPIO specifier, because the init function runs before
any GPIO device is ready.

- `plugnpwn/rp2350a/m33_0`: GPIO14, the console's transmit pad. It is on the
  debug pads, and nothing else uses it that early; the UART takes it over
  later.
- `rpi_pico2/rp2350a/m33_0`: GP2, a free pin. It is on the header, where a
  probe reaches it, and no node of the board uses it. The board's LED pin,
  GP25, is not on the header.

To move the marker to an LED pin, set `marker-pin` in the board's overlay to
that pin: 24 (red) or 25 (green) on `plugnpwn/rp2350a/m33_0`, 25 on
`rpi_pico2/rp2350a/m33_0`. The edge comes long before the PWM driver takes the
LED pins over for the blink.

## Measuring

1. Put one channel on the marker pin and one on the crystal, and trigger on the
   rising edge of the marker pin.
2. Take each measurement from a power-up: a measurement needs a new start.
   Then compare with a start by the reset line.
3. Read the time from the rising edge of the marker pin to a stable oscillation
   on the crystal. The enable follows the edge within a few instructions, which
   run from RAM: no read from flash comes between them.
4. Check that the oscillation, once started, has no gap when the clock driver
   writes the control register again.
5. Only the first rising edge is the marker. A little later the clock driver's
   init resets the I/O blocks: the pin falls there, or it stays high until its
   owner configures it. Both are possible; note which one the start shows.
6. Read the line. `enabled_at_entry=1` means that the oscillator was already
   running at that start, which then measured nothing: the init function did
   not raise the marker pin. Where the marker pin is the console's transmit
   pad, as on PlugnPwn, the pin still rises a little later, when the UART takes
   it over, so only the line tells such a start from a measured one.
7. An edge without a line, and with nothing after it, is a start that stopped
   in the clock driver. The driver runs before the console and waits without a
   time limit for the oscillator to become stable and then for the PLLs to
   lock: an oscillator that does not start shows this way.
