# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_usb_early_wraps.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. fixtures/usb_early_wraps/early_connect holds what the
nm and the objdump of the Zephyr SDK printed for the image of the early
connect's board test, built for plugnpwn/rp2350a/m33_0, with the source paths
moved under /workdir and the path of the image left out: nm.txt keeps the
lines of nm -l --defined-only for the five wrapped functions, their wraps, the
symbols of the early connect and the functions of disassembly.txt, which keeps
the functions of objdump -d --no-show-raw-insn that branch to the wrapped
functions or to their wraps: those of this repository whole, and of each one
of Zephyr only the line that starts it and its branches to the wraps. Each
file starts with two lines, its copyright and its licence, before the output
of the tool; the script skips them as it skips every line that it does not
parse. The tests check that image, copies of it changed by hand to break one
rule each, and the script itself, which they run with stand-ins for nm and
objdump that print the fixture.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Sequence
from pathlib import Path

import check_usb_early_wraps
from check_usb_early_wraps import Wraps

SCRIPT = Path(__file__).resolve().with_name("check_usb_early_wraps.py")
FIXTURE = SCRIPT.parent / "fixtures" / "usb_early_wraps" / "early_connect"
OWN = "/workdir/plugnpwn-firmware/lib/usb_early/usb_early.c"
DRIVER = "/workdir/zephyr/drivers/usb/udc/udc_rpi_pico.c"
SOUND = (
    f"wraps in {OWN}; branches from it to udc_init 3, udc_enable 3, udc_shutdown 4, "
    "udc_setup_received 1, usbd_enable 1; __wrap_udc_setup_received from udc_rpi_pico_thread_0; "
    "__wrap_usbd_enable from main"
)
NO_SETUP = (
    f"condition 3: no function outside {OWN} branches to __wrap_udc_setup_received, so the "
    "controller driver does not pass the SETUP packets on through it"
)
NO_ENABLE = (
    f"condition 4: no function outside {OWN} branches to __wrap_usbd_enable, so nothing enables "
    "the stack through it"
)

# The options of the tools, as the script passes them before the image, and the fixture file
# that each stand-in prints for them.
OUTPUTS = {
    "nm": {"-l --defined-only": "nm.txt"},
    "objdump": {"-d --no-show-raw-insn": "disassembly.txt"},
}

# A stand-in for nm or objdump, after the line OUTPUTS = {...}. The image that it gets holds
# the path of a fixture directory; the stand-in prints the file that its options select there.
STAND_IN = """\
import sys
from pathlib import Path

tool = Path(sys.argv[0]).name
*options, image = sys.argv[1:]
name = OUTPUTS[tool].get(" ".join(options))
if name is None:
    sys.exit(f"{tool}: unexpected options {options}")
fixture = Path(Path(image).read_text(encoding="utf-8").strip())
sys.stdout.write((fixture / name).read_text(encoding="utf-8"))
"""


def read_fixture(file: str) -> str:
    """Return a file of the fixture."""
    return (FIXTURE / file).read_text(encoding="utf-8")


def changed(text: str, old: str, new: str) -> str:
    """Return text with the one line old replaced by new."""
    lines = text.splitlines(keepends=True)
    matching = [index for index, line in enumerate(lines) if line.rstrip("\n") == old]
    assert len(matching) == 1, old
    lines[matching[0]] = f"{new}\n" if new else ""
    return "".join(lines)


def analyse(symbols: str, code: str) -> Wraps | None:
    """Run the checks on the outputs of the tools, as the script does for one image."""
    parsed = check_usb_early_wraps.parse_symbols(symbols)
    wraps = check_usb_early_wraps.find_wraps(parsed)
    if wraps is not None and wraps.source is not None:
        check_usb_early_wraps.check_branches(
            wraps, parsed, check_usb_early_wraps.parse_branches(code)
        )
    return wraps


def failures(symbols: str | None = None, code: str | None = None) -> list[str]:
    """Return the failures of the fixture with the output of a tool replaced."""
    wraps = analyse(
        read_fixture("nm.txt") if symbols is None else symbols,
        read_fixture("disassembly.txt") if code is None else code,
    )
    assert wraps is not None
    return wraps.failures


