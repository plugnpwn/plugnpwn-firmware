# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check that every image of the board carries the board's fixed values.

The board's devicetree and its pin control fix the values that the board's
hardware rests on, and some options of the images depend on them. An overlay,
a snippet, a configuration fragment or a new Zephyr base can change one of
them in one image while every build and test passes. The script reads what
the build of each image generated and checks, in every image for the board
target plugnpwn/rp2350a/m33_0:

1. The PLLs. pll_sys has clock-div 1, fb-div 75, post-div1 6 and post-div2 1,
   and pll_usb clock-div 1, fb-div 64, post-div1 4 and post-div2 4: the
   board's emission measurements are made with the VCO frequencies of these
   settings. In an image built with the snippet clk-sys-125mhz, which serves
   one diagnostic measurement, pll_sys has the snippet's values instead:
   clock-div 2, fb-div 125, post-div1 6 and post-div2 1.
2. The pads. Every pin-control group that holds one of GPIO17 to GPIO25 has
   drive-strength 4 and slew-rate 0: these pads keep the 4 mA and the slow
   slew rate that they have after reset.
3. The pins. The pinctrl-0 of the SD host sdhc0 holds GPIO17, GPIO18 and
   GPIO20 to GPIO23, each with the function PIO0, and no other pin: the
   socket's clock, command and four data lines. The pinctrl-0 of the PWM
   controller pwm holds GPIO24 and GPIO25 with the function PWM, and no other
   pin: the two colours of the LED.
4. The SD bus. Where sdhc0 is enabled, it has bus-width 4 and max-bus-freq
   18750000, the Default Speed rate of the 150 MHz system clock divided by 8,
   and its cd-gpios is pin 0 of card_detect with flags 0: that node gives the
   card's presence as its logical level.
5. The card detect. The node card_detect exists. Its input-gpios is GPIO19 of
   gpio0 with the flags GPIO_ACTIVE_LOW and GPIO_PULL_UP, 17 together: the
   socket's card detect is low while a card is in it. Its debounce-ms is 1 or
   more.
6. The button. A node is chosen as plugnpwn,button. Its poll-period-ms is 5
   to 10, and its debounce-down-ms and debounce-up-ms are 20 or more: the
   button's contacts settle within 20 ms.
7. The core supply. The node vreg, the chip's own regulator, is not enabled,
   no enabled node has its compatible raspberrypi,core-supply-regulator, and
   neither CONFIG_PM_S2RAM nor CONFIG_POWEROFF is set. The core is supplied
   by a regulator on the board, the chip's own regulator stays in high
   impedance, and a low-power state of the chip's power manager would switch
   that regulator on again unless its settings for those states were
   programmed first.
8. The bus current. CONFIG_BRINGUP_USB_MAX_POWER_MA, where an image has it,
   is 200 or more: the board can draw more than 100 mA.
9. The card's retries. Where the SD stack is built (CONFIG_SD_STACK),
   CONFIG_SD_CMD_RETRIES is 0 and CONFIG_SD_DATA_RETRIES is 3. The command
   count stays 0 because its requests include the commands of the card's
   identification, where a command whose answer was lost cannot be sent again
   blindly. With the data count at 3 a read or a write of the card's blocks
   whose try ends in a time-out or an I/O error is tried up to three times
   more.
10. The device ID. Where the chip's hardware information driver is built
    (CONFIG_HWINFO_RPI_PICO), CONFIG_HWINFO_RPI_PICO_CHIP_ID is set: the
    driver then reads the chip's own ID through a function of the boot ROM.
    Its other source is the unique ID of the flash chip, read with a command
    to that chip: while it runs, execution from flash stops and interrupts
    are locked, and the flash's pads are set up for the command, among them
    the chip-select line, which the button shares.

In the application's image, an image of the board whose CMakeCache.txt names
the project app, also:

