<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# USB device

A full-speed USB device with fixed, known descriptors, for three needs of the bench: a device
that enumerates the same way on every start; the state "configured and idle", in which the
bus carries only the host's start-of-frame packets; and the suspended state, at its baseline.
One line on the console reports every bus event, and the LED shows the state, or on PlugnPwn an
error once one has occurred. An option of the build puts the SoC into deeper states while the
bus is suspended (see "The suspend probe").

The image is a bring-up tool, not a release. It stays on the bench and is never handed on:
its default identifiers forbid anything else (see "The identifiers").

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/usb_device bringup/usb_device
west build -b rpi_pico2/rp2350a/m33_0 -d build/usb_device_pico2 bringup/usb_device
```

The image to program is `zephyr/zephyr.uf2` in the build directory. Its options, given after
`--` as `-D<option>=<value>`:

| Option | Default | Effect |
|---|---|---|
| `CONFIG_BRINGUP_USB_VID`, `CONFIG_BRINGUP_USB_PID` | `0x1209`, `0x0001` | The vendor and product ID |
| `CONFIG_BRINGUP_USB_MAX_POWER_MA` | `200` | The current that the configuration descriptor asks for, in mA, 2 to 500. On PlugnPwn, which can draw more than 100 mA and stays below 200 mA, a value below 200 stops the build. The descriptor counts units of 2 mA: an odd value stops the build |
| `CONFIG_BRINGUP_USB_DEVICE_LED` | `y` | With `n` the LED stays off in every state, for a current measurement without it |
| `CONFIG_BRINGUP_USB_DEVICE_SUSPEND_IDLE`, `_XOSC`, `_GATED`, `_DORMANT`, `_STEPS` | `_IDLE` | What the image does while the bus is suspended, one of five (see "The suspend probe"). The four other than `_IDLE` exist on the RP2350 only |
| `CONFIG_BRINGUP_USB_DEVICE_SUSPEND_HOLD_MS` | `8000` | With `_STEPS`: how long each of the first three states lasts, in ms, 1000 to 60000 |

To try a 100 mA request on a port that grants no more, on the Pico 2:

```sh
west build -p always -b rpi_pico2/rp2350a/m33_0 -d build/usb_device_pico2_100ma bringup/usb_device -- -DCONFIG_BRINGUP_USB_MAX_POWER_MA=100
```

PlugnPwn can draw more than 100 mA and stays below 200 mA, so on it the configuration
descriptor asks for 200 mA or more. A value below 200 stops its build at Kconfig, with a
warning that the value is outside the option's range. On a port that grants no more than
100 mA, a host that keeps to the port's budget, as Linux does, leaves PlugnPwn addressed and
not configured.

A `-D` option stays in the cache of its build directory until a pristine build, so a variant
gets a directory of its own: a plain build in `build/usb_device` keeps the defaults.

Without a board, the image runs in QEMU on Zephyr's virtual USB controllers, which its files
under `boards/` declare for `qemu_cortex_m3` as test set-up. No host enumerates the device
there: the run proves the set-up code, with the first line and `init=0 enable=0`, and shows
no LED and no register line. QEMU runs until it is stopped (Ctrl-a, then x).
`west twister -T bringup/usb_device --integration` builds the image for the boards and runs
this check.

```sh
west build -b qemu_cortex_m3 -d build/usb_device_qemu bringup/usb_device
west build -d build/usb_device_qemu -t run
```

## What the host sees

`lsusb -v` on Linux, System Information on macOS and USBView on Windows must show:

| Field | Value |
|---|---|
| `idVendor`, `idProduct` | `0x1209`, `0x0001` (the options above) |
| `bcdDevice` | 1.00 |
| `bDeviceClass`, `bDeviceSubClass`, `bDeviceProtocol` | 0, 0, 0: the interface describes the function |
| Manufacturer string | `PlugnPwn` |
| Product string | `PlugnPwn bring-up` |
| Serial number | none: every board answers with the same bytes |
| Configurations | one, full speed: bus powered, no remote wake-up, `MaxPower` 200 mA (the option above) |
| Function | Zephyr's loopback function, one vendor-specific interface |

The loopback function is meant for test and development. Its interface has two alternate
settings: setting 0, the default, has no endpoint; setting 1 has the endpoints, and the
function starts transfers only when a host selects it. A host without a driver for the
interface never does, so a configured device leaves nothing on the bus but the host's
start-of-frame packets. The start-of-frame interrupt stays off: the controller raises no
interrupt per frame, and the CPU sleeps between events.

## The identifiers

The defaults, 1209:0001, are a test pair of pid.codes. The pair is for private, in-house
testing. It is not unique: another device on the same host may carry it. It must never be
on a device that is sold, given away or manufactured. The product's own identifiers never
appear in this image, nor do those of the Zephyr samples, which belong to the Zephyr project.

## The lines

The console is UART0 at 115200 baud, as the board sets it. The image enables the device
first, so that the pull-up on D+ comes as early as it can, then prints once:

```text
usb_device: build=<version> id=<vid>:<pid> max_power_ma=<mA> init=<err> enable=<err> enabled_at_us=<us>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `id`, `max_power_ma` | The identifiers and the requested current that the build carries |
| `init` | 0, or the error of the first set-up step that failed: the strings, the configuration, the function, the descriptor fields, the event callback, `usbd_init()` |
| `enable` | 0, or the error of `usbd_enable()`; -140 (`-ECANCELED`) when the set-up failed and the device was not enabled |
| `enabled_at_us` | The system timer when `usbd_enable()` returned: in whole microseconds where the system timer has a 64-bit cycle counter, as on both RP2350 boards, else in steps of the kernel tick (10 ms in QEMU); 0 when it was not called |