class ParseTest(unittest.TestCase):
    """The parsers of the output of the tools."""

    def test_symbols(self) -> None:
        symbols = check_usb_early_wraps.parse_symbols(
            "10007ad2 T udc_init\t/workdir/zephyr/drivers/usb/udc/udc_common.c:898\n"
            "10000100 t no_source\n"
            "20000000 B __bss_start\n"
            "not a symbol\n"
        )
        self.assertEqual(
            [(symbol.address, symbol.kind, symbol.name, symbol.source) for symbol in symbols],
            [
                (0x10007AD2, "T", "udc_init", "/workdir/zephyr/drivers/usb/udc/udc_common.c"),
                (0x10000100, "t", "no_source", None),
                (0x20000000, "B", "__bss_start", None),
            ],
        )

    def test_branches(self) -> None:
        branches = check_usb_early_wraps.parse_branches(
            "10000000 <caller>:\n"
            "10000000:\tbl\t10007ad2 <udc_init>\n"
            "10000004:\tb.w\t10007a42 <udc_enable>\n"
            "10000008:\tbeq.n\t10000000 <caller>\n"
            "1000000a:\tcbz\tr0, 10007b30 <udc_shutdown>\n"
            "1000000c:\tbx\tlr\n"
            "1000000e:\tblx\tr3\n"
            "10000010:\tldr\tr0, [pc, #4]\t@ (10000018 <caller+0x18>)\n"
            "10000012:\tbne.w\t10007550 <udc_setup_received>\n"
        )
        self.assertEqual(
            [(branch.caller, branch.target, branch.where) for branch in branches],
            [
                ("caller", 0x10007AD2, "0x10000000: bl 10007ad2 <udc_init>"),
                ("caller", 0x10007A42, "0x10000004: b.w 10007a42 <udc_enable>"),
                ("caller", 0x10000000, "0x10000008: beq.n 10000000 <caller>"),
                ("caller", 0x10007B30, "0x1000000a: cbz r0, 10007b30 <udc_shutdown>"),
                ("caller", 0x10007550, "0x10000012: bne.w 10007550 <udc_setup_received>"),
            ],
        )