11. CONFIG_REBOOT and CONFIG_PM are not set, and
    CONFIG_USBD_MSC_SCSI_BUFFER_SIZE is 4096 or more. The application
    restarts the chip only through its supervisor, which waits for the
    button's release first, because the boot ROM starts its USB boot loader
    when the button is down at a reset; Zephyr's own reboot resets the core
    alone. The application runs without the system's power management. The
    mass storage class hands a host's write to the card one buffer at a time,
    so a buffer smaller than 4096 bytes would cut the host's longer writes
    into smaller writes to the card.

The expected values are written out in this script on purpose: they are a
second statement of the board's files and of the options that the images
set, so that a change of a value that the script states exactly has to be
made in both places. The times, the bus current and the size of the mass
storage buffer are checked against bounds.

Each value comes from the build's generated devicetree header,
zephyr/include/generated/zephyr/devicetree_generated.h, which holds every
property with the defaults of its binding and every phandle with its cells;
from zephyr/.config; or from CMakeCache.txt, which names the project and,
in CACHED_SNIPPET, the snippets that the build applies. A pinmux value packs
the pin into bits 5 to 10 and the function into bits 0 to 3. A label, a
property or an option that a rule needs and that the image lacks fails the
rule. An image whose configuration names another board target is skipped.

Usage::

    python3 scripts/check_board_contract.py <build>/zephyr/zephyr.elf ...

Each image must lie in the zephyr directory of its build: the script reads
those three files of that build, not the image itself.

