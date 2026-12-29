# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check that twister ran the tests of the SD host driver of the pinned Zephyr tree.

The driver of the device's SD host controller is part of the Zephyr tree that
the manifest pins, with its tests in tests/drivers/sdhc/rpi_pico_pio. Twister
runs them with --integration on those of each scenario's integration
platforms that its command line names, and exits with status 0 when it
selects nothing, so a change of the tests' own file or of the call can leave
the driver untested while the job passes. The script reads the JSON report of
that call and checks that it holds:

1. An entry of the scenario drivers.sdhc.rpi_pico_pio.logic, the tests that
   run in emulation against models of the bus and of a card, on the board
   qemu_cortex_m3, with the status passed.
2. The entries of the build scenarios: drivers.sdhc.rpi_pico_pio.build on
   rpi_pico2/rp2350a/m33_0 and on rpi_pico/rp2040, and
   drivers.sdhc.rpi_pico_pio.build.one_line on rpi_pico2/rp2350a/m33_0,
   each with the status "not run", which twister gives a configuration that
   it built and did not run, or with the status passed.

Twister names a platform by its full target, such as
qemu_cortex_m3/ti_lm3s6965, so the logic entry counts on any target of the
board qemu_cortex_m3.

Usage::

    python3 scripts/check_sdhc_tests.py twister-out-sdhc/twister.json

The script prints one line for each of the four configurations, PASS or FAIL
with what it found, and a last line with the counts, or one line with FAIL
and the report's path when it cannot read the report. The exit status is 0
when all four passed, 1 when one failed or the report cannot be read, and 2
on a usage error.
"""

import argparse
import dataclasses
import io
import json
import sys
from collections.abc import Sequence
from pathlib import Path
from typing import Any

PROG = "check_sdhc_tests.py"
SCENARIO = "drivers.sdhc.rpi_pico_pio"
LOGIC = f"{SCENARIO}.logic"
LOGIC_BOARD = "qemu_cortex_m3"
PASSED = "passed"
BUILT = ("not run", PASSED)  # built and not run, or built, run and passed
BUILDS = (
    (f"{SCENARIO}.build", "rpi_pico2/rp2350a/m33_0"),
    (f"{SCENARIO}.build", "rpi_pico/rp2040"),
    (f"{SCENARIO}.build.one_line", "rpi_pico2/rp2350a/m33_0"),
)


class ReportError(Exception):
    """A problem that keeps the script from reading the report."""


@dataclasses.dataclass(frozen=True)
class Entry:
    """One configuration of the report: its scenario, its platform and its status."""

    name: str
    platform: str
    status: str | None


@dataclasses.dataclass(frozen=True)
class Verdict:
    """The check of one of the four entries."""

    passed: bool
    text: str  # the entry, as the verdict line names it
    found: str  # what the script found


def read_report(path: Path) -> list[Entry]:
    """Return the configurations of a JSON report of twister."""
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise ReportError(f"cannot read it: {error.strerror or error}") from error
    except UnicodeDecodeError as error:
        raise ReportError(f"cannot read it: {error}") from error
    try:
        report = json.loads(text)
    except json.JSONDecodeError as error:
        raise ReportError(f"not JSON: {error}") from error
    suites = report.get("testsuites") if isinstance(report, dict) else None
    if not isinstance(suites, list):
        raise ReportError("no list of testsuites")
    return [entry(suite) for suite in suites]


def entry(suite: Any) -> Entry:
    """Return one configuration of the report."""
    if not isinstance(suite, dict):
        raise ReportError(f"a testsuite that is no object: {suite!r}")
    name, platform, status = (suite.get(key) for key in ("name", "platform", "status"))
    if not isinstance(name, str) or not isinstance(platform, str):
        raise ReportError(f"a testsuite without a name or a platform: {suite!r}")
    if status is not None and not isinstance(status, str):
        raise ReportError(f"a testsuite whose status is no string: {suite!r}")
    return Entry(name, platform, status)


def statuses(entries: Sequence[Entry]) -> str:
    """Return the platforms and statuses of entries, as a verdict line names them."""
    return ", ".join(f"{entry.platform} {entry.status}" for entry in entries)


def check_logic(entries: Sequence[Entry]) -> Verdict:
    """Condition 1."""
    text = f"{LOGIC} on {LOGIC_BOARD}"
    scenario = [entry for entry in entries if entry.name == LOGIC]
    own = [entry for entry in scenario if entry.platform.split("/")[0] == LOGIC_BOARD]
    passed = [entry for entry in own if entry.status == PASSED]
    if passed:
        return Verdict(True, text, statuses(passed))
    if own:
        return Verdict(False, text, f"{statuses(own)}, not {PASSED}")
    others = f"; the scenario has {statuses(scenario)}" if scenario else ""
    return Verdict(False, text, f"no entry{others}")


def check_build(entries: Sequence[Entry], name: str, platform: str) -> Verdict:
    """Condition 2 for one build scenario on one platform."""
    text = f"{name} on {platform}"
    own = [entry for entry in entries if entry.name == name and entry.platform == platform]
    if not own:
        return Verdict(False, text, "no entry")
    found = ", ".join(str(entry.status) for entry in own)
    if any(entry.status not in BUILT for entry in own):
        return Verdict(False, text, found)
    return Verdict(True, text, found)


def check_report(entries: Sequence[Entry]) -> list[Verdict]:
    """Check the four entries of a report."""
    return [check_logic(entries), *(check_build(entries, *build) for build in BUILDS)]


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def main(argv: Sequence[str] | None = None) -> int:
    """Check the report that the command line names and return the exit status."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Check that twister ran the tests of the SD host driver of the pinned "
        "Zephyr tree.",
        allow_abbrev=False,
    )
    parser.add_argument("report", metavar="JSON", help="twister.json of the twister call")
    arguments = parser.parse_args(argv)

    try:
        entries = read_report(Path(arguments.report))
    except ReportError as error:
        print(f"FAIL {arguments.report}: {error}")
        return 1
    verdicts = check_report(entries)
    for verdict in verdicts:
        print(f"{'PASS' if verdict.passed else 'FAIL'} {verdict.text}: {verdict.found}")
    failed = sum(not verdict.passed for verdict in verdicts)
    if failed:
        print(f"{failed} of {_count(len(verdicts), 'configuration')} failed")
        return 1
    print(f"{_count(len(verdicts), 'configuration')} checked")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
