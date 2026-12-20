# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check that the mass storage class calls its SCSI layer through the drive's wraps.

The USB device library, lib/usb_device, takes over three functions of the mass
storage class at link time in every image with the drive: scsi_cmd(), to which
the class hands each command block of the host, and scsi_read_data() and
scsi_write_data(), through which it moves each piece of the data of a read or
a write. The linker's option --wrap=<name> sends every call of <name> from
another object to __wrap_<name>(), which the library defines and which calls
the original as __real_<name>(). The linker resolves a call from inside the
object that defines the original without the wrap, so a call that a new
Zephyr base moves into that object still links, and passes the library by
without a sign. The link options of the library can show only that the wraps
are in the image. The script reads the code of built images and checks, in
every image that holds the class's thread, usbd_msc_thread(), for each of the
three functions:

1. A function of usbd_msc.c branches to its wrap.
2. No function of usbd_msc.c branches to the function itself.

An image passes only when both hold for all three. The class makes each call
in a static function, which the compiler may inline into another of the same
file, so the script reads every symbol in code whose source file is
usbd_msc.c: the one that nm -l prints for it from the debug information, which
Zephyr always generates with GCC. A direct branch is a b, bl, blx, b<cond>,
cbz or cbnz. A call through a pointer or through a veneer that the linker
inserts is no direct branch, and the script does not see it. The drive needs
the class, so an image without the class's thread holds no drive, and the
script skips it.

Usage::

    python3 scripts/check_usb_drive_wrap.py <build>/zephyr/zephyr.elf ...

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
import sys
from collections.abc import Sequence
from pathlib import Path, PurePosixPath

from check_usb_early_wraps import (
    CODE,
    Branch,
    ImageError,
    Symbol,
    find_tools,
    parse_branches,
    parse_symbols,
    run_tool,
)

PROG = "check_usb_drive_wrap.py"
CLASS_FILE = "usbd_msc.c"
THREAD = "usbd_msc_thread"
# The wrapped functions of the class, each with what passes the library by when the class
# calls it past its wrap.
WRAPPED = {
    "scsi_cmd": "the command blocks of the host pass",
    "scsi_read_data": "the data that the host reads passes",
    "scsi_write_data": "the data that the host writes passes",
}
WRAP = "__wrap_"


@dataclasses.dataclass
class Drive:
    """What the script found out about the class's calls in one image."""

    sources: list[str] = dataclasses.field(default_factory=list)  # paths of usbd_msc.c
    symbols: int = 0  # the symbols in code of usbd_msc.c
    # The functions of usbd_msc.c that branch to the wrap of each wrapped function.
    wrap_callers: dict[str, list[str]] = dataclasses.field(
        default_factory=lambda: {wrapped: [] for wrapped in WRAPPED}
    )
    failures: list[str] = dataclasses.field(default_factory=list)


def holds_class(symbols: Sequence[Symbol]) -> bool:
    """Return whether the image holds the class's thread, and with it the drive."""
    return any(symbol.kind in CODE and symbol.name == THREAD for symbol in symbols)


def is_class_file(source: str | None) -> bool:
    """Return whether a source file of the debug information is the class's."""
    return source is not None and PurePosixPath(source).name == CLASS_FILE


def check_calls(symbols: Sequence[Symbol], branches: Sequence[Branch]) -> Drive:
    """Conditions 1 and 2 for each wrapped function, in an image that holds the class's thread."""
    drive = Drive()
    functions = [symbol for symbol in symbols if symbol.kind in CODE]
    own = {
        (symbol.address, symbol.name): symbol.source
        for symbol in functions
        if is_class_file(symbol.source)
    }
    drive.symbols = len(own)
    drive.sources = sorted({source for source in own.values() if source is not None})
    if not own:
        drive.failures.append(
            f"the debug information names {CLASS_FILE} for no symbol in code, so the code of "
            "the class is not known"
        )
        return drive

    # The wrapped function that each name stands for: the function itself, or its wrap.
    wrapped_by_name = {wrapped: wrapped for wrapped in WRAPPED}
    wrapped_by_name.update({WRAP + wrapped: wrapped for wrapped in WRAPPED})
    targets = {
        symbol.address: symbol.name for symbol in functions if symbol.name in wrapped_by_name
    }
    for branch in branches:
        source = own.get((branch.caller_address, branch.caller))
        name = targets.get(branch.target)
        if source is None or name is None:
            continue
        wrapped = wrapped_by_name[name]
        if name != wrapped:
            drive.wrap_callers[wrapped].append(branch.caller)
        else:
            drive.failures.append(
                f"condition 2: {branch.caller} in {source} branches to {wrapped} past "
                f"{WRAP}{wrapped} ({branch.where})"
            )
    drive.failures[:0] = [
        f"condition 1: no function of {CLASS_FILE} branches to {WRAP}{wrapped}, so {passes} "
        "the library by"
        for wrapped, passes in WRAPPED.items()
        if not drive.wrap_callers[wrapped]
    ]
    return drive


def describe(drive: Drive) -> str:
    """Return what the script found out about the class's calls, for the verdict line."""
    if not drive.sources:
        return f"no code of {CLASS_FILE}"
    calls = "; ".join(
        f"{WRAP}{wrapped} from {', '.join(sorted(set(callers))) or 'nothing'}"
        for wrapped, callers in drive.wrap_callers.items()
    )
    return f"{_count(drive.symbols, 'symbol')} in code of {', '.join(drive.sources)}; {calls}"


def check_image(elf: Path) -> Drive | None:
    """Check the class's calls in one image; return None when it holds no class."""
    nm, objdump = find_tools(elf)
    symbols = parse_symbols(run_tool(nm, "-l", "--defined-only", str(elf)))
    if not holds_class(symbols):
        return None
    branches = parse_branches(run_tool(objdump, "-d", "--no-show-raw-insn", str(elf)))
    return check_calls(symbols, branches)


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def main(argv: Sequence[str] | None = None) -> int:
    """Check the images that the command line names and return the exit status."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Check that the mass storage class calls its SCSI layer through the "
        "drive's wraps.",
        allow_abbrev=False,
    )
    parser.add_argument("images", nargs="*", metavar="ELF", help="zephyr.elf of a build")
    arguments = parser.parse_args(argv)

    checked = failed = skipped = 0
    for image in arguments.images:
        try:
            drive = check_image(Path(image))
        except ImageError as error:
            print(f"FAIL {image}: {error}")
            checked += 1
            failed += 1
            continue
        if drive is None:
            print(f"SKIP {image}: no mass storage class")
            skipped += 1
            continue
        checked += 1
        failed += bool(drive.failures)
        print(f"{'FAIL' if drive.failures else 'PASS'} {image}: {describe(drive)}")
        for failure in drive.failures:
            print(f"  {failure}")

    skips = f", {skipped} skipped" if skipped else ""
    if failed:
        print(f"{failed} of {_count(checked, 'image')} failed{skips}")
        return 1
    if checked == 0:
        print(f"no image checked: no image holds the class{skips}")
        return 1
    print(f"{_count(checked, 'image')} checked{skips}")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