The script prints one line for each image: PASS or FAIL with what it found,
each failure indented on a line of its own below it, or SKIP. A last line
gives the counts. The exit status is 0 when it checked at least one image and
every image that it checked passed, 1 when an image failed or it checked none,
and 2 on a usage error.
"""

import argparse
import dataclasses
import io
import re
import sys
from collections.abc import Sequence
from pathlib import Path

PROG = "check_board_contract.py"
BOARD = "plugnpwn/rp2350a/m33_0"
APPLICATION = "app"  # the application's project name
SNIPPET = "clk-sys-125mhz"
HEADER = Path("zephyr", "include", "generated", "zephyr", "devicetree_generated.h")
CONFIG = Path("zephyr", ".config")
CACHE = Path("CMakeCache.txt")

# The four properties of a PLL, and their values on the board and with the snippet.
PLL = ("clock-div", "fb-div", "post-div1", "post-div2")
PLL_SYS = (1, 75, 6, 1)
PLL_SYS_SNIPPET = (2, 125, 6, 1)
PLL_USB = (1, 64, 4, 4)

FIXED_PADS = range(17, 26)  # GPIO17 to GPIO25
DRIVE_STRENGTH = 4
SLEW_RATE = 0
FUNCTIONS = {4: "PWM", 6: "PIO0"}
PIO0 = 6
PWM = 4
SD_PINS = ((17, PIO0), (18, PIO0), (20, PIO0), (21, PIO0), (22, PIO0), (23, PIO0))
LED_PINS = ((24, PWM), (25, PWM))

BUS_WIDTH = 4
MAX_BUS_FREQ = 18750000
CARD_DETECT_PIN = 19
CARD_DETECT_FLAGS = (1 << 0) | (1 << 4)  # GPIO_ACTIVE_LOW | GPIO_PULL_UP
REGULATOR = "raspberrypi,core-supply-regulator"
BUTTON = "plugnpwn,button"
POLL_PERIOD_MS = range(5, 11)
DEBOUNCE_MS = 20
USB_MAX_POWER_MA = 200
SD_CMD_RETRIES = 0
SD_DATA_RETRIES = 3
MSC_BUFFER = 4096
UNREADABLE = "lacks a pinmux value that its length counts, or has one that is not a number"

# A line of the generated header that defines a macro without parameters: its name and value.
_DEFINE = re.compile(r"#define[ \t]+([A-Za-z_]\w*)(?:[ \t]+(.*?))?[ \t]*")
# What can surround the value of such a macro: the warning of a deprecated macro, a comment.
_WARN = re.compile(r'__WARN\("(?:[^"\\]|\\.)*"\)[ \t]*')
_COMMENT = re.compile(r"[ \t]*/\*.*?\*/$")
_OPTION = re.compile(r"(CONFIG_\w+)=(.*)")
_CACHE_ENTRY = re.compile(r"(CMAKE_PROJECT_NAME|CACHED_SNIPPET):[A-Z]+=(.*)")


class ImageError(Exception):
    """A problem that keeps the script from reading an image."""


def ident(name: str) -> str:
    """Return a devicetree name in the form that the generated header gives it."""
    return re.sub(r"[-,.@/+%]", "_", name.lower())


def parse_value(text: str | None) -> int | str | None:
    """Return a value as a number, or the text itself when it is none."""
    if text is None:
        return None
    try:
        return int(text, 0)
    except ValueError:
        return text


class Devicetree:
    """The macros without parameters of a generated devicetree header, by name."""

    def __init__(self, text: str) -> None:
        self.macros: dict[str, str] = {}
        for line in text.splitlines():
            match = _DEFINE.fullmatch(line)
            if match is not None:
                value = _WARN.sub("", match[2] or "", count=1)
                self.macros[match[1]] = _COMMENT.sub("", value)

    def label(self, label: str) -> str | None:
        """Return the node with a label."""
        return self.macros.get(f"DT_N_NODELABEL_{ident(label)}")

    def chosen(self, name: str) -> str | None:
        """Return the node chosen under a name."""
        return self.macros.get(f"DT_CHOSEN_{ident(name)}")

    def okay(self, node: str) -> bool:
        """Return whether a node is enabled."""
        return f"{node}_STATUS_okay" in self.macros

    def has_okay(self, compatible: str) -> bool:
        """Return whether an enabled node has a compatible."""
        return f"DT_COMPAT_HAS_OKAY_{ident(compatible)}" in self.macros

    def value(self, node: str, name: str, part: str = "") -> int | str | None:
        """Return a property of a node, or a part of it such as _IDX_0_PH."""
        return parse_value(self.macros.get(f"{node}_P_{ident(name)}{part}"))

    def path(self, node: str) -> str:
        """Return the path of a node, as failures name it."""
        path = self.macros.get(f"{node}_PATH")
        return path.strip('"') if path else node

    def groups(self, node: str) -> dict[str, list[int | str | None]]:
        """Return the node and the nodes below it that hold pinmux, with its values."""
        found = {}
        suffix = "_P_pinmux_LEN"
        for name, value in self.macros.items():
            if not name.endswith(suffix):
                continue
            group = name[: -len(suffix)]
            length = parse_value(value)
            if (group == node or group.startswith(f"{node}_S_")) and isinstance(length, int):
                found[group] = [self.value(group, "pinmux", f"_IDX_{i}") for i in range(length)]
        return found


@dataclasses.dataclass
class Image:
    """What the script found out about one image of the board."""

    project: str
    application: bool  # whether the application's rules apply
    snippet: bool  # whether the build applies the snippet
    sd_host: bool = False
    sd_stack: bool = False
    hwinfo_driver: bool = False
    failures: list[str] = dataclasses.field(default_factory=list)

    def fail(self, rule: int, text: str) -> None:
        """Record a failure of one of the numbered rules."""
        self.failures.append(f"rule {rule}: {text}")


def show(value: int | str | None, name: str) -> str:
    """Return a property with its value, as a failure names it."""
    return f"no {name}" if value is None else f"{name} {value}"


def words(items: Sequence[str]) -> str:
    """Return items as a list in a sentence."""
    return " and ".join(filter(None, (", ".join(items[:-1]), items[-1])))


def unpack(value: int) -> tuple[int, int]:
    """Return the pin and the function that a pinmux value packs."""
    return (value >> 5) & 0x3F, value & 0xF


def pin_text(pins: Sequence[tuple[int, int]]) -> str:
    """Return pins with their functions, as a failure names them."""
    if not pins:
        return "no pin"
    return ", ".join(
        f"GPIO{pin} on {FUNCTIONS.get(function, f'function {function}')}" for pin, function in pins
    )


def find(image: Image, tree: Devicetree, rule: int, label: str) -> str | None:
    """Return the node with a label; fail the rule when there is none."""
    node = tree.label(label)
    if node is None:
        image.fail(rule, f"no node is labelled {label}")
    return node


def check_plls(image: Image, tree: Devicetree) -> None:
    """Rule 1."""
    expected_sys = PLL_SYS_SNIPPET if image.snippet else PLL_SYS
    for label, expected in (("pll_sys", expected_sys), ("pll_usb", PLL_USB)):
        node = find(image, tree, 1, label)
        if node is None:
            continue
        values = tuple(tree.value(node, name) for name in PLL)
        if values != expected:
            source = f"the snippet {SNIPPET}" if expected is PLL_SYS_SNIPPET else "the board"
            image.fail(
                1,
                f"{label} has {', '.join(map(show, values, PLL))}, not the values of {source}: "
                f"{', '.join(map(show, expected, PLL))}",
            )


def pins_of(
    image: Image, tree: Devicetree, rule: int, node: str, label: str
) -> list[tuple[int, int]] | None:
    """Return the pins of the pinctrl-0 of a node; fail the rule when they cannot be read."""
    length = tree.value(node, "pinctrl-0", "_LEN")
    if not isinstance(length, int):
        image.fail(rule, f"{label} has no pinctrl-0")
        return None
    pins = []
    for index in range(length):
        state = tree.macros.get(f"{node}_P_pinctrl_0_IDX_{index}_PH")
        groups = tree.groups(state) if state else {}
        if not groups:
            image.fail(rule, f"entry {index} of the pinctrl-0 of {label} holds no pin group")
            return None
        for group, values in groups.items():
            if not all(isinstance(value, int) for value in values):
                image.fail(rule, f"{tree.path(group)} {UNREADABLE}")
                return None
            pins.extend(unpack(value) for value in values)
    return sorted(pins)


def check_pins(image: Image, tree: Devicetree) -> None:
    """Rules 2 and 3."""
    controller = find(image, tree, 2, "pinctrl")
    if controller is not None:
        for group, values in sorted(tree.groups(controller).items()):
            pins = [unpack(value)[0] for value in values if isinstance(value, int)]
            fixed = sorted(pin for pin in pins if pin in FIXED_PADS)
            if len(pins) != len(values):
                image.fail(2, f"{tree.path(group)} {UNREADABLE}")
            if not fixed:
                continue
            holds = words([f"GPIO{pin}" for pin in fixed])
            for name, expected in (("drive-strength", DRIVE_STRENGTH), ("slew-rate", SLEW_RATE)):
                value = tree.value(group, name)
                if value != expected:
                    image.fail(
                        2,
                        f"{tree.path(group)} holds {holds} and has {show(value, name)}, "
                        f"not {expected}",
                    )
    for label, expected, wanted in (
        ("sdhc0", SD_PINS, "GPIO17, GPIO18 and GPIO20 to GPIO23 on PIO0"),
        ("pwm", LED_PINS, "GPIO24 and GPIO25 on PWM"),
    ):
        node = find(image, tree, 3, label)
        if node is None:
            continue
        pins = pins_of(image, tree, 3, node, label)
        if pins is not None and pins != sorted(expected):
            image.fail(3, f"the pinctrl-0 of {label} holds {pin_text(pins)}, not {wanted}")


def check_line(
    image: Image,
    tree: Devicetree,
    rule: int,
    node: str,
    label: str,
    name: str,
    controller: tuple[str, str | None],
    cells: tuple[tuple[str, int, str], ...],
) -> None:
    """Check the first line of a GPIO property: its controller and its cells."""
    found = tree.macros.get(f"{node}_P_{ident(name)}_IDX_0_PH")
    if found is None:
        image.fail(rule, f"{label} has no {name}")
        return
    if found != controller[1]:
        image.fail(
            rule,
            f"the {name} of {label} is a line of {tree.path(found)}, "
            f"not of the node labelled {controller[0]}",
        )
        return
    for cell, expected, text in cells:
        value = tree.value(node, name, f"_IDX_0_VAL_{cell}")
        if value != expected:
            image.fail(rule, f"the {name} of {label} has {show(value, cell)}, not {text}")


def check_card(image: Image, tree: Devicetree) -> None:
    """Rules 4 and 5."""
    sd_host = tree.label("sdhc0")  # rule 3 reports a missing one
    card_detect = tree.label("card_detect")
    image.sd_host = sd_host is not None and tree.okay(sd_host)
    if sd_host is not None and image.sd_host:
        for name, expected in (("bus-width", BUS_WIDTH), ("max-bus-freq", MAX_BUS_FREQ)):
            value = tree.value(sd_host, name)
            if value != expected:
                image.fail(4, f"sdhc0 has {show(value, name)}, not {expected}")
        cells = (("pin", 0, "0"), ("flags", 0, "0"))
        check_line(
            image, tree, 4, sd_host, "sdhc0", "cd-gpios", ("card_detect", card_detect), cells
        )
    if card_detect is None:
        image.fail(5, "no node is labelled card_detect")
        return
    gpio0 = find(image, tree, 5, "gpio0")
    if gpio0 is not None:
        cells = (
            ("pin", CARD_DETECT_PIN, f"{CARD_DETECT_PIN}"),
            ("flags", CARD_DETECT_FLAGS, f"{CARD_DETECT_FLAGS}, GPIO_ACTIVE_LOW | GPIO_PULL_UP"),
        )
        check_line(
            image, tree, 5, card_detect, "card_detect", "input-gpios", ("gpio0", gpio0), cells
        )
    value = tree.value(card_detect, "debounce-ms")
    if not isinstance(value, int) or value < 1:
        image.fail(5, f"card_detect has {show(value, 'debounce-ms')}, not 1 or more")


def check_button(image: Image, tree: Devicetree) -> None:
    """Rule 6."""
    button = tree.chosen(BUTTON)
    if button is None:
        image.fail(6, f"no node is chosen as {BUTTON}")
        return
    path = tree.path(button)
    value = tree.value(button, "poll-period-ms")
    if value not in POLL_PERIOD_MS:
        image.fail(6, f"{path} has {show(value, 'poll-period-ms')}, not 5 to 10")
    for name in ("debounce-down-ms", "debounce-up-ms"):
        value = tree.value(button, name)
        if not isinstance(value, int) or value < DEBOUNCE_MS:
            image.fail(6, f"{path} has {show(value, name)}, not {DEBOUNCE_MS} or more")


def check_options(image: Image, tree: Devicetree, options: dict[str, str]) -> None:
    """Rules 7, 8, 9, 10 and, in the application's image, 11."""
    regulator = find(image, tree, 7, "vreg")
    if regulator is not None and tree.okay(regulator):
        image.fail(7, "vreg is enabled")
    elif tree.has_okay(REGULATOR):
        image.fail(7, f"a node with the compatible {REGULATOR} is enabled")
    for name in ("CONFIG_PM_S2RAM", "CONFIG_POWEROFF"):
        if options.get(name) == "y":
            image.fail(7, f"{name} is set")
    power = options.get("CONFIG_BRINGUP_USB_MAX_POWER_MA")
    value = parse_value(power)
    if power is not None and (not isinstance(value, int) or value < USB_MAX_POWER_MA):
        image.fail(8, f"CONFIG_BRINGUP_USB_MAX_POWER_MA is {power}, not {USB_MAX_POWER_MA} or more")
    image.sd_stack = options.get("CONFIG_SD_STACK") == "y"
    if image.sd_stack:
        for name, expected in (
            ("CONFIG_SD_CMD_RETRIES", SD_CMD_RETRIES),
            ("CONFIG_SD_DATA_RETRIES", SD_DATA_RETRIES),
        ):
            if parse_value(options.get(name)) != expected:
                image.fail(9, f"{name} is {options.get(name, 'not set')}, not {expected}")
    image.hwinfo_driver = options.get("CONFIG_HWINFO_RPI_PICO") == "y"
    if image.hwinfo_driver and options.get("CONFIG_HWINFO_RPI_PICO_CHIP_ID") != "y":
        image.fail(10, "CONFIG_HWINFO_RPI_PICO_CHIP_ID is not set")
    if not image.application:
        return
    for name in ("CONFIG_REBOOT", "CONFIG_PM"):
        if options.get(name) == "y":
            image.fail(11, f"{name} is set")
    buffer = options.get("CONFIG_USBD_MSC_SCSI_BUFFER_SIZE")
    value = parse_value(buffer)
    if not isinstance(value, int) or value < MSC_BUFFER:
        image.fail(
            11,
            f"CONFIG_USBD_MSC_SCSI_BUFFER_SIZE is {buffer or 'not set'}, not {MSC_BUFFER} or more",
        )