`enabled_at_us` is the time from the start of the kernel to the pull-up. It does not contain
what ran before the kernel: the whole time from the supply to D+ is for an oscilloscope.

On the RP2350, after a successful enable, a second line shows the USB controller's registers
as the enable left them:

```text
usb_device: sie_ctrl=0x<hex> usb_pwr=0x<hex> usb_muxing=0x<hex> main_ctrl=0x<hex>
```

Then one line per bus event, and nothing else: no line comes periodically, and in the
configured state the UART is as silent as the bus.

```text
usb_device: t_ms=<ms> event=<name> status=<n> state=<unconfigured|configured|suspended> dropped=<n>
```

| Field | Content |
|---|---|
| `t_ms` | The system uptime when the USB stack handed the event to the image |
| `event` | `vbus_ready`, `vbus_removed`, `resume`, `suspend`, `reset`, `configuration`, `udc_error` (an error of the controller driver), `stack_error` (an error of the USB stack), or `other` for a type that the image does not name |
| `status` | For `configuration`, the configuration value that the host selected, 0 when it took the configuration away; for the two errors, the error code; else 0 |
| `state` | The state after the event: `configuration` gives `configured`, or `unconfigured` with status 0; `reset` and `vbus_removed` give `unconfigured`; `suspend` gives `suspended`; `resume` gives back the state before the suspend |
| `dropped` | Events that came while the image's queue was full, since the start |

The VBUS events come only from a controller that detects VBUS. On these boards the controller
has no VBUS pin: the image enables the device at once and never prints them. On a controller
that detects VBUS, the image enables the device on `vbus_ready`, prints the first line then,
and disables it on `vbus_removed`.

## The LED

| State | PlugnPwn | PlugnPwn after an error | A board with one LED |
|---|---|---|---|
| `configured` | green | red | on |
| `unconfigured` | off | red | off |
| `suspended` | everything off | everything off | off |

The LED is at full duty or off, never dimmed: a constant level adds no switching to a
measurement. On PlugnPwn one colour lights at a time, since both together draw more than the
LED's share of the current, and an error wins: after the first `udc_error` or `stack_error`,
or when the set-up, an enable or a disable failed, red lights alone and stays until the next
start, off only while the device is suspended, and green stays off. A board with one LED shows
the state alone. With `CONFIG_BRINGUP_USB_DEVICE_LED=n` the LED stays off; if the LED cannot
be driven, the image stops driving it and the lines go on.

## The suspend probe

