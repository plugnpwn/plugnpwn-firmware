<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# SD card

A bring-up image for the microSD socket and for every card tried in it. At each start it makes
one pass, one line per step: the card detect, the pads of the SD lines and of the LED and the two
PLLs as the chip holds them, the card's initialisation through the SD stack with what the stack
gave the host, a read of block 0 and two reads of the same run of blocks, the release, and the
application's own read of its two files, with its time. The host's readiness, the card detect,
each reading of the pads, the PLLs, the initialisation and the reads give a verdict; the release
and the files' read are printed without one. The last line and the LED give the result.

The image initialises the card through the SD stack itself, because only the stack's card
structure shows what the stack gave the host for this card: the bus width, the clock, the
timing and the signalling voltage. It then reads the files with the call that the application's
start makes, under the application's options for the card: by default after its own session with
the card, and with an option directly after the start line, as the application's start reads the
card.

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/sd_card bringup/sd_card
```

The image to program is `zephyr/zephyr.uf2` in the build directory. It is for the PlugnPwn
board alone: the Raspberry Pi Pico 2 has no card socket. Its options, given after `--` as
`-D<option>=<value>`:

| Option | Default | Effect |
|---|---|---|
| `CONFIG_BRINGUP_SD_CARD_READ_BLOCKS` | `2048` | The blocks from block 0 that each read pass reads, 8 to 65536. The image reads the largest multiple of 8 that is above neither this value nor the card's size. The default is 1 MiB |
| `CONFIG_BRINGUP_SD_CARD_CD_SAMPLES` | `1000` | The reads of the card detect in its tight loop, 1 to 1000000 |
| `CONFIG_BRINGUP_SD_CARD_FILE_NAME` | `inject.bin` | The file at the root of the card that is read whole |
| `CONFIG_BRINGUP_SD_CARD_HEAD_NAME` | `seed.bin` | The file at the root of the card whose first bytes are read |
| `CONFIG_BRINGUP_SD_CARD_HEAD_SIZE` | `64` | The most bytes read from the start of that file, 1 to 4096 |
| `CONFIG_BRINGUP_SD_CARD_FILE_FIRST` | `n` | With `y` the files are read directly after the first line, as the application's start reads the card (see "The files first") |

The two names and the size are those of the application's start. The image also has the
application's options for the card, the SD stack and FAT, the stack's data time-out among
them, so that the card is treated as the product treats it.

A `-D` option stays in the cache of its build directory until a pristine build, so a variant
gets a directory of its own:

```sh
west build -p always -b plugnpwn/rp2350a/m33_0 -d build/sd_card_file_first bringup/sd_card -- -DCONFIG_BRINGUP_SD_CARD_FILE_FIRST=y
```

`west twister -T bringup/sd_card --integration` builds both configurations. Neither runs there:
no emulated board has the chip's registers or an SD host.

## Before a start

The card goes in and out only while the board is unpowered. "With a card" and "without one" are
therefore two starts, and each makes a pass of its own.

## What the image changes

Nothing on the card or in flash, and no clock, pad or power register: the image reads the pads
and the PLLs and writes no register itself. It reads the card and never writes to it: its own
reads go through the SD stack, and the card's library mounts the volume read-only and without
formatting. The SD stack sends the card the commands of its initialisation and of the reads,
and the host deselects the card while the bus is idle; none of them writes to the card's
memory. Besides the console, the image drives only the LED, through the PWM driver.

## What is judged

The image's board overlay names in `/zephyr,user` what is judged on the pads:

| Property | On this board | Meaning |
|---|---|---|
| `checked-pads` | 17 to 25 | The pads whose drive strength and slew rate are judged: GPIO17 is the SD clock, 18 the command line, 19 the card detect, 20 to 23 the data lines, 24 and 25 the LED's two halves |
| `expected-drive-strength` | 4 | In mA, as pin control's `drive-strength` |
| `expected-slew-rate` | 0 | As pin control's `slew-rate`: 0 slow, 1 fast |
| `pull-up-pads` | 18 to 23 | Pull-up on and pull-down off |
| `no-pull-pads` | 17 | Neither pull |

The rest comes from the board's devicetree. The host is the node of the alias `sdhc0`, with its
`cd-gpios` (and, where that names a debounce filter, the filter's `input-gpios`), `bus-width` and
`max-bus-freq`, and the files are read from the disk node below it, by its `disk-name`. The
expected dividers of the two PLLs are the `clock-div`, `fb-div`, `post-div1` and `post-div2` of
the nodes `pll_sys` and `pll_usb`, and the crystal's frequency is the `clock-frequency` of
`xosc`. The LED is `pwm-led0`, red, and `pwm-led1`, green.

## The lines

The console is UART0 at 115200 baud, as the board sets it. A pass prints its lines in the order
below. A step that fails is printed, and the pass goes on where it can.

### Start

```text
sd_card: build=<version> host=<node> host_ready=<0|1> uptime_us=<n>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `host` | The name of the SD host's node |
| `host_ready` | `1` when the host's driver has started. A host that is not ready would read as a missing card: the pass then gives the pads and the clocks and no step of its own with the card, and the result fails with `host` among its steps |
| `uptime_us` | The system timer when the line is formed, in microseconds since it started, early in the kernel's start |

