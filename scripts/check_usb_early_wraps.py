# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check that the calls of the USB device stack reach the wraps of the early connect.

The early connect, lib/usb_early, takes over five functions of the USB device
stack and of its controller drivers at link time: udc_init(), udc_enable(),
udc_shutdown(), udc_setup_received() and usbd_enable(). The linker's option
--wrap=<name> sends every call of <name> from another object to
__wrap_<name>(), which usb_early.c defines and which calls the original as
__real_<name>(). The linker resolves a call from inside the object that
defines the original without the wrap, so a caller that a new Zephyr base
moves into that object still links, and passes the early connect by without a
sign. The link options of the library can show only that the wraps are in the
image. The script reads the code of built images and checks, in every image
that holds one of the five wraps:

1. The debug information of the image names one source file for every wrap
   that the image holds: the early connect's own file.
2. Every direct branch (b, bl, blx, b<cond>, cbz or cbnz) to one of the five
   functions comes from a function of that file.
3. A function of another file branches to __wrap_udc_setup_received(): the
   controller driver passes the SETUP packets on through the wrap.
4. A function of another file branches to __wrap_usbd_enable(): the stack is
   enabled through the wrap.

The source file of each function is the one that nm -l prints for it from the
debug information, which Zephyr always generates with GCC. A branch to the
start of the function that holds it is a loop, not a call, and does not count.
A call through a pointer or through a veneer that the linker inserts is no
direct branch, and the script does not see it. An image without any of the
five wraps does not hold the early connect, and the script skips it.

Usage::

    python3 scripts/check_usb_early_wraps.py <build>/zephyr/zephyr.elf ...

Each image must lie in the zephyr directory of its build: the script runs the
nm and the objdump that CMakeCache.txt of that build names, those of the
toolchain that built the image.