class FixtureTest(unittest.TestCase):
    """The checks on the image of the fixture and on changed copies of it."""

    def test_sound(self) -> None:
        wraps = analyse(read_fixture("nm.txt"), read_fixture("disassembly.txt"))
        assert wraps is not None
        self.assertEqual(wraps.failures, [])
        self.assertEqual(check_usb_early_wraps.describe(wraps), SOUND)

    def test_driver_past_the_wrap(self) -> None:
        code = changed(
            read_fixture("disassembly.txt"),
            "100082e6:\tbl\t10003528 <__wrap_udc_setup_received>",
            "100082e6:\tbl\t10007550 <udc_setup_received>",
        )
        self.assertEqual(
            failures(code=code),
            [
                f"condition 2: udc_rpi_pico_thread_0 in {DRIVER} branches to udc_setup_received "
                "past __wrap_udc_setup_received (0x100082e6: bl 10007550 <udc_setup_received>)",
                NO_SETUP,
            ],
        )

    def test_stack_enabled_past_the_wrap(self) -> None:
        code = changed(
            read_fixture("disassembly.txt"),
            "10000970:\tbl\t10003660 <__wrap_usbd_enable>",
            "10000970:\tbl\t10006450 <usbd_enable>",
        )
        self.assertEqual(
            failures(code=code),
            [
                "condition 2: main in /workdir/plugnpwn-firmware/tests/lib/usb_early/board/src/"
                "main.c branches to usbd_enable past __wrap_usbd_enable "
                "(0x10000970: bl 10006450 <usbd_enable>)",
                NO_ENABLE,
            ],
        )

    def test_controller_initialised_past_the_wrap(self) -> None:
        code = changed(
            read_fixture("disassembly.txt"),
            "10001fbe:\tbl\t100033ac <__wrap_udc_init>",
            "10001fbe:\tbl\t10007ad2 <udc_init>",
        )
        self.assertEqual(
            failures(code=code),
            [
                "condition 2: usbd_device_init_core in /workdir/zephyr/subsys/usb/device_next/"
                "usbd_core.c branches to udc_init past __wrap_udc_init "
                "(0x10001fbe: bl 10007ad2 <udc_init>)"
            ],
        )

    def test_branch_kinds(self) -> None:
        for mnemonic, operands in (
            ("b.w", "10007b30 <udc_shutdown>"),
            ("bne.n", "10007b30 <udc_shutdown>"),
            ("cbnz", "r0, 10007b30 <udc_shutdown>"),
            ("blx", "10007b30 <udc_shutdown>"),
        ):
            with self.subTest(mnemonic):
                code = changed(
                    read_fixture("disassembly.txt"),
                    "10006906:\tb.w\t100034d4 <__wrap_udc_shutdown>",
                    f"10006906:\t{mnemonic}\t{operands}",
                )
                self.assertEqual(
                    failures(code=code),
                    [
                        "condition 2: usbd_device_shutdown_core in /workdir/zephyr/subsys/usb/"
                        "device_next/usbd_core.c branches to udc_shutdown past "
                        f"__wrap_udc_shutdown (0x10006906: {mnemonic} {operands})"
                    ],
                )

    def test_loop_in_a_wrapped_function(self) -> None:
        # A branch back to the start of the function that holds it is no call.
        code = read_fixture("disassembly.txt") + (
            "\n10007b30 <udc_shutdown>:\n"
            "10007b30:\tpush\t{r4, lr}\n"
            "10007b32:\tcbz\tr0, 10007b30 <udc_shutdown>\n"
            "10007b34:\tpop\t{r4, pc}\n"
        )
        self.assertEqual(failures(code=code), [])

    def test_caller_without_a_source_file(self) -> None:
        code = read_fixture("disassembly.txt") + (
            "\n10009000 <unknown>:\n10009000:\tb.w\t10007ad2 <udc_init>\n"
        )
        self.assertEqual(
            failures(code=code),
            [
                "condition 2: unknown in a file that the debug information does not name "
                "branches to udc_init past __wrap_udc_init (0x10009000: b.w 10007ad2 <udc_init>)"
            ],
        )

    def test_driver_in_the_early_connect(self) -> None:
        # A caller of a wrap that lies in the early connect itself does not count.
        symbols = changed(
            read_fixture("nm.txt"),
            f"1000827c t udc_rpi_pico_thread_0\t{DRIVER}:1226",
            f"1000827c t udc_rpi_pico_thread_0\t{OWN}:1",
        )
        self.assertEqual(failures(symbols=symbols), [NO_SETUP])

    def test_no_debug_information(self) -> None:
        symbols = "".join(
            line.split("\t")[0] + "\n" for line in read_fixture("nm.txt").splitlines()
        )
        wraps = analyse(symbols, read_fixture("disassembly.txt"))
        assert wraps is not None
        self.assertEqual(
            wraps.failures,
            [
                "condition 1: the debug information names no source file for __wrap_udc_init, "
                "__wrap_udc_enable, __wrap_udc_shutdown, __wrap_udc_setup_received, "
                "__wrap_usbd_enable, so the functions of the early connect are not known"
            ],
        )
        self.assertEqual(
            check_usb_early_wraps.describe(wraps),
            "wraps __wrap_udc_init, __wrap_udc_enable, __wrap_udc_shutdown, "
            "__wrap_udc_setup_received, __wrap_usbd_enable",
        )

    def test_wraps_in_two_files(self) -> None:
        other = "/workdir/plugnpwn-firmware/lib/usb_early/other.c"
        symbols = changed(
            read_fixture("nm.txt"),
            f"10003660 T __wrap_usbd_enable\t{OWN}:717",
            f"10003660 T __wrap_usbd_enable\t{other}:1",
        )
        self.assertEqual(
            failures(symbols=symbols),
            [f"condition 1: the wraps come from more than one source file: {other}, {OWN}"],
        )

    def test_image_without_the_wraps(self) -> None:
        symbols = "".join(
            line + "\n" for line in read_fixture("nm.txt").splitlines() if "__wrap_" not in line
        )
        self.assertIsNone(analyse(symbols, read_fixture("disassembly.txt")))

    def test_wrap_named_as_data(self) -> None:
        # Only a function counts as a wrap.
        self.assertIsNone(
            check_usb_early_wraps.find_wraps(
                check_usb_early_wraps.parse_symbols(f"20000000 D __wrap_udc_init\t{OWN}:1\n")
            )
        )