def read(path: Path) -> str:
    """Return the text of a file of the build."""
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise ImageError(f"cannot read {path}: {error.strerror or error}") from error


def parse_options(text: str) -> dict[str, str]:
    """Return the options that a .config sets, with their values as it writes them."""
    options = {}
    for line in text.splitlines():
        match = _OPTION.fullmatch(line)
        if match is not None:
            options[match[1]] = match[2]
    return options


def parse_cache(text: str) -> dict[str, str]:
    """Return the entries of CMakeCache.txt that the script reads."""
    entries = {}
    for line in text.splitlines():
        match = _CACHE_ENTRY.fullmatch(line)
        if match is not None:
            entries[match[1]] = match[2]
    return entries


def describe(image: Image) -> str:
    """Return what the script found out about the image, for the verdict line."""
    rules = "with" if image.application else "without"
    parts = [f"project {image.project}, {rules} the application's rules"]
    if image.snippet:
        parts.append(f"snippet {SNIPPET}")
    parts.append("sdhc0 enabled" if image.sd_host else "sdhc0 not enabled")
    if image.sd_stack:
        parts.append("SD stack")
    if image.hwinfo_driver:
        parts.append("hwinfo driver")
    return "; ".join(parts)


def check_image(elf: Path) -> Image | str:
    """Check one image; return why it is skipped when it is not one of the board."""
    if not elf.is_file():
        raise ImageError("no such image")
    build = elf.parent.parent
    options = parse_options(read(build / CONFIG))
    target = options.get("CONFIG_BOARD_TARGET", "").strip('"')
    if target != BOARD:
        return f"board target {target}" if target else "no board target"
    cache = build / CACHE
    entries = parse_cache(read(cache))
    project = entries.get("CMAKE_PROJECT_NAME")
    if not project:
        raise ImageError(f"{cache} names no CMAKE_PROJECT_NAME")
    return check_board(Devicetree(read(build / HEADER)), options, entries)


