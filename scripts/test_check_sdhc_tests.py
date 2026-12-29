# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_sdhc_tests.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. fixtures/sdhc_tests/twister.json is the JSON report
of the twister call that runs the SD host driver's tests of the pinned Zephyr
tree on qemu_cortex_m3, rpi_pico2/rp2350a/m33_0 and rpi_pico/rp2040 with
--integration, as the workflow makes it. The file leaves out the options of
the run that the workflow's call does not pass, the job count and the list of
modules, and keeps only two cases of each configuration. JSON has no
comments, so the file carries no copyright line. The tests check that report,
copies of it changed to break or to keep one condition each, and the script's
handling of a report that it cannot read.
"""

import copy
import json
import os
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Callable, Sequence
from pathlib import Path
from typing import Any

import check_sdhc_tests

SCRIPT = Path(__file__).resolve().with_name("check_sdhc_tests.py")
FIXTURE = SCRIPT.parent / "fixtures" / "sdhc_tests" / "twister.json"
LOGIC = "drivers.sdhc.rpi_pico_pio.logic"
BUILD = "drivers.sdhc.rpi_pico_pio.build"
ONE_LINE = "drivers.sdhc.rpi_pico_pio.build.one_line"
QEMU = "qemu_cortex_m3/ti_lm3s6965"
PICO2 = "rpi_pico2/rp2350a/m33_0"
PICO = "rpi_pico/rp2040"
SOUND = (
    f"PASS {LOGIC} on qemu_cortex_m3: {QEMU} passed",
    f"PASS {BUILD} on {PICO2}: not run",
    f"PASS {BUILD} on {PICO}: not run",
    f"PASS {ONE_LINE} on {PICO2}: not run",
)


def read_fixture() -> dict[str, Any]:
    """Return the report of the fixture."""
    return json.loads(FIXTURE.read_text(encoding="utf-8"))


def suite(report: dict[str, Any], name: str, platform: str) -> dict[str, Any]:
    """Return the one entry of a report for a scenario on a platform."""
    (found,) = [
        entry
        for entry in report["testsuites"]
        if entry["name"] == name and entry["platform"] == platform
    ]
    return found


class CommandTest(unittest.TestCase):
    """The script on the report of the fixture and on changed copies of it."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-sdhc-tests-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()

    def report(self, change: Callable[[dict[str, Any]], None] | None = None) -> str:
        """Return the path of a copy of the fixture's report, changed by a function."""
        report = copy.deepcopy(read_fixture())
        if change is not None:
            change(report)
        path = self.root / "twister.json"
        path.write_text(json.dumps(report, indent=4), encoding="utf-8")
        return str(path)

    def run_script(self, *arguments: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), *arguments],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "PYTHONIOENCODING": "utf-8"},
        )

    def assertRun(self, arguments: Sequence[str], status: int, *lines: str) -> None:
        result = self.run_script(*arguments)
        expected = "".join(f"{line}\n" for line in lines)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (status, expected, ""))

    def test_fixture(self) -> None:
        self.assertRun([str(FIXTURE)], 0, *SOUND, "4 configurations checked")

    def test_passed_logic_entry_on_the_bare_board(self) -> None:
        def change(report: dict[str, Any]) -> None:
            suite(report, LOGIC, QEMU)["platform"] = "qemu_cortex_m3"

        self.assertRun(
            [self.report(change)],
            0,
            f"PASS {LOGIC} on qemu_cortex_m3: qemu_cortex_m3 passed",
            *SOUND[1:],
            "4 configurations checked",
        )

    def test_passed_build_entry(self) -> None:
        def change(report: dict[str, Any]) -> None:
            suite(report, BUILD, PICO)["status"] = "passed"

        self.assertRun(
            [self.report(change)],
            0,
            *SOUND[:2],
            f"PASS {BUILD} on {PICO}: passed",
            SOUND[3],
            "4 configurations checked",
        )

    def test_missing_logic_entry(self) -> None:
        def change(report: dict[str, Any]) -> None:
            report["testsuites"].remove(suite(report, LOGIC, QEMU))

        self.assertRun(
            [self.report(change)],
            1,
            f"FAIL {LOGIC} on qemu_cortex_m3: no entry",
            *SOUND[1:],
            "1 of 4 configurations failed",
        )

    def test_logic_entry_on_another_platform(self) -> None:
        for platform in ("native_sim/native", "qemu_cortex_m33/x"):
            with self.subTest(platform):

                def change(report: dict[str, Any], platform: str = platform) -> None:
                    suite(report, LOGIC, QEMU)["platform"] = platform

                self.assertRun(
                    [self.report(change)],
                    1,
                    f"FAIL {LOGIC} on qemu_cortex_m3: no entry; the scenario has {platform} passed",
                    *SOUND[1:],
                    "1 of 4 configurations failed",
                )

    def test_logic_entry_that_did_not_pass(self) -> None:
        for status in ("failed", "error", "not run", "skipped", None):
            with self.subTest(status):

                def change(report: dict[str, Any], status: str | None = status) -> None:
                    suite(report, LOGIC, QEMU)["status"] = status

                self.assertRun(
                    [self.report(change)],
                    1,
                    f"FAIL {LOGIC} on qemu_cortex_m3: {QEMU} {status}, not passed",
                    *SOUND[1:],
                    "1 of 4 configurations failed",
                )

    def test_failed_build_entry(self) -> None:
        for status in ("failed", "error"):
            with self.subTest(status):

                def change(report: dict[str, Any], status: str = status) -> None:
                    suite(report, BUILD, PICO)["status"] = status

                self.assertRun(
                    [self.report(change)],
                    1,
                    *SOUND[:2],
                    f"FAIL {BUILD} on {PICO}: {status}",
                    SOUND[3],
                    "1 of 4 configurations failed",
                )

    def test_build_entry_that_was_not_built(self) -> None:
        for status in ("skipped", "filtered", "blocked", None):
            with self.subTest(status):

                def change(report: dict[str, Any], status: str | None = status) -> None:
                    suite(report, BUILD, PICO)["status"] = status

                self.assertRun(
                    [self.report(change)],
                    1,
                    *SOUND[:2],
                    f"FAIL {BUILD} on {PICO}: {status}",
                    SOUND[3],
                    "1 of 4 configurations failed",
                )

    def test_failed_build_entry_beside_a_sound_one(self) -> None:
        # A scenario built with two toolchains has two entries for the platform.
        def change(report: dict[str, Any]) -> None:
            other = copy.deepcopy(suite(report, BUILD, PICO))
            other.update(toolchain="zephyr/llvm", status="failed")
            report["testsuites"].append(other)

        self.assertRun(
            [self.report(change)],
            1,
            *SOUND[:2],
            f"FAIL {BUILD} on {PICO}: not run, failed",
            SOUND[3],
            "1 of 4 configurations failed",
        )

    def test_missing_build_entry(self) -> None:
        def change(report: dict[str, Any]) -> None:
            report["testsuites"].remove(suite(report, ONE_LINE, PICO2))

        self.assertRun(
            [self.report(change)],
            1,
            *SOUND[:3],
            f"FAIL {ONE_LINE} on {PICO2}: no entry",
            "1 of 4 configurations failed",
        )

    def test_build_entry_on_another_platform(self) -> None:
        def change(report: dict[str, Any]) -> None:
            suite(report, BUILD, PICO2)["platform"] = "rpi_pico2/rp2350a/hazard3_0"

        self.assertRun(
            [self.report(change)],
            1,
            SOUND[0],
            f"FAIL {BUILD} on {PICO2}: no entry",
            *SOUND[2:],
            "1 of 4 configurations failed",
        )

    def test_empty_result(self) -> None:
        def change(report: dict[str, Any]) -> None:
            report["testsuites"] = []

        self.assertRun(
            [self.report(change)],
            1,
            f"FAIL {LOGIC} on qemu_cortex_m3: no entry",
            f"FAIL {BUILD} on {PICO2}: no entry",
            f"FAIL {BUILD} on {PICO}: no entry",
            f"FAIL {ONE_LINE} on {PICO2}: no entry",
            "4 of 4 configurations failed",
        )

    def test_unreadable_reports(self) -> None:
        path = self.root / "twister.json"
        for text, expected in (
            ("{", "not JSON: Expecting property name enclosed in double quotes: line 1 column 2 "),
            ("[]", "no list of testsuites"),
            ('{"testsuites": {}}', "no list of testsuites"),
            ('{"testsuites": [1]}', "a testsuite that is no object: 1"),
            (
                '{"testsuites": [{"name": "x"}]}',
                "a testsuite without a name or a platform: {'name': 'x'}",
            ),
            (
                '{"testsuites": [{"name": "x", "platform": "y", "status": 1}]}',
                "a testsuite whose status is no string: "
                "{'name': 'x', 'platform': 'y', 'status': 1}",
            ),
        ):
            with self.subTest(text):
                path.write_text(text, encoding="utf-8")
                result = self.run_script(str(path))
                self.assertEqual((result.returncode, result.stderr), (1, ""))
                self.assertTrue(result.stdout.startswith(f"FAIL {path}: {expected}"), result.stdout)
                self.assertEqual(len(result.stdout.splitlines()), 1, result.stdout)

    def test_missing_report(self) -> None:
        path = self.root / "missing.json"
        self.assertRun([str(path)], 1, f"FAIL {path}: cannot read it: No such file or directory")

    def test_usage_error(self) -> None:
        for arguments in ([], ["a.json", "b.json"]):
            with self.subTest(arguments):
                result = self.run_script(*arguments)
                self.assertEqual((result.returncode, result.stdout), (2, ""))
                self.assertIn("usage: check_sdhc_tests.py", result.stderr)


class ReportTest(unittest.TestCase):
    """The checks on the configurations of a report, without the command."""

    def test_entries(self) -> None:
        entries = check_sdhc_tests.read_report(FIXTURE)
        self.assertEqual(
            sorted((entry.name, entry.platform, entry.status) for entry in entries),
            [
                (BUILD, PICO, "not run"),
                (BUILD, PICO2, "not run"),
                (ONE_LINE, PICO2, "not run"),
                (LOGIC, QEMU, "passed"),
            ],
        )
        self.assertTrue(all(verdict.passed for verdict in check_sdhc_tests.check_report(entries)))


if __name__ == "__main__":
    unittest.main()
