<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# USB drive

The product's drive function alone, over the card. The device library presents the mass
storage class's one logical unit, as the firmware under `app/` does, on a disk of the image,
the counting disk, which passes every call of the class on to the card's disk and counts and
times the reads, the writes and the syncs. The card is initialised once at the start and stays
with the host. For the bench: a continuous copy, for a thermal run, the card's current and the
SD signals under traffic; the drive's throughput; the longest write and sync calls; the
longest gap inside one command; the unused stack of the class's thread with the SD stack below
it. The class's buffer is 4096 bytes, as in the product, or 512 bytes for the comparison.

The firmware puts its front disk between the class and the card. The front disk reports no
sector counts and no call times, so this image leaves it out and puts the counting disk there
instead. The firmware also connects to the host before its device stack starts, but this image
connects when the stack starts, after the card's initialisation, so the time from power to the
connection is not the product's.

The image is a bring-up tool, not a release. It stays on the bench and is never handed on:
its default identifiers forbid anything else (see "The identifiers").

## Building

In the repository, with the virtual environment of the workspace active:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/usb_drive bringup/usb_drive
west build -b plugnpwn/rp2350a/m33_0 -d build/usb_drive_512 bringup/usb_drive --extra-conf buffer_512.conf
```

The second build sets the class's buffer to 512 bytes. The image to program is
`zephyr/zephyr.uf2` in the build directory. Its options, given after `--` as
`-D<option>=<value>`:

| Option | Default | Effect |
|---|---|---|
| `CONFIG_BRINGUP_USB_VID`, `CONFIG_BRINGUP_USB_PID` | `0x1209`, `0x0001` | The vendor and product ID |
| `CONFIG_BRINGUP_USB_DRIVE_CARD` | `SD` | The disk behind the counting disk: the card's disk, as the board names it |
| `CONFIG_BRINGUP_USB_DRIVE_LED` | `y` | With `n` the image makes no call of the LED, for a current measurement without it. The PWM driver is still in the image: at the start it takes the LED's two pins, and its block stays clocked |
| `CONFIG_BRINGUP_USB_DRIVE_SELF_TEST` | `n` | The self-test of the counting disk; it exists only where a RAM disk takes the card's place |

An extra configuration file or a `-D` option stays in the cache of its build directory until a
pristine build, so a variant gets a directory of its own.

Without a board, the image runs in QEMU on Zephyr's virtual USB controllers, with a RAM disk
of 32 sectors of 512 bytes in the card's place, under the card's name. Its files under
`boards/` declare both for `qemu_cortex_m3` as test set-up, and switch the self-test on. No
host enumerates the device there: the run shows the start, the card, the self-test and the
presentation's return values, and no LED. QEMU runs until it is stopped (Ctrl-a, then x).
`west twister -T bringup/usb_drive --integration` builds the image with either buffer for the
board and for QEMU, and runs the two QEMU builds.

```sh
west build -b qemu_cortex_m3 -d build/usb_drive_qemu bringup/usb_drive
west build -d build/usb_drive_qemu -t run
```

## What the host sees

`lsusb -v` on Linux, System Information on macOS and USBView on Windows must show:

| Field | Value |
|---|---|
| `idVendor`, `idProduct` | `0x1209`, `0x0001` (the options above) |
| `bcdDevice` | The device stack's own release number, from the version of Zephyr |
| `bDeviceClass`, `bDeviceSubClass`, `bDeviceProtocol` | 0, 0, 0: the interface describes the function |
| Manufacturer string | `PlugnPwn` |
| Product string | `PlugnPwn bring-up drive` |
| Serial number | `000000000001`, the same on every board: a device with the drive needs one, and one board at a time is on a host |
| Configurations | one, full speed: bus powered, no remote wake-up, `MaxPower` 200 mA |
| Function | Mass storage, bulk-only transport, SCSI transparent command set, one logical unit |
| INQUIRY | Vendor `PlugnPwn`, product `Bring-up drive`, revision `1.0`: the major and minor version of the image's `VERSION` file |

The host sees the card's own volume: the image formats nothing and adds nothing.

## The identifiers

The defaults, 1209:0001, are a test pair of pid.codes. The pair is for private, in-house
testing. It is not unique: another device on the same host may carry it. It must never be on
a device that is sold, given away or manufactured. The product's own identifiers never appear
in this image, nor do those of the Zephyr samples, which belong to the Zephyr project.

## The lines

The console is UART0 at 115200 baud, as the board sets it. At the start:

```text
usb_drive: build=<version> id=<vid>:<pid> buffer=<bytes> card=<disk>
usb_drive: card_init=<err> init_ms=<ms> sectors=<n> sector_size=<bytes>
usb_drive: init=<err> present=<err>
```

| Field | Content |
|---|---|
| `build` | The commit that was built, as `git describe` names it; where that gives no text, as outside a git repository, the version of the image's `VERSION` file |
| `id` | The identifiers that the build carries |
| `buffer` | The class's buffer in bytes: 4096, or 512 with `buffer_512.conf` |
| `card` | The disk behind the counting disk |
| `card_init` | 0, or the error of `disk_access_init()` on the card's disk: -19 (`-ENODEV`) when the board reports no card, -22 (`-EINVAL`) when no disk has that name |
| `init_ms` | The time of that call, the card's initialisation by the SD stack, in whole milliseconds of the system uptime |
| `sectors`, `sector_size` | The card's size, as its disk reports it; 0 when the card did not initialise |
| `init` | 0, or the error of the first step that failed: the counting disk's registration, then `pnp_usb_device_init()`. -140 (`-ECANCELED`) when the card did not initialise: then nothing is presented |
| `present` | 0, or the error of `pnp_usb_device_present()` with the drive alone; -140 when it was not called |

Then one line per bus event:

```text
usb_drive: event=<name> uptime_ms=<ms> dropped=<n>
```

| Field | Content |
|---|---|
| `event` | `vbus_ready`, `vbus_removed`, `resume`, `suspend`, `reset`, `configuration`, `udc_error` (an error of the controller driver), `stack_error` (an error of the USB stack), or `other` for a type that the image does not name |
| `uptime_ms` | The system uptime when the USB stack handed the event to the image |
| `dropped` | Events that came while the image's queue was full, since the start |

Once a second, and only when a count has changed since the last second, two lines:

```text
usb_drive: t_ms=<ms> configured=<0|1> suspended=<0|1> cmds=<n> rw_cmds=<n> reads=<n> read_sectors=<n> writes=<n> write_sectors=<n> write_min=<n> write_max=<n> syncs=<n> errors=<n>
usb_drive: read_max_us=<us> write_max_us=<us> sync_max_us=<us> gap_max_us=<us> read_kib_s=<n> write_kib_s=<n> stack_msc=<bytes|n/a> stack_sysworkq=<bytes>
```

| Field | Content |
|---|---|
| `t_ms` | The system uptime of the two lines |
| `configured`, `suspended` | 1 while the host has configured the device; 1 while the USB stack reports the bus suspended |
| `cmds`, `rw_cmds` | The command blocks that the host has sent to the drive since the start, of every kind, and of those the READ (10) and WRITE (10) |
| `reads`, `read_sectors` | The read calls of the class and the sectors that they asked for |
| `writes`, `write_sectors` | The write calls and their sectors |
| `write_min`, `write_max` | The fewest and the most sectors of one write call; 0 before the first |
| `syncs` | The sync calls: the class synchronises the disk after the last write call of each WRITE (10) |
| `errors` | The calls that the card's disk answered with an error, of every kind: a read, a write or a sync, and also a status that is not ready or a failed size query |
| `read_max_us`, `write_max_us`, `sync_max_us` | The longest read, write and sync call since the start, in microseconds |
| `gap_max_us` | The longest gap since the start, in microseconds (see below) |
| `read_kib_s`, `write_kib_s` | The sectors that the read and the write calls moved since the last report, about a second, in KiB per second |
| `stack_msc` | The unused bytes of the stack of the class's thread; `n/a` before the first command block, in which the image finds the thread |
| `stack_sysworkq` | The unused bytes of the stack of the system work queue, which runs the image's listener of the bus events and the SD host's release of the card |

The class's stack figure includes the counting disk's frames and the SD stack below them. In
the product the front disk lies between the class and the card instead, and its frames are not
in this figure.

The counts are the image's from the start, or in QEMU from the end of the self-test; `cmds`
and `rw_cmds` are the device library's, from the start.

## The LED

| State | LED |
|---|---|
| Configured by the host, and the bus not suspended | green |
| Not configured, or suspended | dark |
| After an error | red, until the next start |

An error is a card that did not initialise, a presentation that failed, or a call that was
counted in `errors`. The two colours are never lit together. The LED is at full duty or off,
never dimmed: a constant level adds no switching to a measurement. With
`CONFIG_BRINGUP_USB_DRIVE_LED=n` the image makes no call of the LED; if the LED cannot be
driven, the image stops driving it and the lines go on.

## The self-test

No host enumerates the device in QEMU, so nothing there would call the counting disk. The
self-test, `CONFIG_BRINGUP_USB_DRIVE_SELF_TEST`, does it instead, between the card's line and
the presentation. Through the disk layer, by the counting disk's name, as the class calls it,
it reads the first eight sectors, reads the first sector alone, writes the first eight
sectors, writes the first sector alone and synchronises the disk. Its other calls are not
counted: it asks the counting disk for the two sizes, and it writes and reads the card's disk
by its own name. They check that the counting disk passes the size queries, the reads and the
writes on to the card's disk:

- The sector count and the sector size that the counting disk reports are those of the card's
  line.
- Before the reads, a first pattern is written to the card's first eight sectors. The read of
  eight sectors through the counting disk must give that pattern, and the read of one sector
  its first sector; the part of the buffer that each read fills is cleared before it.
- The write of eight sectors carries a second pattern, and the write of one sector a third. A
  read of the card's first eight sectors must then give the third pattern in the first sector
  and the second in the other seven.

The patterns differ from sector to sector and from each other, and none is all zeros, so a
call that reaches another sector, or none, does not compare equal. A sync changes nothing on a
RAM disk, so the self-test counts it but cannot tell whether it reached the disk. One line
follows:

```text
usb_drive: self_test=<pass|fail> reads=<n> read_sectors=<n> writes=<n> write_sectors=<n> write_min=<n> write_max=<n> syncs=<n> errors=<n> data=<ok|bad>
```

`data` is `ok` when every comparison held, and `bad` otherwise, also when a call of the card's
disk failed. `pass` takes two reads of nine sectors, two writes of nine sectors, the smallest
write 1 and the largest 8, one sync, no error and `data=ok`. A disk whose sectors are not of
512 bytes, or that has fewer than eight, gets none of these calls, and the line gives `fail`
and `data=bad`. Then the image sets the counts to zero. The self-test overwrites the first
eight sectors of the disk, so it exists only where a RAM disk takes the card's place: on a
board the image never writes to the card by itself.

## What the image changes

It writes to the card only what the host writes. A copy overwrites what the card holds where
the host writes: the file's sectors, and the volume's tables and directories. Use a card whose
content may be lost.

Besides that and the LED, only what the drivers do at the start: the SD host takes its pins
and the card's bus, the PWM driver the LED's two pins, and the USB controller's driver enables
the device as on the page of [`usb_device`](../usb_device/README.md). Beyond that, the image
writes no flash and changes no clock, pad or power register.

## What to look at

- The start: the buffer and the card that the build should carry; `card_init=0` with the
  card's size; `init=0 present=0`.
- The enumeration: the `reset` and `configuration` lines, the green LED, and `cmds` growing as
  the host reads the volume.
- A copy from the host. Make a file, copy it to the card's volume and let the host write it
  out:

  ```sh
  dd if=/dev/urandom of=blob.bin bs=1048576 count=64
  cp blob.bin /media/$USER/<volume>/ && sync    # Linux
  cp blob.bin /Volumes/<volume>/ && sync        # macOS
  ```

  For a continuous copy, as for a thermal run, repeat the copy in a loop. Each repetition
  overwrites the file on the card.
- `write_min` and `write_max`, which show what the buffer does to the card. The class makes
  one write call per buffer it receives. With 4096 bytes a call has up to eight sectors, and
  the SD stack writes a call of more than one sector with one multi-block write command; the
  smallest calls are the host's own short writes, such as those of the volume's tables. With
  512 bytes every call is one sector, a single-block write command, and `write_max` is 1.
- `write_max_us` and `sync_max_us`. The SD stack waits in these calls until the card is no
  longer busy, so the longest calls include the card's busy time and bound it from above.
  The board's SD host releases the card ten milliseconds after the last request, and selects
  it again before the next command: a call that comes after a pause also includes that
  selection.
- `gap_max_us`: the longest time from the end of one read or write call to the start of the
  next inside one command, where the class transfers one buffer on the bus between two disk
  calls. A gap that spans a new command block is not counted.
- `read_kib_s` and `write_kib_s` during a copy: the drive's throughput with this buffer.
- `stack_msc` and `stack_sysworkq` after a long copy: the margin of the two stacks.
- `errors=0` on every count line and on the self-test's line, and `dropped=0` on every event
  line.