def check_board(tree: Devicetree, options: dict[str, str], entries: dict[str, str]) -> Image:
    """Check the files of a build for the board, once the script has read them."""
    project = entries["CMAKE_PROJECT_NAME"]
    snippets = entries.get("CACHED_SNIPPET", "").split(";")
    image = Image(project, project == APPLICATION, SNIPPET in snippets)
    check_plls(image, tree)
    check_pins(image, tree)
    check_card(image, tree)
    check_button(image, tree)
    check_options(image, tree, options)
    return image


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def main(argv: Sequence[str] | None = None) -> int:
    """Check the images that the command line names and return the exit status."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Check that every image of the board carries the board's fixed values.",
        allow_abbrev=False,
    )
    parser.add_argument("images", nargs="*", metavar="ELF", help="zephyr.elf of a build")
    arguments = parser.parse_args(argv)

    checked = failed = skipped = 0
    for image in arguments.images:
        try:
            result = check_image(Path(image))
        except ImageError as error:
            print(f"FAIL {image}: {error}")
            checked += 1
            failed += 1
            continue
        if isinstance(result, str):
            print(f"SKIP {image}: {result}")
            skipped += 1
            continue
        checked += 1
        failed += bool(result.failures)
        print(f"{'FAIL' if result.failures else 'PASS'} {image}: {describe(result)}")
        for failure in result.failures:
            print(f"  {failure}")

    skips = f", {skipped} skipped" if skipped else ""
    if failed:
        print(f"{failed} of {_count(checked, 'image')} failed{skips}")
        return 1
    if checked == 0:
        print(f"no image checked: no image is built for {BOARD}{skips}")
        return 1
    print(f"{_count(checked, 'image')} checked{skips}")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
