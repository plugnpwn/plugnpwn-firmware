<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# PlugnPwn firmware

Firmware for PlugnPwn, a USB device for authorised security testing, education and
automation. The device is designed to run payloads written in PnP Script:
[PlugnPwn Studio][studio] compiles a script into a file named `inject.bin`, the file goes
on the device's microSD card, and the firmware runs it when the device is plugged into a
computer. So far it runs a payload as a keyboard, as a drive on the microSD card or as
both, and only in emulation: see [State](#state).

The firmware is built on the [Zephyr RTOS][zephyr].

## State

Early development: there is no release, and the application has not run on the device yet.

The repository was started from Zephyr's [example application][example-application], whose
example code it no longer holds. The application is what the build command below builds. It
connects the device to the USB host at once. After a power-on it reads `inject.bin` from the
microSD card meanwhile, and runs the payload as what it asks for: a keyboard, a drive
through which the host reads and writes the card, or both, with the ids and strings that the
payload gives or default ones, or nothing on the bus. A payload that does not choose first
runs as a default keyboard. Before the drive leaves the bus, the application waits, for a
limited time, for a pause in the host's reads and writes. Every other start, such as one
after a reset by the watchdog, after a fatal error or after a restart during a write to the
card, which the chip can report as a power-on, an error of the start, a payload that fails
at its first choice, a host that never configures what the device presents, and the
button's default action, described below, arm the device: no payload runs until the power
goes, and the device presents the drive alone with the default ids and strings, with the
card lent to the host whenever it can be. The
application recognises a restart during a write to the card by a record that it keeps in
RAM, and so only where the RAM keeps its content through that restart: elsewhere such a
start is a power-on like any other, and the application runs the payload that it finds on
the card. The status LED shows each stage.
A payload reads how many requests for the configuration descriptor the host has made since
the device started, and can set that count, which then goes on from the value set, up to
65535.
It uses the libraries below. It has run only in emulation, in QEMU on
Zephyr's virtual USB controllers against a disk in RAM. It builds for the device's board but
has not run there. Later steps add the payload features that the application does not cover
yet, and at each step this section will say what works and whether it ran on the device or
only in emulation.

The payload can hide its file on the card and restore it: the application then removes
`inject.bin`, or writes the payload back with its variables as they stand at that statement,
or as they stand at the write when the payload is too long to keep a copy of them. It writes
to the card only while a host has the device configured and the bus is not suspended, and
only while the host does not have the card: a statement's write at once when it can, and
otherwise as soon as it can, before the host gets the card again. When the host has the
card, the application takes the drive off the bus for the write and presents it again. The
write of a statement made while the host has the card, but the bus is suspended or the
device is not configured, waits until the drive leaves the bus: at a later attack mode
statement of the payload or of its button handler, also after the payload's end, or when the
device arms. The leave makes it while a host has the device configured and the bus is not
suspended; otherwise the first look that finds the set presented next configured, with the
bus awake, makes it, before the host gets the card again. Arming keeps the drive alone with
the default ids and strings on the bus where it is presented: under it the drive leaves the
bus for a statement's waiting write and comes back while a host has the device configured
and the bus is not suspended, and otherwise that write is dropped and the host keeps the
drive. A statement's write that waits while no set is on the bus is made once a later attack
mode statement, the button's handler or arming presents a set and a host configures it with
the bus awake. A statement's write still waiting when the power goes is lost. A write that
fails is not made again. An armed device with a write pending lends the card only after the
write.

While a host has a set with the drive configured, the application counts down the host's
activity on the drive: from the storage time-out, 1000 ms unless the payload sets another,
at the configuration, at each command of the host and at each piece of data that a read or
write moves. The status LED shows red while time is left and green once it has run out, and
blinks red and green for 200 ms from each read or write and from each of its pieces of data,
below the indications of a higher rank and unless the payload hides these with its storage
flags; an armed device shows them as well. A payload reads the time left and whether the
countdown runs with time left, and can write the time-out, which also sets the time left.

A press of the device's button counts unless it comes within the cooldown, 1000 ms unless
the payload sets another, of the last press that counted. A press that counts sets the
payload's press variable, which keeps its value until the payload writes it. A press that
counts while the payload or its button handler waits for the button ends that wait, also
while the payload has the button disabled, and does nothing more. Otherwise, while the
payload has the button enabled, the press runs the payload's button handler, also after the
payload's end, or arms the device, the button's default action: it arms while the variable
that a handler's definition sets, and that the payload can write, is 0, and once the payload
has ended with a fault. A press for the handler has no further effect while the handler runs
or waits to run already, or where the payload set that variable without a definition. A
payload can disable the button and enable it again. An armed device takes no press.

A payload reads the host's lock keys, Caps Lock, Num Lock and Scroll Lock, as the host
reported them to the set presented, their saved state, and whether the host has reported
them since the device started. Until the host's first report to a set, and again from the
moment a set leaves the bus until the host's first report to the next one, the three read as
off, also for a restore, which then compares the saved state with three locks off. The
host's first report since the device started saves the state, unless the payload has saved
it before. The payload's save copies the state to the saved state, also before the host's
first report, and its restore strikes the key of each lock whose state differs from the
saved one. A payload waits for a lock key to go on, to go off or to change, for a press of
the button, for the host's next command to the drive and for the end of its activity there;
a wait for the end passes at once while the host is inactive. The host's first report to a
set is no change of a lock, and a change or a press during the statements before the wait,
or a press within the cooldown, ends no wait. While the payload waits for anything but the
button, a press can run its button handler, and an event of the wait during the handler ends
the wait once the handler is over.

Every draw of a payload, a random value or, while the payload has jitter on, the pause after
each release of keys, comes from one sequence of seeded pseudo-random numbers, those of the
library under `lib/prng/` described below. At a power-on the application reads the first
bytes of `seed.bin` at the root of the card, up to 64, in the same read as `inject.bin`, and
seeds the sequence with them before the payload's first statement: the same file replays the
same draws, on every device, and a restart of the payload goes on with the sequence. A
payload reads the seed's first two bytes as a number, the first as the low byte, or the one
byte of a seed of one byte. Without those bytes, because the card has no `seed.bin`, an empty
one or one that cannot be read, the payload's first use of the sequence, a draw or a read of
the seed, makes a seed of 16 bytes from the board's entropy source, or from the clocks should
that fail. Where the card had no `seed.bin`, or an empty one, the application writes that
seed to `seed.bin`, so that the next start replays it: once a host has the device configured
and the bus is not suspended, while the host does not have the card and the keyboard's last
report, if any, let every key go. Directly before the write it reads one byte of `seed.bin`,
and gives the write up where the file holds a byte or the read fails otherwise than finding
no file, so the write never replaces a seed. Nothing waits until that write can be made: no
lend of the drive waits for it, and where the host has the card the write waits until the
application has it back. Once begun, the read and the write hold the payload until they are
done. A hide of the payload's file gives that write up until a restore, and arming gives it
up unless a leave of a set that arming makes has made it. A `seed.bin` that the start could
not read is left alone until the power goes. A hide and a restore of the payload's file take
`seed.bin` along where the seed is the file's, read from it or written to it: the restore
writes the seed that the application holds, the first 64 bytes of a longer file.

A payload appends bytes to `loot.bin` at the root of the card in two ways. Its exfil
statement appends the value's two bytes, the low byte first. While the payload's
`$_EXFIL_MODE_ENABLED` is not 0, the application also captures the host's lock-key changes
into the same buffer: a change of Caps Lock is a 0 bit and a change of Num Lock a 1 bit,
packed from the most significant bit of a byte down, and a change of Scroll Lock gives no
bit. The first report of a host to a set gives no bit, as the state was not known before.
The buffer holds `CONFIG_PNP_LOOT_BUFFER_SIZE` bytes, 4096 unless the configuration sets
another; bytes that arrive while it is full are dropped and counted, and the number dropped
is logged at the next write; bytes still in the buffer when the power goes are lost. The
pending bytes are appended to `loot.bin` while a host has
the device configured, the bus is not suspended and the host does not have the card: at the
card writer's own points, when the buffer is at least half full, when its oldest byte is
`CONFIG_PNP_LOOT_FLUSH_MS` old (1000 ms unless set), when a capture has ended, and when the
drive is owed a lend. When the capture ends with no byte pending nothing is written, and a
write that fails is logged and its bytes are dropped. Under a lent drive the end of a
capture, or a buffer that the capture fills, takes the drive off the bus for the write and
presents it again; a capture that goes on across that write loses the lock-key changes the
host makes while the device is off the bus and the first report after it, and the run loop
takes a buffer that the capture fills before its next step. A capture left on at the payload's end
goes on capturing, and arming ends it in memory: the write at arming carries or drops the
pending bytes as it does any pending write. Each captured bit opens a twelfth status LED
category, exfiltrating, a green blink at 10 Hz behind the `$_EXFIL_LEDS_ENABLED` flag,
closed 200 ms after the last bit and at arming; the exfil statement and the end of a
capture do not open it.

So far the repository has the board definition of the device, `plugnpwn/rp2350a/m33_0`
(see [its page](boards/plugnpwn/plugnpwn/README.md)). The application builds for it but has
not run on the device.

It also has bring-up images, small applications for the first power-up of the board, under
`bringup/` (see [their page](bringup/README.md)). They build; `boot_marker` and `led_test`
have run on the device, the others have not.

The virtual machine that runs payloads is a library under `lib/vm/`.
[Its page](lib/vm/README.md) says what it executes so far and how it is tested. It has not
run on the device.

It also has a driver for the button on the flash chip-select pad, the BOOTSEL button of the
Raspberry Pi Pico 2, under `drivers/input/`, which reports each press and release as a key
event. Its logic is tested in emulation, against a scripted button. The board describes the
device's button with it, as the key `INPUT_KEY_0`. The driver builds; it has not run on the
device.

The driver for the device's SD host controller, which runs the native SD bus on the RP2350's
PIO and DMA, is part of the Zephyr tree that the manifest pins, with its binding and its
tests. Its own tests run in emulation, against models of the bus and of a card, and CI runs
them from that tree as well, with builds of the driver for the Raspberry Pi Pico 2 and the
Raspberry Pi Pico. The board describes the device's microSD socket with it. Built from that
tree for the device's board, Zephyr's generic tests of the SD host interface, of the SD stack
and of disk access have passed on the device with a microSD card.

A GPIO driver under `drivers/gpio/` presents the debounced level of another GPIO line as a
line of its own: a change of the line counts only once it has held for the node's debounce
time, which a read from a caller that can sleep confirms by sampling the line a millisecond
or more apart. The board reads the socket's card detect through it, so the SD host, and every
reader of the card's presence that asks the host, see a change of the card detect only once
it has held for 5 ms. The driver is tested in emulation, against two lines of an emulated
GPIO controller and a line of the test's own that counts its reads. It builds for the device
and has not run on it: the tests on the device that the paragraph above names were run before
the board read its card detect through it.

A library under `lib/card/` reads one file whole from the FAT volume of the microSD card,
or the first bytes of a file into a buffer of the caller, or one file whole and the first
bytes of another in one call, in one session of the card for both. It writes a file whole
or adds to its end, and removes a file. Each session initialises the card, and a card that
is there and fails its initialisation in less than `CONFIG_PNP_CARD_INIT_RETRY_MS` gets a
second try from its reset command. Two faults end an initialisation with the same error, and
only the time tells them apart: a command that fails its check ends it at once, unless it is
one that the SD stack repeats itself, while a card that never becomes ready takes the SD
stack's whole wait of about ten seconds, which a second try would double. A card that
reports no medium gets no second try. A read mounts the volume read-only; a write
or a removal mounts it without formatting, and the library never formats the card or sets its
label. The card has one owner at a time: each call holds it for its duration, and an owner
outside the library can hold it too. It has run only in emulation, in QEMU against a disk in
RAM. It builds for the device's board but has not run there.

A library under `lib/drive/` registers a disk that stands in front of the card's disk, for a
logical unit of Zephyr's USB mass-storage class to name, such as the drive function of
`lib/usb_device/`; the application lends the card to the host through it for each
presentation of the drive. A lend initialises the card as a session of the card library
does, second try included. Lent, the disk passes reads and writes to the card's sectors as
they are; withdrawn, it reports no medium. While the card is lent, every call of the card
library finds it busy. The library never mounts the card. Its tests call the disk as the
mass-storage class does, and also run it under the drive function with the test as the USB
host on Zephyr's virtual USB controllers; they have run only in QEMU against a disk in RAM.
It builds for the device's board, under the drive function as well, but has not run there.

A library under `lib/prng/` gives seeded pseudo-random numbers: a seed of any length fixes
the whole sequence, the same on every device, and a draw below a bound gives each result
with the same chance. It is not for keys or secrets. The application draws a payload's random
values and jitter pauses from it. It has run only in emulation, in QEMU. It builds for the
device's board but has not run there.

A library under `lib/status_led/` drives the device's two-colour LED. It shows the colour
that a payload sets, under ranked indications with blink patterns, and it never lights
both colours at once. It has run only in emulation, in QEMU. It builds for the device's
board but has not run there.

A library under `lib/supervisor/` reads the cause of the latest start from the chip's reset
records, can arm the hardware watchdog and feed it from a thread of its own, and restarts
the device through the chip's boot ROM once the device's button has been released and, where
the library samples the button's line directly, a last sample of the line reads released: a
restart with the button held would start the USB boot loader. As an option it also restarts
the device after a fatal error, so that the next start reads as a start after a fault. It
then takes the device off the USB bus at once, so that the host does not keep the keyboard's
last keys down, reads the button's line itself and restarts once the line has read released
across the settle time. It restarts at once without a chosen button, after a fault before
the library's start-up, with a button that failed to start and where the line gives no
direct sample, and without a release run after 20 samples that could not be taken with no
pressed sample between them. Its wait feeds the watchdog once as it starts and then at every
sample that reads pressed. A fatal error in a start after a fault halts the device, and only
the watchdog, when it is armed, restarts it; where the library samples the line, a button
that reads pressed in that halt holds the reset back until a whole timeout after the last
pressed sample. The application arms the watchdog and, outside its debug configuration, uses
the restart after a fatal error. The library has run only in emulation, in QEMU. It builds
for the device's board but has not run there.

A library under `lib/usb_device/` holds the device's one context of the USB device stack and
presents a set of functions to the USB host: the keyboard, a drive, or both, with vendor and
product ids and strings that are set at each presentation. Each presentation starts the
device stack afresh, and a removal takes the device off the bus. The drive is the mass
storage class's one logical unit, on a disk that the image names. The library counts the
commands that the host sends to the drive, the reads and writes among them, and the time
of the latest, tells a listener of each command, and tells a second listener of each piece
of data that a read or write moves; the device's own calls of the disk do not count, and
the application does not read the counts yet. It has run only in emulation, in QEMU on
Zephyr's virtual USB controllers. It builds for the device's board, with the drive as
well, but has not run there.

A library under `lib/usb_early/` connects the device to the USB host before the USB device
stack is initialised. Until then it completes the host's Set Address itself, and any other
request stays unanswered until the stack takes the controller over and answers it. It also
counts the host's requests for the configuration descriptor since the device started,
through every bus reset and presentation; the application reads the count for the payload. It
has run only in emulation, in QEMU on Zephyr's virtual USB controllers. It builds for the
device's board but has not run there.

A library under `lib/usb_keyboard/` is the keyboard function of `lib/usb_device/`: it
presents the device to the USB host as a keyboard. Its vendor and product ids and its strings
are set each time it is presented, and it can be removed and presented again with another
identity. It sends one report at a time and tells whether the host took it or the device
stack cancelled it first, at a bus reset, a new configuration or the keyboard's own
removal. It hands each LED report of the host to a listener, and tells a second listener
each time the keyboard enters or leaves the configuration that the host selected and each
time a report has finished, so that one thread can wait for these together with other
events. It has run only in emulation, in QEMU on Zephyr's virtual USB controllers. It
builds for the device's board but has not run there.

## Building

This is a [west][west] manifest repository: west creates a workspace around it and
downloads Zephyr and the modules that [the manifest](west.yml) names. Zephyr comes from
[plugnpwn/zephyr][plugnpwn-zephyr], PlugnPwn's fork of Zephyr. Its branch `plugnpwn-v4.5`
starts from Zephyr's release branch `v4.5-branch` and also carries the changes to Zephyr
that the firmware needs before a Zephyr release has them: fixes and other changes taken
unchanged from Zephyr's `main` branch, and changes written for the firmware and proposed to
the Zephyr project. The manifest pins one of its commits. The modules come from the Zephyr
project's repositories, at the revisions that the pinned Zephyr names.

First install the host tools that the [Zephyr getting started guide][getting-started]
lists for your system. The commands below are for a shell on Linux or macOS. They create
the workspace and install Zephyr SDK 1.0.1, the version that the pinned Zephyr asks for.

```sh
python3 -m venv plugnpwn/.venv
. plugnpwn/.venv/bin/activate
pip install west
west init -m https://github.com/plugnpwn/plugnpwn-firmware plugnpwn
cd plugnpwn
west update
west packages pip --install
west sdk install -t arm-zephyr-eabi
```

Then build the application for the device's board:

```sh
cd plugnpwn-firmware
west build -b plugnpwn/rp2350a/m33_0 -d build/plugnpwn app
```

## Testing

```sh
west twister -T app -T bringup -T tests --integration
python3 scripts/vm_vectors.py run --sanitize
```

Twister builds the application, the bring-up images and the test suites under `tests/` for
their integration platforms, and runs the images built for QEMU. The second command builds
the virtual machine with the C compiler of the host, without Zephyr, and runs its test
vectors with the address and undefined-behaviour sanitisers. CI runs the same builds and
tests on every pull request and on every push to `dev` or `main`. It also checks, in each
image built for the board, the values that the board fixes, such as its clocks, pins and card
detect. [CONTRIBUTING.md](CONTRIBUTING.md) gives the commands to run before a pull request.

## Layout

| Path | Content |
|---|---|
| `west.yml` | The manifest: the Zephyr revision and the modules the firmware needs |
| `zephyr/module.yml` | Makes the repository a Zephyr module, so that Zephyr finds its boards, bindings, drivers and snippets |
| `app/` | The application: the start-up flow, which reads the payload from the card and runs it as a keyboard, a drive on the card or both |
| `bringup/` | Bring-up images: small applications for the first power-up of a board |
| `boards/` | Board definitions |
| `snippets/` | Snippets, settings that a build adds with `-S <name>`: so far one, diagnostic only, that runs the PlugnPwn board's system clock at 125 MHz instead of 150 MHz |
| `drivers/`, `dts/bindings/` | Drivers and their devicetree bindings |
| `lib/` | Libraries: the PnP Script virtual machine, the card's files, the card's front disk, the generator of seeded pseudo-random numbers, the status LED, the supervisor (start cause, watchdog and restart), the USB device, its keyboard function and the early connect of the USB device |
| `include/plugnpwn/` | Public headers of the board and the libraries, and of the text that names a build |
| `tests/` | Test suites, the test vectors and the host test program |
| `scripts/` | Host tools |

## Writing payloads

Payloads are written and compiled in [PlugnPwn Studio][studio], which runs in the browser.
Its [language guide][guide] documents PnP Script.

## Responsible use

PlugnPwn is designed to act as a keyboard and as other USB devices on the computer it is
plugged into. Use it only on systems that you own or that you are explicitly authorised to
test.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## Licence

Apache-2.0, see [LICENSE](LICENSE). The files that come from Zephyr's example application
keep their copyright lines.

[studio]: https://studio.plugnpwn.io
[guide]: https://studio.plugnpwn.io/learn/
[zephyr]: https://www.zephyrproject.org
[plugnpwn-zephyr]: https://github.com/plugnpwn/zephyr/tree/plugnpwn-v4.5
[example-application]: https://github.com/zephyrproject-rtos/example-application
[west]: https://docs.zephyrproject.org/4.5.0/develop/west/index.html
[getting-started]: https://docs.zephyrproject.org/4.5.0/develop/getting_started/index.html
