<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# USB device

A full-speed USB device with fixed, known descriptors, for three needs of the bench: a device
that enumerates the same way on every start; the state "configured and idle", in which the
bus carries only the host's start-of-frame packets; and the suspended state, at its baseline.
One line on the console reports every bus event, and the LED shows the state.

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
| `CONFIG_BRINGUP_USB_MAX_POWER_MA` | `200` | The current that the configuration asks for, in mA, 2 to 500. The descriptor counts units of 2 mA: an odd value stops the build |
| `CONFIG_BRINGUP_USB_DEVICE_LED` | `y` | With `n` the LED stays off in every state, for a current measurement without it |

To try a 100 mA request on a port that grants no more:

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/usb_device_100ma bringup/usb_device -- -DCONFIG_BRINGUP_USB_MAX_POWER_MA=100
```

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
| `build` | The commit that was built, as `git describe` names it |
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

| State | PlugnPwn | A board with one LED |
|---|---|---|
| `configured` | green | on |
| `unconfigured` | off | off |
| `suspended` | everything off | off |

The LED is at full duty or off, never dimmed: a constant level adds no switching to a
measurement. On PlugnPwn the red half lights at full duty after the first `udc_error` or
`stack_error`, or when the set-up failed, and stays until the next start, off only while the
device is suspended. A board with one LED shows the state alone. With
`CONFIG_BRINGUP_USB_DEVICE_LED=n` the LED stays off; if the LED cannot be driven, the image
stops driving it and the lines go on.

## What the image changes

Besides driving the LED, only what the USB controller driver does to enable the device: it
resets the controller, connects it to the on-chip transceiver, forces VBUS detection, because
the board gives the controller no VBUS pin, and enables the pull-up on D+. In the suspended
state the image changes no clock and enters no deeper state: the CPU waits for the next
interrupt.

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
  hosts do which is for the bench to see: the `configuration` line and the green LED say
  which state the device reached.
- The suspended state, reached in two ways: a host that suspends the port, or a supply that
  powers the plug and never talks, such as a charger. The controller reports a suspend
  whenever the bus has been idle for a few milliseconds, also before any host has reset the
  device: a `suspend` line right after the start, followed by `reset`, is that idle time and
  not a fault.
- `dropped=0` on every line. The count covers the image's own queue; the USB stack can also
  drop an event when its own message pool is full, and that loss leaves no trace here.