### Card detect

```text
sd_card: step=cd present=<0|1> tight_low=<n> tight_high=<n> tight_us=<n> slow_low=<n> slow_high=<n> slow_us=<n> cd=<pass|fail>
```

`present` is the host's own reading: the logical value of the card detect. On this board the
host's `cd-gpios` names a debounce filter (`plugnpwn,gpio-debounce`), so the host sees a change
of the card detect only once it has held for the filter's `debounce-ms`, 5 ms. Then the image
reads the card detect's own pin raw, as the host's start configured it, without configuring it
again: where `cd-gpios` names such a filter, the pin of the filter's `input-gpios`, which the
filter configured when the host configured the filter's pin, and otherwise the pin of
`cd-gpios`. The filter's own pin is not sampled: it gives the debounced level, and a read of it
that finds the line changed can wait up to the debounce time and about a millisecond more. The
pin is read `CONFIG_BRINGUP_SD_CARD_CD_SAMPLES` times in a tight loop (`tight_`), then
100 times one millisecond apart (`slow_`). Each sampling gives how many reads found the pin low
and how many high, and the time it took in microseconds; a read that fails counts as neither,
and if the pin's GPIO port is not ready nothing is read. A line that is not steady at the start
shows here. `cd=pass` when every read found the same level and that level agrees with `present`
by the active level of the pin's flags: on this board the pin reads low while a card is in the
socket, and high, through its pad's pull-up, without one. The filter's driver has run in
emulation only.

### Pads

```text
sd_card: step=pads at=<start|init|read|release> gpio<n>=0x<hex> ... pads=<pass|fail>
```

The register of each pad of `checked-pads`, raw, by its GPIO number and in the order of the
numbers. `pads=pass` when every pad holds the expected drive strength and slew rate, every pad
of `pull-up-pads` has its pull-up on and its pull-down off, and every pad of `no-pull-pads` has
neither. The pads are read before the card is touched (`start`), after the initialisation
(`init`), after the reads (`read`) and after the release (`release`), as far as the pass goes.

### Clocks

```text
sd_card: step=clocks xosc_hz=<Hz> sys_refdiv=<n> sys_fbdiv=<n> sys_postdiv1=<n> sys_postdiv2=<n> sys_lock=<0|1> sys_vco_hz=<Hz> sys_out_hz=<Hz> sys_differs=<names> usb_refdiv=<n> ... usb_differs=<names> clk_sys_hz=<Hz> clocks=<pass|fail>
```

| Field | Content |
|---|---|
| `xosc_hz` | The crystal's frequency, from devicetree |
| `sys_`, `usb_` | The system PLL and the USB PLL: the reference divider, the feedback divider and the two post dividers as the chip holds them, and the lock bit |
| `_vco_hz`, `_out_hz` | The VCO and output frequencies, computed from those dividers and the crystal's frequency; 0 when a divider that they need reads 0 |
| `_differs` | The dividers that differ from the PLL node's values in devicetree, joined by `+`; `none` when all four are equal |
| `clk_sys_hz` | The system clock's rate as the clock driver reports it; `n/a` when the driver is not ready or gives no rate. The driver computes it from the same registers, so it checks the arithmetic and measures nothing; it is not judged |

`clocks=pass` when both PLLs are locked and hold the four dividers of their nodes.

### Without a card

```text
sd_card: step=no_card
```

The host reports no card: none of the card's steps follows. With the files first (see "The
files first"), their line has come before.

### Initialisation

```text
sd_card: step=init ret=<errno> time_us=<n>
sd_card: step=card type=<type> blocks=<n> block_size=<n> ocr=0x<hex> sd_version=<version> bus_width=<n> clock_hz=<Hz> timing=<timing> signal_voltage=<V> init=<pass|fail>
```

