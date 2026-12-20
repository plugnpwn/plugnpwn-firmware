# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_usb_drive_wrap.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. fixtures/usb_drive_wrap/app holds what the nm and the
objdump of the Zephyr SDK printed for the application's image, built for
plugnpwn/rp2350a/m33_0, with the source paths moved under /workdir and the
path of the image left out: nm.txt keeps the lines of nm -l --defined-only for
the symbols in code of usbd_msc.c, the three wrapped functions and their
wraps; disassembly.txt keeps the lines of objdump -d --no-show-raw-insn that
start those symbols of usbd_msc.c, their branches to the wrapped functions and
to their wraps, and the wraps whole, under the headers of their sections. Each
file starts with two lines, its copyright and its licence, before the output
of the tool; the script skips them as it skips every line that it does not
parse. The tests check that image, copies of it changed by hand to break each
rule for each function in turn or to move a call, and the script itself, which
they run with stand-ins for nm and objdump that print the fixture, the same
stand-ins as the tests of check_usb_early_wraps.py.
"""

import dataclasses
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Sequence
from pathlib import Path

import check_usb_drive_wrap
from check_usb_drive_wrap import Drive
from check_usb_early_wraps import parse_branches, parse_symbols
from test_check_usb_early_wraps import OUTPUTS, STAND_IN, changed

SCRIPT = Path(__file__).resolve().with_name("check_usb_drive_wrap.py")
FIXTURE = SCRIPT.parent / "fixtures" / "usb_drive_wrap" / "app"
CLASS = "/workdir/zephyr/subsys/usb/device_next/class/usbd_msc.c"
OTHER = "/workdir/zephyr/subsys/usb/device_next/class/other.c:1"
THREAD = f"10003f18 t usbd_msc_thread\t{CLASS}:718"
# A function of usbd_msc.c in the fixture that branches to no wrapped function and no wrap.
QUEUE_WRITE = "1000df92 <msc_queue_write>:"


@dataclasses.dataclass(frozen=True)
class Wrapped:
    """A wrapped function in the image of the fixture, and the call of its wrap there."""

    name: str
    address: str  # of the function itself
    wrap: str  # the address of its wrap
    caller: str  # the function of usbd_msc.c that calls the wrap
    call: str  # the address of that call
    passes: str  # what passes the library by when the class calls past the wrap

    @property
    def line(self) -> str:
        """Return the line of disassembly.txt with the call of the wrap."""
        return f"{self.call}:\tbl\t{self.wrap} <__wrap_{self.name}>"

    @property
    def bypass(self) -> str:
        """Return that line with the call past the wrap, to the function itself."""
        return f"{self.call}:\tbl\t{self.address} <{self.name}>"

    @property
    def no_wrap(self) -> str:
        """Return the failure of condition 1 for the function."""
        return (
            f"condition 1: no function of usbd_msc.c branches to __wrap_{self.name}, so "
            f"{self.passes} the library by"
        )

    def past_wrap(self, caller: str, where: str) -> str:
        """Return the failure of condition 2 for a branch of caller to the function."""
        return (
            f"condition 2: {caller} in {CLASS} branches to {self.name} past "
            f"__wrap_{self.name} ({where})"
        )

    @property
    def bypassed(self) -> str:
        """Return the failure of condition 2 for the call past the wrap of bypass."""
        return self.past_wrap(
            self.caller, f"{int(self.call, 16):#x}: bl {self.address} <{self.name}>"
        )


CMD = Wrapped(
    name="scsi_cmd",
    address="100043dc",
    wrap="100074e8",
    caller="usbd_msc_thread",
    call="10004002",
    passes="the command blocks of the host pass",
)
READ = Wrapped(
    name="scsi_read_data",
    address="1000e17c",
    wrap="10011d0a",
    caller="msc_process_read",
    call="1000df82",
    passes="the data that the host reads passes",
)
WRITE = Wrapped(
    name="scsi_write_data",
    address="1000e19c",
    wrap="10011d1a",
    caller="usbd_msc_thread",
    call="1000414c",
    passes="the data that the host writes passes",
)
ALL = (CMD, READ, WRITE)


def verdict(**callers: str) -> str:
    """Return the verdict on the image of the fixture, with the callers of some wraps changed."""
    calls = "; ".join(
        f"__wrap_{wrapped.name} from {callers.get(wrapped.name, wrapped.caller)}" for wrapped in ALL
    )
    return f"23 symbols in code of {CLASS}; {calls}"


SOUND = verdict()


def read_fixture(file: str) -> str:
    """Return a file of the fixture."""
    return (FIXTURE / file).read_text(encoding="utf-8")


def analyse(symbols: str, code: str) -> Drive | None:
    """Run the checks on the outputs of the tools, as the script does for one image."""
    parsed = parse_symbols(symbols)
    if not check_usb_drive_wrap.holds_class(parsed):
        return None
    return check_usb_drive_wrap.check_calls(parsed, parse_branches(code))


def checked(symbols: str | None = None, code: str | None = None) -> Drive:
    """Return the result for the fixture with the output of a tool replaced."""
    drive = analyse(
        read_fixture("nm.txt") if symbols is None else symbols,
        read_fixture("disassembly.txt") if code is None else code,
    )
    assert drive is not None
    return drive


def in_queue_write(code: str, branch: str) -> str:
    """Return code with a branch added to msc_queue_write, at 0x1000dfa0."""
    return changed(code, QUEUE_WRITE, f"{QUEUE_WRITE}\n1000dfa0:\t{branch}")


class FixtureTest(unittest.TestCase):
    """The checks on the image of the fixture and on changed copies of it."""

    def test_sound(self) -> None:
        drive = checked()
        self.assertEqual(drive.failures, [])
        self.assertEqual(check_usb_drive_wrap.describe(drive), SOUND)

    def test_class_past_the_wrap(self) -> None:
        # Both conditions fail for the function, and for no other.
        for wrapped in ALL:
            with self.subTest(wrapped.name):
                code = changed(read_fixture("disassembly.txt"), wrapped.line, wrapped.bypass)
                drive = checked(code=code)
                self.assertEqual(drive.failures, [wrapped.no_wrap, wrapped.bypassed])
                self.assertEqual(
                    check_usb_drive_wrap.describe(drive), verdict(**{wrapped.name: "nothing"})
                )

    def test_branch_kinds(self) -> None:
        # A branch past the wrap fails condition 2 alone, beside the call through the wrap.
        for wrapped in ALL:
            target = f"{wrapped.address} <{wrapped.name}>"
            for mnemonic, operands in (
                ("b.w", target),
                ("bne.n", target),
                ("cbz", f"r0, {target}"),
                ("blx", target),
            ):
                with self.subTest(wrapped=wrapped.name, mnemonic=mnemonic):
                    code = in_queue_write(
                        read_fixture("disassembly.txt"), f"{mnemonic}\t{operands}"
                    )
                    where = f"0x1000dfa0: {mnemonic} {operands}"
                    self.assertEqual(
                        checked(code=code).failures,
                        [wrapped.past_wrap("msc_queue_write", where)],
                    )

    def test_call_inlined_elsewhere(self) -> None:
        # The call may move into another function of the class's file.
        for wrapped in ALL:
            with self.subTest(wrapped.name):
                code = changed(read_fixture("disassembly.txt"), wrapped.line, "")
                code = in_queue_write(code, f"bl\t{wrapped.wrap} <__wrap_{wrapped.name}>")
                drive = checked(code=code)
                self.assertEqual(drive.failures, [])
                self.assertEqual(
                    check_usb_drive_wrap.describe(drive),
                    verdict(**{wrapped.name: "msc_queue_write"}),
                )

    def test_no_call(self) -> None:
        # Without a call of the wrap, condition 1 fails alone.
        for wrapped in ALL:
            with self.subTest(wrapped.name):
                code = changed(read_fixture("disassembly.txt"), wrapped.line, "")
                drive = checked(code=code)
                self.assertEqual(drive.failures, [wrapped.no_wrap])
                self.assertEqual(
                    check_usb_drive_wrap.describe(drive), verdict(**{wrapped.name: "nothing"})
                )

    def test_no_call_of_any_wrap(self) -> None:
        code = read_fixture("disassembly.txt")
        for wrapped in ALL:
            code = changed(code, wrapped.line, "")
        self.assertEqual(checked(code=code).failures, [wrapped.no_wrap for wrapped in ALL])

    def test_wrap_reached_from_another_file(self) -> None:
        # Only a call from the class's file counts.
        for caller, symbol, line in (
            ("usbd_msc_thread", "10003f18 t usbd_msc_thread", 718),
            ("msc_process_read", "1000df38 t msc_process_read", 421),
        ):
            with self.subTest(caller):
                symbols = changed(
                    read_fixture("nm.txt"), f"{symbol}\t{CLASS}:{line}", f"{symbol}\t{OTHER}"
                )
                self.assertEqual(
                    checked(symbols=symbols).failures,
                    [wrapped.no_wrap for wrapped in ALL if wrapped.caller == caller],
                )

    def test_wrap_calling_the_original(self) -> None:
        # Each wrap branches to its function, from another file: that is its job.
        lines = read_fixture("disassembly.txt").splitlines()
        for line in (
            "1000755c:\tb.w\t100043dc <scsi_cmd>",
            "10011d0c:\tbl\t1000e17c <scsi_read_data>",
            "10011d1c:\tbl\t1000e19c <scsi_write_data>",
        ):
            self.assertIn(line, lines)
        self.assertEqual(checked().failures, [])

    def test_no_debug_information(self) -> None:
        symbols = "".join(
            line.split("\t")[0] + "\n" for line in read_fixture("nm.txt").splitlines()
        )
        drive = checked(symbols=symbols)
        self.assertEqual(
            drive.failures,
            [
                "the debug information names usbd_msc.c for no symbol in code, so the code of "
                "the class is not known"
            ],
        )
        self.assertEqual(check_usb_drive_wrap.describe(drive), "no code of usbd_msc.c")

    def test_image_without_the_class(self) -> None:
        symbols = changed(read_fixture("nm.txt"), THREAD, "")
        self.assertIsNone(analyse(symbols, read_fixture("disassembly.txt")))

    def test_thread_named_as_data(self) -> None:
        # Only a function counts as the class's thread.
        self.assertFalse(
            check_usb_drive_wrap.holds_class(
                parse_symbols(f"20000000 D usbd_msc_thread\t{CLASS}:1\n")
            )
        )


class CommandTest(unittest.TestCase):
    """The script on images whose tools are stand-ins that print a fixture."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-usb-drive-wrap-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        tools = self.root / "bin"
        tools.mkdir()
        for tool in OUTPUTS:
            path = tools / tool
            path.write_text(
                f"#!{sys.executable}\nOUTPUTS = {OUTPUTS!r}\n{STAND_IN}", encoding="utf-8"
            )
            path.chmod(0o755)
        self.tools = tools

    def image(self, name: str, fixture: Path = FIXTURE) -> str:
        """Return a zephyr.elf in a build of its own whose tools print a fixture directory."""
        build = self.root / name
        (build / "zephyr").mkdir(parents=True)
        (build / "CMakeCache.txt").write_text(
            f"CMAKE_NM:FILEPATH={self.tools / 'nm'}\n"
            f"CMAKE_OBJDUMP:FILEPATH={self.tools / 'objdump'}\n",
            encoding="utf-8",
        )
        elf = build / "zephyr" / "zephyr.elf"
        elf.write_text(f"{fixture}\n", encoding="utf-8")
        return str(elf)

    def copy(self, name: str, file: str, old: str, new: str) -> Path:
        """Return a copy of the fixture with one line of one file replaced."""
        fixture = self.root / name
        shutil.copytree(FIXTURE, fixture)
        path = fixture / file
        path.write_text(changed(path.read_text(encoding="utf-8"), old, new), encoding="utf-8")
        return fixture

    def without_class(self) -> Path:
        """Return a copy of the fixture whose image holds no class's thread."""
        return self.copy("fixture-without-class", "nm.txt", THREAD, "")

    def run_script(self, *images: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), *images],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "PYTHONIOENCODING": "utf-8"},
        )

    def assertRun(self, images: Sequence[str], status: int, *lines: str) -> None:
        result = self.run_script(*images)
        expected = "".join(f"{line}\n" for line in lines)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (status, expected, ""))

    def test_sound_image(self) -> None:
        elf = self.image("sound")
        self.assertRun([elf], 0, f"PASS {elf}: {SOUND}", "1 image checked")

    def test_failing_images(self) -> None:
        # An image fails when the class calls any one of the three functions past its wrap.
        sound = self.image("sound")
        images = [sound]
        lines = [f"PASS {sound}: {SOUND}"]
        for wrapped in ALL:
            name = f"bypass-{wrapped.name}"
            fixture = self.copy(name, "disassembly.txt", wrapped.line, wrapped.bypass)
            bypass = self.image(f"{name}-build", fixture)
            images.append(bypass)
            lines += [
                f"FAIL {bypass}: {verdict(**{wrapped.name: 'nothing'})}",
                f"  {wrapped.no_wrap}",
                f"  {wrapped.bypassed}",
            ]
        self.assertRun(images, 1, *lines, "3 of 4 images failed")

    def test_image_without_the_class(self) -> None:
        elf = self.image("skipped", self.without_class())
        self.assertRun(
            [elf],
            1,
            f"SKIP {elf}: no mass storage class",
            "no image checked: no image holds the class, 1 skipped",
        )

    def test_image_without_the_class_beside_one_with_it(self) -> None:
        skipped = self.image("skipped", self.without_class())
        sound = self.image("sound")
        self.assertRun(
            [skipped, sound],
            0,
            f"SKIP {skipped}: no mass storage class",
            f"PASS {sound}: {SOUND}",
            "1 image checked, 1 skipped",
        )

    def test_no_image(self) -> None:
        self.assertRun([], 1, "no image checked: no image holds the class")

    def test_build_without_a_cache(self) -> None:
        elf = self.root / "loose" / "zephyr.elf"
        elf.parent.mkdir()
        elf.write_text("", encoding="utf-8")
        result = self.run_script(str(elf))
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        self.assertTrue(
            result.stdout.startswith(f"FAIL {elf}: cannot read {self.root / 'CMakeCache.txt'}: "),
            result.stdout,
        )
        self.assertTrue(result.stdout.endswith("\n1 of 1 image failed\n"), result.stdout)

    def test_usage_error(self) -> None:
        result = self.run_script("--all")
        self.assertEqual((result.returncode, result.stdout), (2, ""))
        self.assertIn("unrecognized arguments: --all", result.stderr)


if __name__ == "__main__":
    unittest.main()
