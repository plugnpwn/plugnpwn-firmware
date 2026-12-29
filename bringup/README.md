<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Bring-up images

Small applications for the first power-up of a board. Each one shows one thing, builds on
its own and says in its `README.md` what to look at. None of them is linked into the
firmware under `app/`.

## Rules every image keeps

- It reads and prints. It writes no flash and changes no clock, pad or power register,
  except what its README describes.
- It prints on the board's console. Every line of its own starts with the image's name and a
  colon, has `key=value` fields separated by one space and ends with a newline, so that a
  script can count and compare the logs of many starts. Registers are printed as `0x%08x`.
  The kernel's lines of a fatal error, which `start_cause` provokes, are the kernel's own and
  do not have this form.
- Its first line carries `build=<version>`, the commit that was built as `git describe`
  names it, so that a log says which commit ran. Where `git describe` gives no text, as in
  an image built outside a git repository, from a source archive for example, the line
  gives the version of the image's `VERSION` file instead.
- The board's own start-up code, such as its core-supply sequence, runs in every image; no
  image repeats it.
- Pins and nodes come from devicetree: an image names no board in its C code, and its board
  overlays under `boards/` hold what it needs of its own.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/boot_marker bringup/boot_marker
```

The image to program is `zephyr/zephyr.uf2` in the build directory.
`west twister -T bringup --integration` builds every image for the boards it names. It also
builds two configurations of `usb_device` and two of `usb_drive` for `qemu_cortex_m3` and runs
them in QEMU, on Zephyr's virtual USB controllers.

An image built for another RP2350 board, such as `rpi_pico2/rp2350a/m33_0` in the table
below, loads on PlugnPwn as well, because nothing that the boot loader checks in an image
names the board; it must never be loaded there: it lacks PlugnPwn's start-up code for the
core supply and runs other clock settings.

For one diagnostic measurement, the snippet `clk-sys-125mhz` runs the PlugnPwn board's
system clock at 125 MHz instead of 150 MHz: add `-S clk-sys-125mhz` to the build command of
any image, with a build directory of its own or with `-p always`, because a build directory
keeps the snippets of its first build. It is diagnostic only: such an image is never the one
that the board's emission measurements describe, and it is never shipped.
[Its page](../snippets/clk-sys-125mhz/README.md) says what it changes and what to look at.

## Console

The console is UART0 at 115200 baud, as the board sets it. For PlugnPwn, its pins and how
to program the board are in [the board's README](../boards/plugnpwn/plugnpwn/README.md). On
the Raspberry Pi Pico 2, Zephyr's board files put the console on GP0 (transmit) and GP1
(receive). The images switch Zephyr's boot banner off, so an image's first line is the first
line on the console.

## Images

| Image | Shows | Boards |
|---|---|---|
| [`boot_marker`](boot_marker/README.md) | Every start of the chip: a pin pulse before any driver runs, then one line with the reset cause and the power manager's registers | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`button`](button/README.md) | A press test of the button, which shares its line with the flash: once two checks of the start pass, a count of the button's events while a thread keeps reading a table in flash and checks its CRC, and on the LED, while it can be driven, the presses and releases that the image counts, until a failure turns a two-colour LED red | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`led_test`](led_test/README.md) | Each half of the two-colour LED alone, at full duty and at one tenth of the period | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`sd_card`](sd_card/README.md) | The card detect, the pads of the SD lines and of the LED and the two PLLs as the chip holds them, then the card's initialisation and reads through the SD stack and the application's read of its two files, with its time; on the console a verdict for the host's readiness, the card detect, the pads, the PLLs, the initialisation and the reads, and the result on the LED | `plugnpwn/rp2350a/m33_0` |
| [`start_cause`](start_cause/README.md) | What the chip records at every start and the cause that the supervisor library derives from it; a build option makes the image start again by itself, in one of four ways: a fatal error, a hang that the watchdog ends, a reboot of the core, or the library's restart | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`usb_device`](usb_device/README.md) | A full-speed USB device with fixed descriptors, for enumeration, the configured and idle bus, and the suspended state: one line per bus event, and on the LED the device state, or on PlugnPwn an error once one has occurred; a build option adds a probe of the SoC's low-power states while the bus is suspended | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`usb_drive`](usb_drive/README.md) | The product's drive function alone, over the card: every read, write and sync of the mass storage class counted and timed, with the class's buffer at 4096 bytes as in the product or at 512 for the comparison; for a continuous copy, the drive's throughput, the longest write and sync calls and the class's stack | `plugnpwn/rp2350a/m33_0` |
| [`usb_phy`](usb_phy/README.md) | The USB data lines held at a known level by the transceiver alone, with the controller disabled: released, `j`, `k`, `se0`, or `j` and `k` in turn, chosen by a key on the console; for a supply or a test fixture, not a computer's port | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
| [`xosc_marker`](xosc_marker/README.md) | The moment the firmware enables the crystal oscillator, as a rising edge on a marker pin, to measure its start-up time on an oscilloscope | `plugnpwn/rp2350a/m33_0`, `rpi_pico2/rp2350a/m33_0` |