The script prints one line for each image: PASS or FAIL with what it found,
each failure indented on a line of its own below it, or SKIP. A last line
gives the counts. The exit status is 0 when it checked at least one image and
every image that it checked passed, 1 when an image failed or it checked none,
and 2 on a usage error.
"""

import argparse
import dataclasses
import io
import os
import re
import subprocess
import sys
from collections.abc import Sequence
from pathlib import Path

PROG = "check_usb_early_wraps.py"
WRAPPED = ("udc_init", "udc_enable", "udc_shutdown", "udc_setup_received", "usbd_enable")
WRAP = "__wrap_"
SETUP = WRAP + "udc_setup_received"
ENABLE = WRAP + "usbd_enable"
CODE = frozenset("TtWw")  # the kinds of symbol that nm gives a function

# A line of nm -l --defined-only: the value, the kind, the name, and the source
# file and line when the debug information has them.
_SYMBOL = re.compile(r"([0-9a-f]+) (\S) ([^\t]+?)(?:\t(.+):(\d+))?")
# A line of objdump -d --no-show-raw-insn that starts a function, and one instruction.
_FUNCTION = re.compile(r"([0-9a-f]+) <(.+)>:")
_INSTRUCTION = re.compile(r"\s*([0-9a-f]+):\s+(\S+)(?:\s+(.*))?")
_COND = "(?:eq|ne|cs|hs|cc|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)"
_DIRECT_BRANCH = re.compile(r"(?:(?:b|bl|blx)" + _COND + r"?|cbn?z)(?:\.n|\.w)?")
# The address and the symbol that end the operands of a direct branch.
_TARGET = re.compile(r"\b([0-9a-f]+) <([^>]+)>$")
_CACHE_ENTRY = re.compile(r"(CMAKE_NM|CMAKE_OBJDUMP):[A-Z]+=(.*)")


class ImageError(Exception):
    """A problem that keeps the script from reading an image."""


@dataclasses.dataclass(frozen=True)
class Symbol:
    """A symbol of the image, as nm -l prints it."""

    address: int
    kind: str
    name: str
    source: str | None  # the source file that defines it


@dataclasses.dataclass(frozen=True)
class Branch:
    """A direct branch of the image, with the function that holds it."""

    caller_address: int
    caller: str
    target: int
    where: str  # the instruction, as a failure names it


@dataclasses.dataclass
class Wraps:
    """What the script found out about the wraps of one image."""

    names: list[str]
    source: str | None = None  # the early connect's own file
    reached: dict[str, int] = dataclasses.field(default_factory=dict)  # branches from it
    setup_callers: list[str] = dataclasses.field(default_factory=list)
    enable_callers: list[str] = dataclasses.field(default_factory=list)
    failures: list[str] = dataclasses.field(default_factory=list)

    def fail(self, condition: int, text: str) -> None:
        """Record a failure of one of the numbered conditions."""
        self.failures.append(f"condition {condition}: {text}")


def parse_symbols(text: str) -> list[Symbol]:
    """Return the symbols of the output of nm -l --defined-only."""
    symbols = []
    for line in text.splitlines():
        match = _SYMBOL.fullmatch(line)
        if match is not None:
            symbols.append(Symbol(int(match[1], 16), match[2], match[3], match[4]))
    return symbols


def parse_branches(text: str) -> list[Branch]:
    """Return the direct branches of the output of objdump -d --no-show-raw-insn."""
    branches = []
    caller: tuple[int, str] | None = None
    for line in text.splitlines():
        function = _FUNCTION.fullmatch(line)
        if function is not None:
            caller = (int(function[1], 16), function[2])
            continue
        instruction = _INSTRUCTION.fullmatch(line)
        if instruction is None or caller is None:
            continue
        mnemonic = instruction[2]
        operands = (instruction[3] or "").partition("@")[0].strip()
        if _DIRECT_BRANCH.fullmatch(mnemonic) is None:
            continue
        target = _TARGET.search(operands)
        if target is None:
            continue
        where = f"{int(instruction[1], 16):#x}: {mnemonic} {operands}"
        branches.append(Branch(caller[0], caller[1], int(target[1], 16), where))
    return branches


def find_wraps(symbols: Sequence[Symbol]) -> Wraps | None:
    """Condition 1 on the symbols; None when the image holds none of the wraps."""
    wraps = {
        symbol.name: symbol
        for symbol in symbols
        if symbol.kind in CODE and symbol.name in {WRAP + name for name in WRAPPED}
    }
    if not wraps:
        return None
    result = Wraps(sorted(wraps, key=lambda name: WRAPPED.index(name[len(WRAP) :])))
    missing = [name for name in result.names if wraps[name].source is None]
    sources = sorted({symbol.source for symbol in wraps.values() if symbol.source is not None})
    if missing:
        result.fail(
            1,
            f"the debug information names no source file for {', '.join(missing)}, "
            "so the functions of the early connect are not known",
        )
    elif len(sources) > 1:
        result.fail(1, f"the wraps come from more than one source file: {', '.join(sources)}")
    else:
        result.source = sources[0]
    return result


def check_branches(wraps: Wraps, symbols: Sequence[Symbol], branches: Sequence[Branch]) -> None:
    """Conditions 2, 3 and 4 for an image whose wraps come from one source file."""
    sources = {(symbol.address, symbol.name): symbol.source for symbol in symbols}
    functions = [symbol for symbol in symbols if symbol.kind in CODE]
    wrapped = {symbol.address: symbol.name for symbol in functions if symbol.name in WRAPPED}
    wrapping = {
        symbol.address: symbol.name for symbol in functions if symbol.name in (SETUP, ENABLE)
    }
    for branch in branches:
        if branch.target == branch.caller_address:
            continue  # a loop back to the start of the function
        source = sources.get((branch.caller_address, branch.caller))
        own = source is not None and source == wraps.source
        if branch.target in wrapped:
            name = wrapped[branch.target]
            if own:
                wraps.reached[name] = wraps.reached.get(name, 0) + 1
            else:
                place = source or "a file that the debug information does not name"
                wraps.fail(
                    2,
                    f"{branch.caller} in {place} branches to {name} past {WRAP}{name} "
                    f"({branch.where})",
                )
        elif branch.target in wrapping and not own:
            callers = (
                wraps.setup_callers if wrapping[branch.target] == SETUP else wraps.enable_callers
            )
            callers.append(branch.caller)
    if not wraps.setup_callers:
        wraps.fail(
            3,
            f"no function outside {wraps.source} branches to {SETUP}, so the controller "
            "driver does not pass the SETUP packets on through it",
        )
    if not wraps.enable_callers:
        wraps.fail(
            4,
            f"no function outside {wraps.source} branches to {ENABLE}, so nothing enables the "
            "stack through it",
        )


def describe(wraps: Wraps) -> str:
    """Return what the script found out about the wraps, for the verdict line."""
    if wraps.source is None:
        return f"wraps {', '.join(wraps.names)}"
    reached = ", ".join(f"{name} {wraps.reached.get(name, 0)}" for name in WRAPPED)
    return (
        f"wraps in {wraps.source}; branches from it to {reached}; "
        f"{SETUP} from {', '.join(sorted(set(wraps.setup_callers))) or 'nothing'}; "
        f"{ENABLE} from {', '.join(sorted(set(wraps.enable_callers))) or 'nothing'}"
    )


def find_tools(elf: Path) -> tuple[str, str]:
    """Return the nm and the objdump that the build of an image names."""
    cache = elf.parent.parent / "CMakeCache.txt"
    try:
        text = cache.read_text(encoding="utf-8", errors="replace")
    except OSError as error:
        raise ImageError(f"cannot read {cache}: {error.strerror or error}") from error
    tools = {}
    for line in text.splitlines():
        match = _CACHE_ENTRY.fullmatch(line)
        if match is not None and match[2]:
            tools[match[1]] = match[2]
    missing = [key for key in ("CMAKE_NM", "CMAKE_OBJDUMP") if key not in tools]
    if missing:
        raise ImageError(f"{cache} names no {' and no '.join(missing)}")
    return tools["CMAKE_NM"], tools["CMAKE_OBJDUMP"]


def run_tool(tool: str, *arguments: str) -> str:
    """Run a binary tool without a shell and return its output."""
    try:
        result = subprocess.run(
            [tool, *arguments],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            check=False,
            env={**os.environ, "LC_ALL": "C"},
        )
    except OSError as error:
        raise ImageError(f"cannot run {tool}: {error.strerror or error}") from error
    if result.returncode != 0:
        detail = " ".join(result.stderr.decode("utf-8", "replace").split())
        raise ImageError(
            f"{tool} {' '.join(arguments)} failed with status {result.returncode}"
            + (f": {detail}" if detail else "")
        )
    return result.stdout.decode("utf-8", "replace")


def check_image(elf: Path) -> Wraps | None:
    """Check the wraps of one image; return None when the image holds none of them."""
    nm, objdump = find_tools(elf)
    symbols = parse_symbols(run_tool(nm, "-l", "--defined-only", str(elf)))
    wraps = find_wraps(symbols)
    if wraps is not None and wraps.source is not None:
        branches = parse_branches(run_tool(objdump, "-d", "--no-show-raw-insn", str(elf)))
        check_branches(wraps, symbols, branches)
    return wraps


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def main(argv: Sequence[str] | None = None) -> int:
    """Check the images that the command line names and return the exit status."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Check that the calls of the USB device stack reach the wraps of the "
        "early connect.",
        allow_abbrev=False,
    )
    parser.add_argument("images", nargs="*", metavar="ELF", help="zephyr.elf of a build")
    arguments = parser.parse_args(argv)

    checked = failed = skipped = 0
    for image in arguments.images:
        try:
            wraps = check_image(Path(image))
        except ImageError as error:
            print(f"FAIL {image}: {error}")
            checked += 1
            failed += 1
            continue
        if wraps is None:
            print(f"SKIP {image}: none of the wraps")
            skipped += 1
            continue
        checked += 1
        failed += bool(wraps.failures)
        print(f"{'FAIL' if wraps.failures else 'PASS'} {image}: {describe(wraps)}")
        for failure in wraps.failures:
            print(f"  {failure}")

    skips = f", {skipped} skipped" if skipped else ""
    if failed:
        print(f"{failed} of {_count(checked, 'image')} failed{skips}")
        return 1
    if checked == 0:
        print(f"no image checked: no image holds the wraps{skips}")
        return 1
    print(f"{_count(checked, 'image')} checked{skips}")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