The choice `CONFIG_BRINGUP_USB_DEVICE_SUSPEND_*` says what the image does while the bus is
suspended. The default, `_IDLE`, is the baseline: the CPU waits for the next interrupt, no
clock changes, and the build holds no code of the probe. The four other values are a bench
tool for the current of deeper states, on the RP2350 only. They have not run on hardware.

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/usb_device_steps bringup/usb_device -- -DCONFIG_BRINGUP_USB_DEVICE_SUSPEND_STEPS=y
```

| State | What runs | What ends it |
|---|---|---|
| `idle` | Everything: the CPU waits for an interrupt at 150 MHz | A message of the USB stack, or the hold's alarm |
| `xosc` | The system and peripheral clocks at 12 MHz from the crystal; the USB PLL with the USB and ADC clocks. The system PLL is powered down; the HSTX clock and the four clock outputs are stopped. The ring oscillator runs on: the restore needs it | A message of the USB stack, or the hold's alarm |
| `gated` | As `xosc`; while the processor sleeps, only the clocks of the USB controller and of the timer | The same |
| `dormant` | No clock of the clock tree: both PLLs are powered down, the ring oscillator is switched off and the crystal oscillator stops. The low-power oscillator cannot be switched off and runs on | A level on the USB lines that is not the idle one: D+ low or D- high |

| Value | At every suspend |
|---|---|
| `_XOSC` | `xosc`, until the host resumes or resets the bus |
| `_GATED` | `gated`, until the host resumes or resets the bus |
| `_DORMANT` | `dormant`, until the USB lines leave their idle levels |
| `_STEPS` | `idle`, `xosc` and `gated`, each for `CONFIG_BRINGUP_USB_DEVICE_SUSPEND_HOLD_MS`, then `dormant`: four plateaus in one trace of a current meter |

`dormant` follows the HAL's own dormant sequence in two more steps. The crystal stops only once
the ring oscillator has stopped. Right before the crystal stops, the image lets only the clocks
that `gated` keeps run in a deep sleep and sets the processor's deep-sleep bit, and after the
wake it undoes both. Interrupts stay locked and nothing waits for an interrupt, so these two
writes are not expected to change the state: they are there so that the bench measures the
HAL's dormant state and not a variant of it.

Before each state the image looks for a message of the USB stack: with one waiting, the bus
has moved on, and it enters nothing. A message ends `idle`, `xosc` or `gated`, and the steps
with it; the image then goes on with the event lines. The next suspend starts the probe again
from the first state, and so does every other event that leaves the bus suspended, an error of
the stack for one: the bus is still suspended, so the SoC goes back into the state. Each state
but `idle` ends with the restore: the clock driver applies the devicetree's clocks again, as at
the start. The restore stops the USB clock for a few of its cycles, also after the states that
kept it running; after a state that the bus ended, that happens while the host resumes or resets
the bus, and a glitch at that moment is the restore's, not the state's. The image prints
nothing between the enter line of a state and the end of its restore, because the UART's rate
follows the system clock.

At the start, after the register line:

```text
usb_device: probe=<xosc|gated|dormant|steps> hold_ms=<n> clk_check=0x<hex> counter=<0|1> ready=<0|1>
```

| Field | Content |
|---|---|
| `hold_ms` | The hold of the steps; 0 for a single state |
| `clk_check` | One bit for each condition of the start-up check that fails: bit 0, the reference clock runs from the crystal; bit 1, the system clock from the system PLL, through its auxiliary mux; bit 2, the peripheral clock from the system clock; bit 3, the USB clock from the USB PLL; bit 4, the ADC clock from the USB PLL; bit 5, the ring oscillator is stable, with its phase-shifted output enabled, which the restore needs. 0 when all hold |
| `counter` | 1 when the SoC's first timer, which holds the states of the steps and stamps the lines, is ready and started |
| `ready` | 1 when `clk_check` is 0 and `counter` is 1. With 0 the image never enters a state |

Then one line before and one after each state:

```text
usb_device: probe=<idle|xosc|gated|dormant> enter t_us=<n> dp_status=0x<hex> dm_status=0x<hex>
usb_device: probe=<state> leave wake=<alarm|bus|lines> held_us=<n> restore_us=<n> ret=<n> dp_status=0x<hex> dm_status=0x<hex>
```

| Field | Content |
|---|---|
| `t_us` | The timer at the enter line, in microseconds |
| `dp_status`, `dm_status` | The status registers of D+ and D- in the QSPI pin bank, which holds the USB lines: at the enter line as read then; at the leave line of `dormant` as read right after the wake, before the restore; at the other leave lines as read after the restore. Bit 17 (`0x00020000`) is the level that the bank sees on the line |
| `wake` | `alarm`: the hold is over; `bus`: a message of the USB stack came; `lines`: the USB lines started the crystal again (`dormant`) |
| `held_us` | The timer from the entry to the wake. The enter line comes earlier, by a 5 ms wait in which the UART sends the line and by the entry itself. In `dormant` it counts from right before the entry, and leaves out the time for which the crystal stood |
| `restore_us` | The timer from the wake to the end of the restore; 0 for `idle`. Approximate: inside the restore the reference clock, which the timer counts, runs from the ring oscillator for a while. In `dormant` the crystal's start-up, about 6 ms, comes before the first reading and is in neither field |
| `ret` | The result of the restore; 0 for `idle`. After a failed restore the image enters no further state until the next start |

The time stamps come from the SoC's first timer, which counts microseconds in 32 bits: they
wrap after about 71 minutes, and a state that lasts longer shows the remainder. The timer
stands still in `dormant`. The gated sleep keeps the timer's clocks on, also without an alarm:
the time stamps go on through it, and the single value measures the same state as the steps.

After a state, `t_ms` of the event lines lags behind real time: the kernel's clock counts
cycles of the system clock at the rate that the build expects, so it runs at 12/150 of real
time in `xosc` and in `gated` while the CPU is awake, and it stands still in the gated sleep
and in `dormant`.

A state that the bus cannot end leaves the board silent until its supply is cycled: `xosc`
and `gated` with a host that never resumes or resets the bus, and `dormant` when the lines do
not leave their idle levels or their wake does not start the crystal.

## What the image changes

Besides driving the LED, only what the USB controller driver does to enable the device: it
resets the controller, connects it to the on-chip transceiver, forces VBUS detection, because
the board gives the controller no VBUS pin, and enables the pull-up on D+. In the suspended
state the default build changes no clock and enters no deeper state: the CPU waits for the
next interrupt. The other values of the suspend choice change the clocks while the bus is
suspended and restore them after each state; they leave the core regulator, the pads, the
muxing of the USB lines and the pull-up as they are.

On the Raspberry Pi Pico 2 the LED needs an overlay of the image, which enables the PWM block
and the board's one LED, on GPIO25: the board's files leave both disabled. At start the PWM
driver then switches GPIO25 to its PWM function, with the pad settings that the board's pin
control gives it.

## What to look at

- The first line: `init=0 enable=0`, the identifiers and the current that the build should
  carry, and `enabled_at_us`.
- The register line. From the driver's source, after the enable: in `usb_pwr` VBUS detection
  forced by its two bits, `VBUS_DETECT` and `VBUS_DETECT_OVERRIDE_EN` (`0x0000000c`); in
  `sie_ctrl` the pull-up enabled (`PULLUP_EN`) with the pull-downs off (`PULLDOWN_EN` clear),
  beside `EP0_INT_1BUF` (`0x20010000`); in `usb_muxing` the controller on the transceiver
  (`TO_PHY`, `SOFTCON`, `0x00000009`); in `main_ctrl` the controller enabled in device mode,
  without isolation of the transceiver (`CONTROLLER_EN` alone, `0x00000001`). The driver
  enables the pull-up only if it already sees VBUS when it enables the controller, and on
  these boards nothing enables it later: with `sie_ctrl=0x20000000` the device stays
  disconnected.
- Whether the host configures the device. Linux selects the configuration of every device
  that it enumerates, as long as the port grants the current that the configuration asks
  for; a host that waits for a driver leaves the device addressed and not configured. Which
  hosts do which is for the bench to see: the `configuration` line says which state the
  device reached, and so does the green LED until an error lights red.
- The suspended state, reached in two ways: a host that suspends the port, or a supply that
  powers the plug and never talks, such as a charger. The controller reports a suspend
  whenever the bus has been idle for a few milliseconds, also before any host has reset the
  device: a `suspend` line right after the start, followed by `reset`, is that idle time and
  not a fault.
- `dropped=0` on every line. The count covers the image's own queue; the USB stack can also
  drop an event when its own message pool is full, and that loss leaves no trace here.
- With a value of the suspend choice: `ready=1` on the start line, else the bits of
  `clk_check`; on the enter line of the first state, with the bus idle, whether the pin bank
  sees the lines (bit 17 set in `dp_status` for D+ high, clear in `dm_status` for D- low);
  after each leave line, the event lines that follow it, which say what the controller
  reported once its clocks were back. The suspend that the controller reports right after
  the start runs the probe as well, until the host resets the bus.