`sd_init()` on a card structure of the image, with its return value and its time. The card's
line comes only when the call returned 0. Otherwise the first line ends in `init=fail`, and as
the card structure is then not valid, no read and no release follow; the pads are read once
more (`at=init`), and the files are read as in any pass with a card.

| Field | Content |
|---|---|
| `type` | The SD stack's card type: `sdmmc`, `sdio`, `combo` or `mmc` |
| `blocks`, `block_size` | The card's size in blocks, and the block size in bytes |
| `ocr` | The card's OCR, raw |
| `sd_version` | The version of the SD specification that the card reports: `1.0`, `1.1`, `2.0` or `3.0` |
| `bus_width`, `clock_hz`, `timing`, `signal_voltage` | What the stack gave the host for this card: the data lines, the bus clock in Hz, the timing (`legacy` is Default Speed) and the signalling voltage in volts |

A value that the image has no name for prints as `other`. `init=pass` when the bus width is the
host node's `bus-width`; the clock is above neither the node's `max-bus-freq` nor 25 MHz, the
limit of the legacy timing, which the SD specification sets and not the board (`SD_CLOCK_25MHZ`
of the stack's header); the timing is legacy; and the signalling voltage is 3.3 V.

### Reads

```text
sd_card: step=read block=0 ret=<errno> time_us=<n>
sd_card: step=read pass=1 blocks=<n> ret=<errno> time_us=<n> kib_s=<n> crc32=0x<hex>
sd_card: step=read pass=2 blocks=<n> ret=<errno> time_us=<n> kib_s=<n> crc32=0x<hex> read=<pass|fail>
```

Block 0 alone, then the run of blocks from block 0 twice, in calls of eight blocks into one
buffer. A pass stops at its first failed call: `blocks` is what it read, and `ret` the return
value of its last call. `time_us` is the time of the read calls alone, and `kib_s` the rate
that follows from it, in KiB per second; the CRC-32 of the blocks read is computed between the
calls and is not part of the time. A card whose blocks are not of 512 bytes is not read: each
call then returns `-ENOTSUP`. `read=pass` when every call returned 0 and the two passes give
the same CRC. The content itself is not judged: the card is the user's.

### Release

```text
sd_card: step=release ret=<errno>
```

The pads' reading `at=read` comes before it, and the reading `at=release` after it. The release
is `sdmmc_ioctl()` with `DISK_IOCTL_CTRL_DEINIT` on the image's card structure, which is not
used again. Its return value is printed and not judged.

### The files

```text
sd_card: step=files file_status=<status> file_len=<n> head_status=<status> head_len=<n> time_us=<n> uptime_us=<n>
```

The read of the application's start, with its call, `pnp_card_read_with_head()`: in one session
with the card, the file of `CONFIG_BRINGUP_SD_CARD_FILE_NAME` whole and at most
`CONFIG_BRINGUP_SD_CARD_HEAD_SIZE` bytes from the start of the file of
`CONFIG_BRINGUP_SD_CARD_HEAD_NAME`, both at the root of the card's FAT volume. The disk is the
one below the host, by its `disk-name`, `SD` on this board; the volume's mount point is formed
from it as FAT names its volumes, `/SD:`, and the paths are `/SD:/<name>`. The application uses
the same strings. The session initialises the card's disk, which initialises the card anew,
mounts the volume read-only, reads the two files, unmounts the volume and releases the disk.
Where a card that is there fails that initialisation in less than
`CONFIG_PNP_CARD_INIT_RETRY_MS`, the library initialises it once more, as it does in the
application; the image has no log, so no line says that it did, and a second try shows only
in `time_us`, which holds both. The image never uses its own card structure and the library
at the same time: in the default order it is done with its structure before this line, and
with the files first it has not used it yet.

| Field | Content |
|---|---|
| `file_status`, `head_status` | The statuses of the two reads, by the names of the card library's statuses: `ok`, `no_card`, `no_volume`, `no_file`, `bad_file`, `busy`, `full` or `failed` |
| `file_len`, `head_len` | The bytes read: the file's length, and the bytes of the head; 0 unless the status is `ok` |
| `time_us` | The time of the call: the whole session, a second try of the card's initialisation included |
| `uptime_us` | The system timer at the end of the call, in microseconds since it started, early in the kernel's start |

Nothing is interpreted. A card without a FAT volume or without the files is a result and not a
failure: the line has no verdict.

### Result

```text
sd_card: step=result stack_main=<bytes> result=<pass|no_card|fail> steps=<names>
```

`stack_main` is the number of bytes of the main thread's stack that were never used, of its
2048, at the end of the pass, or `n/a` when the kernel gives no figure. The main thread runs
the drivers that start after the kernel, the image's own session with the card and the
library's: what it used, 2048 bytes less this figure, is an upper bound of what the
application's card thread needs for the same work.

`result=pass` when every verdict passed and a card was read; `result=no_card` when the host
reports no card and every verdict that was made passed; otherwise `result=fail`, with `steps`,
which comes only then: the failed steps' names joined by `+`, from `host`, `cd`, `pads_start`,
`clocks`, `init`, `pads_init`, `read`, `pads_read` and `pads_release`. The files have no
verdict.

## The LED

After the result, one colour at a time: green steady on a pass, green blinking once a second
without a card, red steady on a failure. If the LED cannot be driven, the image prints
`sd_card: led_error=<negative errno>` once and drives it no further.

## The times

- The times are those of this card in this socket: another card gives others. The SD stack
  runs with the application's data time-out, so a card that would run out of time in the
  product runs out of it here as well.
- On this board the host deselects the card once the bus has been idle for 10 ms
  (`CONFIG_SDHC_RPI_PICO_PIO_CARD_RELEASE_DELAY_MS`) and selects it again before the next
  command, so a time measured after a longer pause includes that selection. The console makes
  such pauses: at 115200 baud a line takes milliseconds to leave. The read of block 0 follows
  the initialisation's lines and a pads line, so its time includes a selection.
- The files' time is the whole session: the disk's initialisation with the card's, made a
  second time where the library tried once more, the mount, the two reads, the unmount and the
  release.

## Who writes the pads

Every writer of these pads acts before `main()`. The clock driver's start resets the pad bank.
The SD host's start sets the pads of its pin control state, 17, 18 and 20 to 23, and the card
detect's pull: it configures the pin of its `cd-gpios`, the debounce filter's, and the filter
configures the card detect's pin through the GPIO driver with the flags of its `input-gpios`.
The PWM driver's start sets 24 and 25. At run time the host moves only the PIO's pins and writes
no pad. The four readings are therefore expected to be equal.

On the card detect's pad and on the LED's two pads, the expected drive strength and slew rate
are also the values after reset: a pass there shows that nothing raised them, and not that pin
control ran. The pulls that are judged differ from those after reset, so their pass shows that
the host's start applied them.

## What the read-back shows

The pads and the PLLs are read from the chip's registers, and the SD clock from the stack's
card structure. Together they show what the board's files and the drivers that this image
shares with the application's (clock control, pin control, the SD host) leave in the chip, and
the clock that the stack asked the host for. They do not show what another image holds: that
the application's image has the same values follows from that image's own build, its final
devicetree and configuration, and not from a pass of this image.

## The files first

With `CONFIG_BRINGUP_SD_CARD_FILE_FIRST=y` the files' line comes directly after the start line,
as the application's start reads the card, and the rest of the pass follows. Two things differ
then. The pads' first reading (`at=start`) comes after a card session, which has started the
disk, mounted the volume and released the disk. And without a card the files' line has already
come and reported it, before `step=no_card`.

The files' `uptime_us` is then the time from the kernel's start to the end of the card session:
the files in memory, then the unmount and the release. The application's own work before its
read is not in it, and the start line is. The start line's `uptime_us` ties both to the time
from power: a logic analyser on the bus supply and on the console's transmit line gives the
time from the supply to the start line's first byte, which leaves at that uptime. That time,
less the start line's `uptime_us`, plus the files' `uptime_us`, is the time from the supply to
the end of the card session.

## What to look at

With a card:

- `host_ready=1`, then `cd=pass` with `present=1` and, on this board, every read low.
- Four `pads` lines with the same registers, each with `pads=pass`.
- `clocks=pass`: `sys_differs=none` and `usb_differs=none`, both locks at 1, and `clk_sys_hz`
  equal to `sys_out_hz`, as on this board the system clock is the system PLL's output
  undivided.
- `init=pass` with `ret=0`, and on the card's line the values that the verdict asks for.
- Every read with `ret=0`, the two CRCs equal, and `read=pass`.
- `step=release ret=0`.
- The files' line, with the statuses that the card's content gives.
- `result=pass`, and the LED green.

Without a card: `present=0` with every read high, the pads and the clocks as above,
`step=no_card`, `result=no_card`, and the LED blinking green.