class CommandTest(unittest.TestCase):
    """The script on images whose tools are stand-ins that print a fixture."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-usb-early-wraps-")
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

    def image(self, name: str, fixture: Path = FIXTURE, cache: str | None = None) -> str:
        """Return a zephyr.elf in a build of its own whose tools print a fixture directory."""
        build = self.root / name
        (build / "zephyr").mkdir(parents=True)
        if cache is None:
            cache = (
                f"CMAKE_NM:FILEPATH={self.tools / 'nm'}\n"
                f"CMAKE_OBJDUMP:FILEPATH={self.tools / 'objdump'}\n"
            )
        (build / "CMakeCache.txt").write_text(cache, encoding="utf-8")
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

    def without_wraps(self) -> Path:
        """Return a copy of the fixture whose image holds none of the wraps."""
        fixture = self.root / "fixture-without-wraps"
        shutil.copytree(FIXTURE, fixture)
        nm = fixture / "nm.txt"
        lines = nm.read_text(encoding="utf-8").splitlines(keepends=True)
        nm.write_text("".join(line for line in lines if "__wrap_" not in line), encoding="utf-8")
        return fixture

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
        fixture = self.copy(
            "bypass",
            "disassembly.txt",
            "10001fbe:\tbl\t100033ac <__wrap_udc_init>",
            "10001fbe:\tbl\t10007ad2 <udc_init>",
        )
        bypass = self.image("bypass-build", fixture)
        self.assertRun(
            [sound, bypass],
            1,
            f"PASS {sound}: {SOUND}",
            f"FAIL {bypass}: {SOUND}",
            "  condition 2: usbd_device_init_core in /workdir/zephyr/subsys/usb/device_next/"
            "usbd_core.c branches to udc_init past __wrap_udc_init "
            "(0x10001fbe: bl 10007ad2 <udc_init>)",
            "1 of 2 images failed",
        )

    def test_images_without_the_wraps(self) -> None:
        fixture = self.without_wraps()
        first = self.image("first", fixture)
        second = self.image("second", fixture)
        self.assertRun(
            [first, second],
            1,
            f"SKIP {first}: none of the wraps",
            f"SKIP {second}: none of the wraps",
            "no image checked: no image holds the wraps, 2 skipped",
        )

    def test_image_without_the_wraps_beside_one_with_them(self) -> None:
        skipped = self.image("skipped", self.without_wraps())
        sound = self.image("sound")
        self.assertRun(
            [skipped, sound],
            0,
            f"SKIP {skipped}: none of the wraps",
            f"PASS {sound}: {SOUND}",
            "1 image checked, 1 skipped",
        )

    def test_no_image(self) -> None:
        self.assertRun([], 1, "no image checked: no image holds the wraps")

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

    def test_cache_without_the_tools(self) -> None:
        elf = self.image("sound", cache="CMAKE_NM:FILEPATH=\n")
        cache = self.root / "sound" / "CMakeCache.txt"
        self.assertRun(
            [elf],
            1,
            f"FAIL {elf}: {cache} names no CMAKE_NM and no CMAKE_OBJDUMP",
            "1 of 1 image failed",
        )

    def test_failing_tool(self) -> None:
        elf = self.image("sound", self.root / "missing")
        result = self.run_script(elf)
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        self.assertTrue(
            result.stdout.startswith(
                f"FAIL {elf}: {self.tools / 'nm'} -l --defined-only {elf} failed with status 1: "
            ),
            result.stdout,
        )

    def test_usage_error(self) -> None:
        result = self.run_script("--all")
        self.assertEqual((result.returncode, result.stdout), (2, ""))
        self.assertIn("unrecognized arguments: --all", result.stderr)


if __name__ == "__main__":
    unittest.main()
