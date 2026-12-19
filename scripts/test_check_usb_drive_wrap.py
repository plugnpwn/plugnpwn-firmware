# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_usb_drive_wrap.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. fixtures/usb_drive_wrap/app holds what the nm and the
objdump of the Zephyr SDK printed for the application's image, built for
plugnpwn/rp2350a/m33_0, with the source paths moved under /workdir and the
path of the image left out: nm.txt keeps the lines of nm -l --defined-only for
the symbols in code of usbd_msc.c, scsi_cmd and its wrap; disassembly.txt keeps
the lines of objdump -d --no-show-raw-insn that start those symbols of
usbd_msc.c, their branches to scsi_cmd and to its wrap, and the wrap whole,
under the headers of their sections. Each file starts with two lines, its
copyright and its licence, before the output of the tool; the script skips
them as it skips every line that it does not parse. The tests check that
image, copies of it changed by hand to break one rule each, and the script
itself, which they run with stand-ins for nm and objdump that print the
fixture, the same stand-ins as the tests of check_usb_early_wraps.py.
"""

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
SOUND = f"23 symbols in code of {CLASS}; __wrap_scsi_cmd from usbd_msc_thread"
CALL = "10003a9a:\tbl\t10006e58 <__wrap_scsi_cmd>"
NO_WRAP = (
    "condition 1: no function of usbd_msc.c branches to __wrap_scsi_cmd, so the command "
    "blocks of the host pass the library by"
)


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


class FixtureTest(unittest.TestCase):
    """The checks on the image of the fixture and on changed copies of it."""

    def test_sound(self) -> None:
        drive = checked()
        self.assertEqual(drive.failures, [])
        self.assertEqual(check_usb_drive_wrap.describe(drive), SOUND)

    def test_class_past_the_wrap(self) -> None:
        code = changed(read_fixture("disassembly.txt"), CALL, "10003a9a:\tbl\t10003e74 <scsi_cmd>")
        self.assertEqual(
            checked(code=code).failures,
            [
                NO_WRAP,
                f"condition 2: usbd_msc_thread in {CLASS} branches to scsi_cmd past "
                "__wrap_scsi_cmd (0x10003a9a: bl 10003e74 <scsi_cmd>)",
            ],
        )

    def test_branch_kinds(self) -> None:
        # A branch past the wrap counts beside one through it.
        for mnemonic, operands in (
            ("b.w", "10003e74 <scsi_cmd>"),
            ("bne.n", "10003e74 <scsi_cmd>"),
            ("cbz", "r0, 10003e74 <scsi_cmd>"),
            ("blx", "10003e74 <scsi_cmd>"),
        ):
            with self.subTest(mnemonic):
                code = changed(
                    read_fixture("disassembly.txt"),
                    "1000d724 <msc_process_read>:",
                    f"1000d724 <msc_process_read>:\n1000d740:\t{mnemonic}\t{operands}",
                )
                self.assertEqual(
                    checked(code=code).failures,
                    [
                        f"condition 2: msc_process_read in {CLASS} branches to scsi_cmd past "
                        f"__wrap_scsi_cmd (0x1000d740: {mnemonic} {operands})"
                    ],
                )

    def test_call_inlined_elsewhere(self) -> None:
        # The call may move into another function of the class's file.
        code = changed(read_fixture("disassembly.txt"), CALL, "")
        code = changed(
            code,
            "1000d724 <msc_process_read>:",
            "1000d724 <msc_process_read>:\n1000d740:\tbl\t10006e58 <__wrap_scsi_cmd>",
        )
        drive = checked(code=code)
        self.assertEqual(drive.failures, [])
        self.assertEqual(
            check_usb_drive_wrap.describe(drive),
            f"23 symbols in code of {CLASS}; __wrap_scsi_cmd from msc_process_read",
        )

    def test_no_call(self) -> None:
        code = changed(read_fixture("disassembly.txt"), CALL, "")
        drive = checked(code=code)
        self.assertEqual(drive.failures, [NO_WRAP])
        self.assertEqual(
            check_usb_drive_wrap.describe(drive),
            f"23 symbols in code of {CLASS}; __wrap_scsi_cmd from nothing",
        )

    def test_wrap_reached_from_another_file(self) -> None:
        # Only a call from the class's file counts.
        symbols = changed(
            read_fixture("nm.txt"),
            f"100039b0 t usbd_msc_thread\t{CLASS}:718",
            "100039b0 t usbd_msc_thread\t/workdir/zephyr/subsys/usb/device_next/class/other.c:1",
        )
        self.assertEqual(checked(symbols=symbols).failures, [NO_WRAP])

    def test_wrap_calling_the_original(self) -> None:
        # The wrap itself branches to scsi_cmd, from another file: that is its job.
        self.assertIn("10006ecc:\tb.w\t10003e74 <scsi_cmd>", read_fixture("disassembly.txt"))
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
        symbols = changed(read_fixture("nm.txt"), f"100039b0 t usbd_msc_thread\t{CLASS}:718", "")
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
        return self.copy(
            "fixture-without-class", "nm.txt", f"100039b0 t usbd_msc_thread\t{CLASS}:718", ""
        )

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

    def test_failing_image(self) -> None:
        sound = self.image("sound")
        fixture = self.copy("bypass", "disassembly.txt", CALL, "10003a9a:\tbl\t10003e74 <scsi_cmd>")
        bypass = self.image("bypass-build", fixture)
        self.assertRun(
            [sound, bypass],
            1,
            f"PASS {sound}: {SOUND}",
            f"FAIL {bypass}: 23 symbols in code of {CLASS}; __wrap_scsi_cmd from nothing",
            f"  {NO_WRAP}",
            f"  condition 2: usbd_msc_thread in {CLASS} branches to scsi_cmd past "
            "__wrap_scsi_cmd (0x10003a9a: bl 10003e74 <scsi_cmd>)",
            "1 of 2 images failed",
        )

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
