<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# LED test

A bring-up image for the two-colour status LED. Each half lights alone, so a
swapped pin, a wrong colour or a part placed the wrong way round shows at once.

## What it does

The image drives the LED through the board's aliases `pwm-led0`, the red half,
and `pwm-led1`, the green half. It never lights both halves at once:

| Step | Red | Green | Time |
|---|---|---|---|
| 1 | on | off | 1 s |
| 2 | off | off | 0.5 s |
| 3 | off | on | 1 s |
| 4 | off | off | 0.5 s |

It runs the four steps at full duty, then once with a pulse of one tenth of the
PWM period, and starts again. The second pass is dimmer: it shows that the LED
is driven by PWM, not only that the pins are right.

A board with one LED has no `pwm-led1`. There the image blinks that LED, on for
1 s and off for 0.5 s, at the same two duties. On the Raspberry Pi Pico 2 an
overlay of the image enables the PWM block and the LED; that board gives the
LED a 20 ms period, so the dimmer pass may flicker.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/led_test bringup/led_test
west build -b rpi_pico2/rp2350a/m33_0 -d build/led_test_pico2 bringup/led_test
```

The image to program is `zephyr/zephyr.uf2` in the build directory.
[The board's page](../../boards/plugnpwn/plugnpwn/README.md) says how to
program the PlugnPwn board.

## What to look at

The console is UART0 at 115200 baud, as the board sets it. The first line names
the commit that was built, as `git describe` names it (where that gives no text,
as outside a git repository, the version of the image's `VERSION` file), and the
number of LEDs:

```text
led_test: build=<version> leds=2
```

Then one line per step, printed as the step begins:

```text
led_test: red=on green=off duty=100
led_test: red=off green=off duty=100
led_test: red=off green=on duty=100
led_test: red=off green=off duty=100
led_test: red=on green=off duty=10
```

On a board with one LED the first line ends in `leds=1`, and a step reads
`led_test: led=on duty=100`.

Check that the half that the line names `on` is the one that lights, in its
colour, and that it is dimmer at `duty=10`. When the PWM device is not ready or
a write fails, the image prints `led_test: led_error=<negative errno> alias=<alias>`
and stops.
