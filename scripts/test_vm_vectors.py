# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of vm_vectors.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

The tests that compile use the C compiler of the host, the one that the
environment variable CC names or else cc, and are skipped when there is none.
"""

import contextlib
import io
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

import vm_vectors
from vm_vectors import Case, VectorError

SCRIPT = Path(__file__).resolve().with_name("vm_vectors.py")
ROOT = SCRIPT.parent.parent
VECTORS = ROOT / "tests" / "vectors" / "vm"
# The C compiler of the host: a program, and the arguments it comes with.
CC = shlex.split(os.environ.get("CC") or "cc")
COMPILER = shutil.which(CC[0]) if CC else None

# A case with every member that a vector can have.
FULL = {
    "name": "group/full",
    "what": "Every member of a case.",
    "source": "STRING a",
    "compilers": ["reference", "studio"],
    "ruling": "R1",
    "image": "e8e8 0100 e8e8\n0400",
    "inputs": {"42f3": "7"},
    "steps": 50,
    "restarts": 2,
    "events": ["7 caps_on", "9 button", "9 handler"],
    "lock_save": True,
    "draws": [3, 0],
    "payload_file": True,
    "mode_slot": True,
    "expect": {
        "end": "restart none",
        "time": 5,
        "delay_ms": 0,
        "strokes": ["0204"],
        "reports": ["0 0200040000000000", "5 0000000000000000"],
        "registers": ["1"],
        "boundaries": [3, 4],
        "reserved": {"4281": "1"},
        "writes": ["4281 1"],
        "leds": [1, 2, 0],
        "exfil": ["ffff"],
        "attackmodes": ["1 vid=3412 pid=7856"],
        "waits": ["5 button+num_off"],
        "handlers": [True, False],
        "lock_saves": 1,
        "bounds": [10, 26],
        "payload_files": ["0 hide", "7 restore"],
        "mode_slots": ["5 save", "05 restore"],
    },
}


def case(**members: Any) -> dict[str, Any]:
    """The smallest case, with some members changed or added."""
    document: dict[str, Any] = {
        "name": "group/case",
        "image": "0400",
        "expect": {"end": "done none"},
    }
    document.update(members)
    return document


def expecting(**members: Any) -> dict[str, Any]:
    """The smallest case, with some expectations added."""
    return case(expect={"end": "done none", **members})


def vector_file(*cases: Any, **members: Any) -> str:
    """The text of a vector file with these cases."""
    return json.dumps({"about": "Cases of a test.", "cases": list(cases), **members})


def parse(*cases: Any, **members: Any) -> list[Case]:
    return vm_vectors.parse_file(vector_file(*cases, **members), "file.json")


class ParseTest(unittest.TestCase):
    """What a vector file that is well formed becomes."""

    def test_smallest_case(self) -> None:
        self.assertEqual(
            parse(case()),
            [
                Case(
                    name="group/case",
                    image=b"\x04\x00",
                    inputs=(),
                    steps=200000,
                    restarts=0,
                    end="done",
                    fault="none",
                )
            ],
        )

    def test_every_member(self) -> None:
        self.assertEqual(
            parse(FULL),
            [
                Case(
                    name="group/full",
                    image=bytes.fromhex("e8e80100e8e80400"),
                    inputs=((0x42F3, 7),),
                    steps=50,
                    restarts=2,
                    end="restart",
                    fault="none",
                    events=((7, "caps_on"), (9, "button"), (9, "handler")),
                    lock_save=True,
                    draws=(3, 0),
                    payload_file=True,
                    mode_slot=True,
                    time=5,
                    delay_ms=0,
                    strokes=(0x0204,),
                    reports=(
                        (0, bytes.fromhex("0200040000000000")),
                        (5, bytes.fromhex("0000000000000000")),
                    ),
                    registers=(1,),
                    boundaries=(3, 4),
                    reserved=((0x4281, 1),),
                    writes=((0x4281, 1),),
                    leds=(1, 2, 0),
                    exfil=(0xFFFF,),
                    attackmodes=("1 vid=3412 pid=7856",),
                    waits=((5, ("button", "num_off")),),
                    handlers=(True, False),
                    lock_saves=1,
                    bounds=(10, 26),
                    payload_files=((0, "hide"), (7, "restore")),
                    mode_slots=((5, "save"), (5, "restore")),
                )
            ],
        )

    def test_every_end_and_fault(self) -> None:
        for end in vm_vectors.ENDS:
            for fault in vm_vectors.FAULTS:
                # A machine that refused its image, or that is blocked, has no fault.
                if end in ("refused", "blocked") and fault != "none":
                    continue
                with self.subTest(end=end, fault=fault):
                    (parsed,) = parse(expecting(end=f"{end} {fault}"))
                    self.assertEqual((parsed.end, parsed.fault), (end, fault))

    def test_image_without_a_byte(self) -> None:
        (parsed,) = parse(case(image=""))
        self.assertEqual(parsed.image, b"")

    def test_white_space_in_an_image(self) -> None:
        (parsed,) = parse(case(image=" 04 00\n\t0500 "))
        self.assertEqual(parsed.image, b"\x04\x00\x05\x00")

    def test_upper_case_digits(self) -> None:
        (parsed,) = parse(
            case(image="E8E8 00FF E8E8", expect={"end": "done none", "exfil": ["FF"]})
        )
        self.assertEqual(parsed.image, bytes.fromhex("e8e800ffe8e8"))
        self.assertEqual(parsed.exfil, (0xFF,))

    def test_an_expectation_that_is_empty_is_not_absent(self) -> None:
        (parsed,) = parse(expecting(strokes=[], reserved={}))
        self.assertEqual(parsed.strokes, ())
        self.assertEqual(parsed.reserved, ())
        self.assertIsNone(parsed.reports)

    def test_inputs_of_the_file_and_of_the_case(self) -> None:
        cases = parse(
            case(name="group/own", inputs={"42f4": "3", "42f5": "4"}),
            case(name="group/file"),
            inputs={"42f3": "1", "42f4": "2"},
        )
        self.assertEqual(cases[0].inputs, ((0x42F3, 1), (0x42F4, 3), (0x42F5, 4)))
        self.assertEqual(cases[1].inputs, ((0x42F3, 1), (0x42F4, 2)))

    def test_order_of_the_cases(self) -> None:
        names = [f"group/case-{index}" for index in range(5)]
        self.assertEqual(
            [parsed.name for parsed in parse(*(case(name=name) for name in names))], names
        )

    def test_largest_numbers(self) -> None:
        last = 2**63 - 1
        (parsed,) = parse(
            expecting(time=last, delay_ms=2**64 - 1, reports=[f"{last} 0000040000000000"])
        )
        self.assertEqual(parsed.time, last)
        self.assertEqual(parsed.delay_ms, 2**64 - 1)
        self.assertEqual(parsed.reports, ((last, bytes.fromhex("0000040000000000")),))

    def test_time_of_a_report_with_leading_zeros(self) -> None:
        # More zeros than int() reads at once.
        (parsed,) = parse(expecting(reports=["0" * 5000 + "5 0000040000000000"]))
        self.assertEqual(parsed.reports, ((5, bytes.fromhex("0000040000000000")),))

    def test_longest_name(self) -> None:
        name = "group/" + "a" * 94
        (parsed,) = parse(case(name=name))
        self.assertEqual(len(parsed.name), 100)

    def test_most_inputs(self) -> None:
        # The ids 0 to fffe: the file's inputs and the case's together, one id in both.
        inputs = {f"{variable:x}": "1" for variable in range(1, 0xFFFF)}
        (parsed,) = parse(case(inputs=inputs), inputs={"0": "2", "1": "2"})
        self.assertEqual(len(parsed.inputs), 65535)
        self.assertEqual(parsed.inputs[:2], ((0, 2), (1, 1)))

    def test_longest_statement(self) -> None:
        statement = "1" + " " * 558
        (parsed,) = parse(expecting(attackmodes=[statement]))
        self.assertEqual(parsed.attackmodes, (statement,))
        self.assertEqual(len(statement), 559)

    def test_members_for_the_reader(self) -> None:
        document = case(what="A rule.", source="STRING a", ruling="R12", compilers=["studio"])
        self.assertEqual(parse(document), parse(case()))

    def test_events(self) -> None:
        # Two events at one time, a time with leading zeros, and every name.
        (parsed,) = parse(
            case(events=["0 button", "0 caps_on", "007 num_off", f"{2**63 - 1} scroll_off"])
        )
        self.assertEqual(
            parsed.events,
            ((0, "button"), (0, "caps_on"), (7, "num_off"), (2**63 - 1, "scroll_off")),
        )
        (parsed,) = parse(
            case(events=[f"{index} {name}" for index, name in enumerate(vm_vectors.EVENTS)])
        )
        self.assertEqual([name for _, name in parsed.events], list(vm_vectors.EVENTS))

    def test_requests_for_the_handler_among_the_events(self) -> None:
        # A request has the place of an event: the same times, the same order.
        (parsed,) = parse(case(events=["0 handler", "0 button", "5 handler", "5 handler"]))
        self.assertEqual(
            parsed.events, ((0, "handler"), (0, "button"), (5, "handler"), (5, "handler"))
        )

    def test_events_that_are_empty_are_not_absent(self) -> None:
        # The member gives the port its wait member, also without an event.
        with_none, without = parse(case(name="group/none", events=[]), case())
        self.assertEqual(with_none.events, ())
        self.assertIsNone(without.events)

    def test_waits(self) -> None:
        (parsed,) = parse(
            expecting(waits=["0 button", "05 caps_on+caps_off", "7 " + "+".join(vm_vectors.EVENTS)])
        )
        self.assertEqual(
            parsed.waits,
            ((0, ("button",)), (5, ("caps_on", "caps_off")), (7, tuple(vm_vectors.EVENTS))),
        )
        (parsed,) = parse(expecting(waits=[]))
        self.assertEqual(parsed.waits, ())

    def test_handlers(self) -> None:
        (parsed,) = parse(expecting(handlers=[True, False, False, True]))
        self.assertEqual(parsed.handlers, (True, False, False, True))
        (parsed,) = parse(expecting(handlers=[]))
        self.assertEqual(parsed.handlers, ())
        (parsed,) = parse(case())
        self.assertIsNone(parsed.handlers)

    def test_lock_save(self) -> None:
        (parsed,) = parse(case(lock_save=True))
        self.assertTrue(parsed.lock_save)
        (parsed,) = parse(case())
        self.assertFalse(parsed.lock_save)
        # false is the same as no member: the port has no lock_save.
        self.assertEqual(parse(case(lock_save=False)), parse(case()))

    def test_lock_saves(self) -> None:
        for count in (0, 1, 2**32 - 1):
            with self.subTest(count=count):
                (parsed,) = parse(expecting(lock_saves=count))
                self.assertEqual(parsed.lock_saves, count)
        (parsed,) = parse(case(lock_save=True))
        self.assertIsNone(parsed.lock_saves)

    def test_draws(self) -> None:
        (parsed,) = parse(case(draws=[0, 7, 2**32 - 1, 7]))
        self.assertEqual(parsed.draws, (0, 7, 2**32 - 1, 7))
        # The member gives the port its random member, also without a number.
        with_none, without = parse(case(name="group/none", draws=[]), case())
        self.assertEqual(with_none.draws, ())
        self.assertIsNone(without.draws)

    def test_bounds(self) -> None:
        (parsed,) = parse(expecting(bounds=[1, 10, 65536, 10]))
        self.assertEqual(parsed.bounds, (1, 10, 65536, 10))
        (parsed,) = parse(expecting(bounds=[]))
        self.assertEqual(parsed.bounds, ())
        (parsed,) = parse(case(draws=[1]))
        self.assertIsNone(parsed.bounds)

    def test_payload_file_and_mode_slot(self) -> None:
        for member in ("payload_file", "mode_slot"):
            with self.subTest(member=member):
                (parsed,) = parse(case(**{member: True}))
                self.assertTrue(getattr(parsed, member))
                (parsed,) = parse(case())
                self.assertFalse(getattr(parsed, member))
                # false is the same as no member: the port has none.
                self.assertEqual(parse(case(**{member: False})), parse(case()))
        # Each member stands alone.
        (parsed,) = parse(case(payload_file=True))
        self.assertFalse(parsed.mode_slot)

    def test_payload_files_and_mode_slots(self) -> None:
        last = 2**63 - 1
        (parsed,) = parse(
            expecting(
                payload_files=["0 hide", "007 restore", f"{last} hide", "7 hide"],
                mode_slots=["5 restore", "5 save"],
            )
        )
        self.assertEqual(
            parsed.payload_files, ((0, "hide"), (7, "restore"), (last, "hide"), (7, "hide"))
        )
        self.assertEqual(parsed.mode_slots, ((5, "restore"), (5, "save")))
        (parsed,) = parse(expecting(payload_files=[], mode_slots=[]))
        self.assertEqual((parsed.payload_files, parsed.mode_slots), ((), ()))
        # The calls are expectations: they do not give the port its members.
        self.assertFalse(parsed.payload_file or parsed.mode_slot)
        (parsed,) = parse(case(payload_file=True, mode_slot=True))
        self.assertIsNone(parsed.payload_files)
        self.assertIsNone(parsed.mode_slots)


class MalformedTest(unittest.TestCase):
    """A vector file that is not well formed is refused, and the message says where."""

    def refused(self, text: str) -> str:
        with self.assertRaises(VectorError) as raised:
            vm_vectors.parse_file(text, "file.json")
        return str(raised.exception)

    def test_file(self) -> None:
        for text, message in (
            ("{", "file.json: not JSON: "),
            # A number of more digits than int() reads, and nesting deeper than the
            # parser goes.
            ('{"cases": [], "about": 1' + "0" * 5000 + "}", "file.json: not JSON: "),
            ('{"cases": ' + "[" * 100000, "file.json: not JSON: "),
            ("[]", "file.json: not an object"),
            ('{"cases": {}}', "file.json: cases: not a list"),
            ('{"about": "No cases."}', "file.json: no member 'cases'"),
            ('{"cases": [], "case": []}', "file.json: file: unknown member 'case'"),
            ('{"cases": [], "inputs": []}', "file.json: inputs: not an object"),
            ('{"cases": [], "inputs": {"42f3": 1}}', "file.json: inputs: 1 is not a string"),
            ('{"cases": [], "about": 5}', "file.json: about: not a string"),
            ('{"cases": [], "cases": []}', "file.json: file: the member 'cases' is given twice"),
        ):
            with self.subTest(text=text):
                self.assertIn(message, self.refused(text))

    def test_case_is_named_in_the_message(self) -> None:
        self.assertEqual(
            self.refused(vector_file(case(), case(name="group/second", image="040"))),
            "file.json: group/second: image: half a byte",
        )

    def test_case_without_a_name_is_numbered(self) -> None:
        self.assertEqual(
            self.refused(vector_file(case(), {"image": "0400", "expect": {"end": "done none"}})),
            "file.json: case 1: no member 'name'",
        )
        self.assertEqual(self.refused(vector_file(case(), [])), "file.json: case 1: not an object")

    def test_members_of_a_case(self) -> None:
        for document, message in (
            ({"name": "group/case", "expect": {"end": "done none"}}, "no member 'image'"),
            ({"name": "group/case", "image": "0400"}, "no member 'expect'"),
            (case(expect=[]), "expect: not an object"),
            (case(expect={}), "expect: no member 'end'"),
            (case(note="A member that no case has."), "case: unknown member 'note'"),
            # A member of the case that is put among the expectations, and the reverse.
            (expecting(ruling="R1"), "expect: unknown member 'ruling'"),
            (expecting(events=[]), "expect: unknown member 'events'"),
            (case(waits=[]), "case: unknown member 'waits'"),
            (case(handlers=[]), "case: unknown member 'handlers'"),
            (expecting(lock_save=True), "expect: unknown member 'lock_save'"),
            (case(lock_saves=1), "case: unknown member 'lock_saves'"),
            (expecting(draws=[]), "expect: unknown member 'draws'"),
            (case(bounds=[]), "case: unknown member 'bounds'"),
            (expecting(payload_file=True), "expect: unknown member 'payload_file'"),
            (case(payload_files=[]), "case: unknown member 'payload_files'"),
            (expecting(mode_slot=True), "expect: unknown member 'mode_slot'"),
            (case(mode_slots=[]), "case: unknown member 'mode_slots'"),
            (case(inputs=[]), "inputs: not an object"),
        ):
            with self.subTest(document=document):
                self.assertIn(
                    f"file.json: group/case: {message}", self.refused(vector_file(document))
                )

    def test_member_given_twice(self) -> None:
        # json.dumps() cannot write such an object: these are texts.
        expect = '"expect": {"end": "done none"}'
        for members, message in (
            (
                f'"image": "0400", "image": "0500", {expect}',
                "case: the member 'image' is given twice",
            ),
            (
                '"image": "0400", "expect": {"end": "done none", "strokes": [], "strokes": ["4"]}',
                "expect: the member 'strokes' is given twice",
            ),
            (
                f'"image": "0400", "inputs": {{"42f3": "1", "42f3": "2"}}, {expect}',
                "inputs: the member '42f3' is given twice",
            ),
        ):
            with self.subTest(members=members):
                text = f'{{"cases": [{{"name": "group/case", {members}}}]}}'
                self.assertEqual(self.refused(text), f"file.json: group/case: {message}")

    def test_id_given_twice(self) -> None:
        # One id in two spellings.
        for document in (
            case(inputs={"42f3": "1", "42F3": "2"}),
            expecting(reserved={"4281": "1", "04281": "1"}),
        ):
            with self.subTest(document=document):
                self.assertIn("is given twice", self.refused(vector_file(document)))
        self.assertIn(
            "file.json: inputs: the id 42f3 is given twice",
            self.refused(vector_file(case(), inputs={"42f3": "1", "42F3": "2"})),
        )

    def test_members_for_the_reader(self) -> None:
        for members, message in (
            ({"what": 5}, "what: not a string"),
            ({"source": ["STRING a"]}, "source: not a string"),
            ({"ruling": 12}, "ruling: not a string"),
            ({"ruling": "12"}, "ruling: '12' is not the number of a rule"),
            ({"ruling": "r12"}, "ruling: 'r12' is not the number of a rule"),
            ({"ruling": "R0"}, "ruling: 'R0' is not the number of a rule"),
            ({"ruling": "R1 R2"}, "ruling: 'R1 R2' is not the number of a rule"),
            ({"compilers": "studio"}, "compilers: not a list of strings"),
            ({"compilers": ["studio", 2]}, "compilers: not a list of strings"),
        ):
            with self.subTest(members=members):
                self.assertEqual(
                    self.refused(vector_file(case(**members))),
                    f"file.json: group/case: {message}",
                )

    def test_expectations_beside_refused(self) -> None:
        for member, value in (("registers", []), ("boundaries", [0]), ("reserved", {})):
            with self.subTest(member=member):
                document = case(image="04", expect={"end": "refused none", member: value})
                self.assertEqual(
                    self.refused(vector_file(document)),
                    f"file.json: group/case: expect: {member!r} beside the end 'refused'",
                )
        for fault in vm_vectors.FAULTS:
            if fault == "none":
                continue
            with self.subTest(fault=fault):
                document = case(image="04", expect={"end": f"refused {fault}"})
                self.assertEqual(
                    self.refused(vector_file(document)),
                    f"file.json: group/case: end: 'refused {fault}': "
                    "a machine that refused its image has no fault",
                )

    def test_fault_beside_blocked(self) -> None:
        for fault in vm_vectors.FAULTS:
            if fault == "none":
                continue
            with self.subTest(fault=fault):
                document = case(events=[], expect={"end": f"blocked {fault}"})
                self.assertEqual(
                    self.refused(vector_file(document)),
                    f"file.json: group/case: end: 'blocked {fault}': "
                    "a blocked machine has no fault",
                )

    def test_names(self) -> None:
        for name in (
            "",
            "Group/case",
            "group case",
            "/case",
            "group/cäse",
            'group/"case',
            "group\\case",
            5,
            None,
        ):
            with self.subTest(name=name):
                self.assertIn(
                    f"name: {name!r} is not a name", self.refused(vector_file(case(name=name)))
                )
        # The tables hold a name as a C string, which a compiler may limit.
        name = "group/" + "a" * 95
        self.assertEqual(
            self.refused(vector_file(case(name=name))),
            f"file.json: {name}: name: 101 characters, more than 100",
        )

    def test_images(self) -> None:
        for image, message in (
            ("040", "image: half a byte"),
            ("04zz", "image: not hexadecimal digits"),
            ("0x0400", "image: not hexadecimal digits"),
            (["0400"], "image: not a string"),
            (None, "image: not a string"),
        ):
            with self.subTest(image=image):
                self.assertIn(message, self.refused(vector_file(case(image=image))))

    def test_counts(self) -> None:
        for members in (
            {"steps": -1},
            {"steps": 2**32},
            {"steps": True},
            {"steps": "5"},
            {"restarts": -1},
            {"restarts": 2**32},
        ):
            with self.subTest(members=members):
                self.assertIn(
                    "is not a whole number from 0 to", self.refused(vector_file(case(**members)))
                )

    def test_numbers_with_a_fraction_or_an_exponent(self) -> None:
        for number, value in (("1.5", "1.5"), ("5.0", "5.0"), ("5e0", "5.0"), ("1E6", "1000000.0")):
            for member in ("steps", "restarts"):
                with self.subTest(number=number, member=member):
                    text = vector_file(case(**{member: 7})).replace(
                        f'"{member}": 7', f'"{member}": {number}'
                    )
                    self.assertEqual(
                        self.refused(text),
                        f"file.json: group/case: {member}: {value} is not written as an integer",
                    )
            with self.subTest(number=number, member="leds"):
                text = vector_file(expecting(leds=[7])).replace("[7]", f"[{number}]")
                self.assertIn(f"leds: {value} is not written as an integer", self.refused(text))
            with self.subTest(number=number, member="lock_saves"):
                text = vector_file(expecting(lock_saves=7)).replace(
                    '"lock_saves": 7', f'"lock_saves": {number}'
                )
                self.assertIn(
                    f"lock_saves: {value} is not written as an integer", self.refused(text)
                )
            with self.subTest(number=number, member="draws"):
                text = vector_file(case(draws=[7])).replace("[7]", f"[{number}]")
                self.assertIn(f"draws: {value} is not written as an integer", self.refused(text))
            with self.subTest(number=number, member="bounds"):
                text = vector_file(expecting(bounds=[7])).replace("[7]", f"[{number}]")
                self.assertIn(f"bounds: {value} is not written as an integer", self.refused(text))

    def test_ends(self) -> None:
        for end in ("done", "done none now", "finished none", "done broken", "none done", "", 5):
            with self.subTest(end=end):
                self.assertIn(
                    f"end: {end!r} is not '<end> <fault>'",
                    self.refused(vector_file(expecting(end=end))),
                )

    def test_words(self) -> None:
        for member in ("strokes", "registers", "exfil"):
            for word, message in (
                ("10000", "does not fit 16 bits"),
                ("-1", "is not a string of hexadecimal digits"),
                ("0x4", "is not a string of hexadecimal digits"),
                ("", "is not a string of hexadecimal digits"),
                (4, "is not a string of hexadecimal digits"),
            ):
                with self.subTest(member=member, word=word):
                    text = self.refused(vector_file(expecting(**{member: [word]})))
                    self.assertIn(f"{member}: {word!r} {message}", text)
            with self.subTest(member=member):
                self.assertIn(
                    f"{member}: not a list", self.refused(vector_file(expecting(**{member: "4"})))
                )

    def test_times(self) -> None:
        for members in ({"time": -1}, {"time": 2**63}, {"delay_ms": -1}, {"delay_ms": 2**64}):
            with self.subTest(members=members):
                self.assertIn(
                    "is not a whole number from 0 to",
                    self.refused(vector_file(expecting(**members))),
                )

    def test_reports(self) -> None:
        for report in (
            "0000040000000000",
            "0 00000400000000",
            "0 000004000000000000",
            "0 000004000000000g",
            "-1 0000040000000000",
            "0x5 0000040000000000",
            "5 0000040000000000 0",
            # A digit that is not one of the ten.
            "\u0665 0000040000000000",
            5,
        ):
            with self.subTest(report=report):
                self.assertIn(
                    f"reports: {report!r} is not '<time> <sixteen digits>'",
                    self.refused(vector_file(expecting(reports=[report]))),
                )
        self.assertIn(
            f"reports: {2**63} is not a whole number from 0 to {2**63 - 1}",
            self.refused(vector_file(expecting(reports=[f"{2**63} 0000040000000000"]))),
        )
        # More digits than int() reads.
        self.assertEqual(
            self.refused(vector_file(expecting(reports=["1" + "0" * 5000 + " 0000040000000000"]))),
            "file.json: group/case: reports: a time of 5001 digits is too large",
        )

    def test_writes(self) -> None:
        for write, message in (
            ("4281", "is not '<id> <value>'"),
            ("4281 1 2", "is not '<id> <value>'"),
            (["4281", "1"], "is not '<id> <value>'"),
            ("4281 10000", "does not fit 16 bits"),
            ("id 1", "is not a string of hexadecimal digits"),
        ):
            with self.subTest(write=write):
                self.assertIn(message, self.refused(vector_file(expecting(writes=[write]))))

    def test_reserved(self) -> None:
        for reserved, message in (
            (["4281"], "reserved: not an object"),
            ({"4281": 1}, "reserved: 1 is not a string of hexadecimal digits"),
            ({"name": "1"}, "reserved: 'name' is not a string of hexadecimal digits"),
        ):
            with self.subTest(reserved=reserved):
                self.assertIn(message, self.refused(vector_file(expecting(reserved=reserved))))

    def test_boundaries(self) -> None:
        for boundaries, message in (
            ([0, 0], "boundaries: not in rising order"),
            ([2, 1], "boundaries: not in rising order"),
            ([-1], "boundaries: -1 is not a whole number from 0 to 65535"),
            ([65536], "boundaries: 65536 is not a whole number from 0 to 65535"),
            (["0"], "boundaries: '0' is not a whole number from 0 to 65535"),
            (3, "boundaries: not a list"),
            # The first instruction is a boundary of every image.
            ([], "boundaries: no boundary"),
        ):
            with self.subTest(boundaries=boundaries):
                self.assertIn(message, self.refused(vector_file(expecting(boundaries=boundaries))))

    def test_leds(self) -> None:
        for led in (3, -1, "1", True):
            with self.subTest(led=led):
                self.assertIn(
                    f"leds: {led!r} is not a whole number from 0 to 2",
                    self.refused(vector_file(expecting(leds=[led]))),
                )

    def test_attack_mode_statements(self) -> None:
        # The text goes into a C string as it is.
        for statement in ('1 man="a"', "1 vid=12AB", "1\\n", "1;", 1):
            with self.subTest(statement=statement):
                self.assertIn(
                    f"attackmodes: {statement!r} is not the text of a statement",
                    self.refused(vector_file(expecting(attackmodes=[statement]))),
                )
        # Longer than any text that the comparison can build, so it would never match.
        self.assertEqual(
            self.refused(vector_file(expecting(attackmodes=["1" + " " * 559]))),
            "file.json: group/case: attackmodes: a statement of 560 characters, more than 559",
        )

    def test_lists(self) -> None:
        for member in (
            "reports",
            "writes",
            "leds",
            "attackmodes",
            "waits",
            "handlers",
            "bounds",
            "payload_files",
            "mode_slots",
        ):
            for value in ("1", 1):
                with self.subTest(member=member, value=value):
                    self.assertEqual(
                        self.refused(vector_file(expecting(**{member: value}))),
                        f"file.json: group/case: {member}: not a list",
                    )
        for value in ("0 button", {"0": "button"}, None):
            with self.subTest(member="events", value=value):
                self.assertEqual(
                    self.refused(vector_file(case(events=value))),
                    "file.json: group/case: events: not a list",
                )
        for value in ("1", 1, {"0": 1}, None):
            with self.subTest(member="draws", value=value):
                self.assertEqual(
                    self.refused(vector_file(case(draws=value))),
                    "file.json: group/case: draws: not a list",
                )

    def test_events(self) -> None:
        for event in (
            "button",
            "0",
            "0 button now",
            "button 0",
            "-1 button",
            "+1 button",
            "0x5 button",
            "1.5 button",
            # A digit that is not one of the ten.
            "٥ button",
            ["0", "button"],
            5,
            None,
        ):
            with self.subTest(event=event):
                self.assertEqual(
                    self.refused(vector_file(case(events=[event]))),
                    f"file.json: group/case: events: {event!r} is not '<time> <name>'",
                )
        # The names are those of the events, in lower case and with an underline, and handler.
        for name in (
            "Button",
            "caps-on",
            "capslock",
            "caps",
            "num_on+num_off",
            "?",
            "Handler",
            "handlers",
            "handler+button",
        ):
            with self.subTest(name=name):
                self.assertEqual(
                    self.refused(vector_file(case(events=[f"5 {name}"]))),
                    f"file.json: group/case: events: {name!r} is not the name of an event",
                )
        self.assertEqual(
            self.refused(vector_file(case(events=[f"{2**63} button"]))),
            f"file.json: group/case: events: {2**63} is not a whole number from 0 to {2**63 - 1}",
        )
        # More digits than int() reads.
        self.assertEqual(
            self.refused(vector_file(case(events=["1" + "0" * 5000 + " button"]))),
            "file.json: group/case: events: a time of 5001 digits is too large",
        )

    def test_events_whose_times_decrease(self) -> None:
        for events, entry in (
            (["10 button", "9 button"], "9 button"),
            (["0 button", "5 caps_on", "5 caps_off", "4 num_on"], "4 num_on"),
            # The first that comes too early is named.
            (["5 button", "3 button", "1 button"], "3 button"),
        ):
            with self.subTest(events=events):
                self.assertEqual(
                    self.refused(vector_file(case(events=events))),
                    f"file.json: group/case: events: {entry!r} comes before the event before it",
                )

    def test_waits(self) -> None:
        for wait in ("button", "0", "0 button now", "x button", "-1 button", "٥ button", 5):
            with self.subTest(wait=wait):
                self.assertEqual(
                    self.refused(vector_file(expecting(waits=[wait]))),
                    f"file.json: group/case: waits: {wait!r} is not '<time> <names>'",
                )
        for wait, name in (
            ("0 bogus", "bogus"),
            ("0 button+", ""),
            ("0 +button", ""),
            ("0 button++caps_on", ""),
            ("0 button+Caps_on", "Caps_on"),
            # A request for the handler is no event that a wait waits for.
            ("0 handler", "handler"),
            ("0 button+handler", "handler"),
        ):
            with self.subTest(wait=wait):
                self.assertEqual(
                    self.refused(vector_file(expecting(waits=[wait]))),
                    f"file.json: group/case: waits: {name!r} is not the name of an event",
                )
        # One spelling for the events of a wait: in their order, each once.
        for wait in ("0 caps_off+caps_on", "0 button+button", "0 num_on+caps_on+caps_off"):
            with self.subTest(wait=wait):
                self.assertEqual(
                    self.refused(vector_file(expecting(waits=[wait]))),
                    f"file.json: group/case: waits: {wait!r} "
                    "does not name its events once each, in their order",
                )
        self.assertEqual(
            self.refused(vector_file(expecting(waits=[f"{2**63} button"]))),
            f"file.json: group/case: waits: {2**63} is not a whole number from 0 to {2**63 - 1}",
        )

    def test_handlers(self) -> None:
        # The answers are JSON booleans, nothing that stands for one.
        for answer in (1, 0, "true", "false", None, [True]):
            with self.subTest(answer=answer):
                self.assertEqual(
                    self.refused(vector_file(expecting(handlers=[True, answer]))),
                    f"file.json: group/case: handlers: {answer!r} is not true or false",
                )

    def test_lock_save(self) -> None:
        # A JSON boolean, nothing that stands for one.
        for value in (1, 0, "true", "false", None, [True], {}):
            with self.subTest(value=value):
                self.assertEqual(
                    self.refused(vector_file(case(lock_save=value))),
                    f"file.json: group/case: lock_save: {value!r} is not true or false",
                )

    def test_lock_saves(self) -> None:
        # A count of the tables' 32 bits.
        for count in (-1, 2**32, True, "1", None, [1]):
            with self.subTest(count=count):
                self.assertEqual(
                    self.refused(vector_file(expecting(lock_saves=count))),
                    f"file.json: group/case: lock_saves: {count!r} "
                    f"is not a whole number from 0 to {2**32 - 1}",
                )

    def test_draws(self) -> None:
        # A number of the 32 bits that random returns; the run checks it against its bound.
        for number in (-1, 2**32, True, "1", None, [1]):
            with self.subTest(number=number):
                self.assertEqual(
                    self.refused(vector_file(case(draws=[1, number]))),
                    f"file.json: group/case: draws: {number!r} "
                    f"is not a whole number from 0 to {2**32 - 1}",
                )

    def test_bounds(self) -> None:
        # A bound that the machine can ask for: from 1 to 65536.
        for bound in (0, -1, 65537, True, "10", None, [10]):
            with self.subTest(bound=bound):
                self.assertEqual(
                    self.refused(vector_file(expecting(bounds=[10, bound]))),
                    f"file.json: group/case: bounds: {bound!r} "
                    "is not a whole number from 1 to 65536",
                )

    def test_payload_file_and_mode_slot(self) -> None:
        # A JSON boolean, nothing that stands for one.
        for member in ("payload_file", "mode_slot"):
            for value in (1, 0, "true", "false", None, [True], {}):
                with self.subTest(member=member, value=value):
                    self.assertEqual(
                        self.refused(vector_file(case(**{member: value}))),
                        f"file.json: group/case: {member}: {value!r} is not true or false",
                    )

    def test_payload_files_and_mode_slots(self) -> None:
        for member, word in (("payload_files", "hide"), ("mode_slots", "save")):
            # A time and a word: a time that is missing or is not decimal digits.
            for call in (
                word,
                "0",
                f"0 {word} now",
                f"{word} 0",
                f"x {word}",
                f"-1 {word}",
                f"+1 {word}",
                f"1.5 {word}",
                # A digit that is not one of the ten.
                f"\u0665 {word}",
                ["0", word],
                5,
                None,
            ):
                with self.subTest(member=member, call=call):
                    self.assertEqual(
                        self.refused(vector_file(expecting(**{member: [f"0 {word}", call]}))),
                        f"file.json: group/case: {member}: {call!r} is not '<time> <word>'",
                    )
            self.assertEqual(
                self.refused(vector_file(expecting(**{member: [f"{2**63} {word}"]}))),
                f"file.json: group/case: {member}: {2**63} "
                f"is not a whole number from 0 to {2**63 - 1}",
            )
        # A word of the other member, a word in upper case, two words joined, a word of
        # another member of a vector.
        for member, words, choices in (
            ("payload_files", ("save", "Hide", "hide+restore", "handler"), "'hide' or 'restore'"),
            ("mode_slots", ("hide", "Save", "save+restore", "button"), "'save' or 'restore'"),
        ):
            for word in words:
                with self.subTest(member=member, word=word):
                    self.assertEqual(
                        self.refused(vector_file(expecting(**{member: [f"0 {word}"]}))),
                        f"file.json: group/case: {member}: {word!r} is not {choices}",
                    )

    def test_inputs(self) -> None:
        # The tables count the inputs of a case in 16 bits.
        inputs = {f"{variable:x}": "1" for variable in range(0x10000)}
        self.assertEqual(
            self.refused(vector_file(case(inputs=inputs))),
            "file.json: group/case: inputs: 65536 ids, more than 65535",
        )
        self.assertEqual(
            self.refused(
                vector_file(case(inputs={"ffff": "1"}), inputs=dict(list(inputs.items())[:-1]))
            ),
            "file.json: group/case: inputs: 65536 ids, more than 65535",
        )


class ScratchTestCase(unittest.TestCase):
    """A test with a directory of its own, removed afterwards."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.scratch = Path(scratch.name)

    def write(self, name: str, text: str) -> Path:
        path = self.scratch / name
        path.write_text(text, encoding="utf-8")
        return path


class LoadTest(ScratchTestCase):
    """Vector files as they are read from disk."""

    def test_files_in_the_order_given(self) -> None:
        first = self.write("first.json", vector_file(case(name="b/one"), case(name="b/two")))
        second = self.write("second.json", vector_file(case(name="a/one")))
        self.assertEqual(
            [loaded.name for loaded in vm_vectors.load([first, second])],
            ["b/one", "b/two", "a/one"],
        )
        self.assertEqual(
            [loaded.name for loaded in vm_vectors.load([second, first])],
            ["a/one", "b/one", "b/two"],
        )

    def test_name_in_two_files(self) -> None:
        first = self.write("first.json", vector_file(case(name="a/one")))
        second = self.write("second.json", vector_file(case(name="a/two"), case(name="a/one")))
        with self.assertRaises(VectorError) as raised:
            vm_vectors.load([first, second])
        self.assertEqual(str(raised.exception), f"{second}: a/one: the name is also in {first}")

    def test_name_twice_in_one_file(self) -> None:
        path = self.write("file.json", vector_file(case(), case()))
        with self.assertRaises(VectorError) as raised:
            vm_vectors.load([path])
        self.assertEqual(str(raised.exception), f"{path}: group/case: the name is also in {path}")

    def test_file_that_is_not_there(self) -> None:
        path = self.scratch / "absent.json"
        with self.assertRaises(VectorError) as raised:
            vm_vectors.load([path])
        self.assertIn(str(path), str(raised.exception))

    def test_file_that_is_not_utf_8(self) -> None:
        path = self.scratch / "latin.json"
        path.write_bytes(b'{"about": "caf\xe9", "cases": []}')
        with self.assertRaises(VectorError) as raised:
            vm_vectors.load([path])
        self.assertIn(str(path), str(raised.exception))


class GenerateTest(ScratchTestCase):
    """The C source of the tables."""

    def test_no_case(self) -> None:
        source = vm_vectors.generate([])
        self.assertIn("const size_t vm_check_case_count = 0U;", source)
        # An array and the buffer cannot be empty in C.
        self.assertIn(
            'const struct vm_check_case vm_check_cases[] = {\n\t{.name = ""},\n};', source
        )
        self.assertIn("uint8_t vm_check_buffer[2] = {0};", source)

    def test_smallest_case(self) -> None:
        source = vm_vectors.generate(parse(case()))
        self.assertIn("static const uint8_t image_0[] = {\n\t0x04, 0x00,\n};", source)
        for member in (
            '.name = "group/case",',
            ".image = image_0,",
            ".size = 2U,",
            ".steps = 200000U,",
            ".restarts = 0U,",
            ".end = VM_CHECK_DONE,",
            ".fault = PNP_VM_FAULT_NONE,",
            ".checks = 0U,",
        ):
            with self.subTest(member=member):
                self.assertIn(f"\t\t{member}\n", source)
        self.assertIn("const size_t vm_check_case_count = 1U;", source)
        self.assertNotIn("inputs", source)
        self.assertNotIn("_count = ", source.replace("vm_check_case_count = ", ""))

    def test_every_member(self) -> None:
        source = vm_vectors.generate(parse(case(), FULL))
        for text in (
            "static const uint8_t image_1[] = {\n"
            "\t0xe8, 0xe8, 0x01, 0x00, 0xe8, 0xe8, 0x04, 0x00,\n};",
            "static const struct vm_check_pair inputs_1[] = {\n\t{0x42f3, 0x0007},\n};",
            "static const uint16_t strokes_1[] = {\n\t0x0204,\n};",
            "static const struct vm_check_report reports_1[] = {\n"
            "\t{0LL, {0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00}},\n"
            "\t{5LL, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},\n};",
            "static const uint16_t registers_1[] = {\n\t0x0001,\n};",
            "static const uint16_t boundaries_1[] = {\n\t3U, 4U,\n};",
            "static const struct vm_check_pair reserved_1[] = {\n\t{0x4281, 0x0001},\n};",
            "static const struct vm_check_pair writes_1[] = {\n\t{0x4281, 0x0001},\n};",
            "static const uint8_t leds_1[] = {\n\t1U, 2U, 0U,\n};",
            "static const uint16_t exfil_1[] = {\n\t0xffff,\n};",
            'static const char *const attackmodes_1[] = {\n\t"1 vid=3412 pid=7856",\n};',
            "static const struct vm_check_event events_1[] = {\n"
            "\t{7LL, PNP_VM_EVENT_CAPS_ON}, {9LL, PNP_VM_EVENT_BUTTON},\n"
            "\t{9LL, VM_CHECK_HANDLER},\n};",
            "static const struct vm_check_wait waits_1[] = {\n"
            "\t{5LL, (1U << PNP_VM_EVENT_BUTTON) | (1U << PNP_VM_EVENT_NUM_OFF)},\n};",
            "static const bool handlers_1[] = {\n\ttrue, false,\n};",
            "static const uint32_t draws_1[] = {\n\t3U, 0U,\n};",
            "static const uint32_t bounds_1[] = {\n\t10U, 26U,\n};",
            "static const struct vm_check_call payload_files_1[] = {\n"
            "\t{0LL, PNP_VM_PAYLOAD_FILE_HIDE}, {7LL, PNP_VM_PAYLOAD_FILE_RESTORE},\n};",
            "static const struct vm_check_call mode_slots_1[] = {\n"
            "\t{5LL, PNP_VM_MODE_SLOT_SAVE}, {5LL, PNP_VM_MODE_SLOT_RESTORE},\n};",
        ):
            with self.subTest(text=text):
                self.assertIn(text, source)
        for member in (
            '.name = "group/full",',
            ".image = image_1,",
            ".size = 8U,",
            ".steps = 50U,",
            ".restarts = 2U,",
            ".inputs = inputs_1,",
            ".input_count = 1U,",
            ".port_wait = true,",
            ".events = events_1,",
            ".event_count = 3U,",
            ".port_lock_save = true,",
            ".port_random = true,",
            ".draws = draws_1,",
            ".draw_count = 2U,",
            ".port_payload_file = true,",
            ".port_mode_slot = true,",
            ".end = VM_CHECK_RESTART,",
            ".fault = PNP_VM_FAULT_NONE,",
            ".time = 5LL,",
            ".delay_ms = 0ULL,",
            ".strokes = strokes_1,",
            ".stroke_count = 1U,",
            ".reports = reports_1,",
            ".report_count = 2U,",
            ".registers = registers_1,",
            ".register_count = 1U,",
            ".boundaries = boundaries_1,",
            ".boundary_count = 2U,",
            ".reserved = reserved_1,",
            ".reserved_count = 1U,",
            ".writes = writes_1,",
            ".write_count = 1U,",
            ".leds = leds_1,",
            ".led_count = 3U,",
            ".exfil = exfil_1,",
            ".exfil_count = 1U,",
            ".attackmodes = attackmodes_1,",
            ".attackmode_count = 1U,",
            ".waits = waits_1,",
            ".wait_count = 1U,",
            ".handlers = handlers_1,",
            ".handler_count = 2U,",
            ".lock_saves = 1U,",
            ".bounds = bounds_1,",
            ".bound_count = 2U,",
            ".payload_files = payload_files_1,",
            ".payload_file_count = 2U,",
            ".mode_slots = mode_slots_1,",
            ".mode_slot_count = 2U,",
            ".checks = VM_CHECK_TIME | VM_CHECK_DELAY | VM_CHECK_STROKES | VM_CHECK_REPORTS | "
            "VM_CHECK_REGISTERS | VM_CHECK_BOUNDARIES | VM_CHECK_RESERVED | VM_CHECK_WRITES | "
            "VM_CHECK_LEDS | VM_CHECK_EXFIL | VM_CHECK_ATTACKMODES | VM_CHECK_WAITS | "
            "VM_CHECK_HANDLERS | VM_CHECK_LOCK_SAVES | VM_CHECK_BOUNDS | VM_CHECK_PAYLOAD_FILES | "
            "VM_CHECK_MODE_SLOTS,",
        ):
            with self.subTest(member=member):
                self.assertIn(f"\t\t{member}\n", source)
        self.assertIn("const size_t vm_check_case_count = 2U;", source)
        # The smallest case has no events, no lock_save, no draws, no payload_file and no
        # mode_slot: its port has none of these members.
        self.assertEqual(source.count(".port_wait = true,"), 1)
        self.assertEqual(source.count(".port_lock_save = true,"), 1)
        self.assertEqual(source.count(".port_random = true,"), 1)
        self.assertEqual(source.count(".port_payload_file = true,"), 1)
        self.assertEqual(source.count(".port_mode_slot = true,"), 1)

    def test_events_without_an_item(self) -> None:
        source = vm_vectors.generate(parse(case(events=[])))
        self.assertIn("\t\t.port_wait = true,\n", source)
        self.assertIn("\t\t.event_count = 0U,\n", source)
        # A list without an item has no array, and events are not an expectation.
        self.assertNotIn("events_0", source)
        self.assertIn("\t\t.checks = 0U,\n", source)

    def test_requests_for_the_handler(self) -> None:
        # A request is an event of the table with a value of its own; no answer is still an
        # expectation.
        document = expecting(handlers=[])
        document["events"] = ["5 handler", "6 caps_off"]
        source = vm_vectors.generate(parse(document))
        self.assertIn(
            "static const struct vm_check_event events_0[] = {\n"
            "\t{5LL, VM_CHECK_HANDLER}, {6LL, PNP_VM_EVENT_CAPS_OFF},\n};",
            source,
        )
        self.assertIn("\t\t.handler_count = 0U,\n", source)
        self.assertIn("\t\t.checks = VM_CHECK_HANDLERS,\n", source)
        self.assertNotIn("handlers_0", source)

    def test_lock_save(self) -> None:
        # The member gives the port lock_save; the count of its calls is an expectation of its
        # own, also when it is 0.
        source = vm_vectors.generate(parse(case(lock_save=True)))
        self.assertIn("\t\t.port_lock_save = true,\n", source)
        self.assertNotIn(".lock_saves", source)
        self.assertIn("\t\t.checks = 0U,\n", source)
        source = vm_vectors.generate(parse(case(lock_save=False)))
        self.assertNotIn("port_lock_save", source)
        source = vm_vectors.generate(parse(expecting(lock_saves=0)))
        self.assertNotIn("port_lock_save", source)
        self.assertIn("\t\t.lock_saves = 0U,\n", source)
        self.assertIn("\t\t.checks = VM_CHECK_LOCK_SAVES,\n", source)
        source = vm_vectors.generate(parse(expecting(lock_saves=2**32 - 1)))
        self.assertIn(f"\t\t.lock_saves = {2**32 - 1}U,\n", source)

    def test_draws(self) -> None:
        # The member gives the port random, also without a number; draws are no expectation.
        source = vm_vectors.generate(parse(case(draws=[])))
        self.assertIn("\t\t.port_random = true,\n", source)
        self.assertIn("\t\t.draw_count = 0U,\n", source)
        self.assertNotIn("draws_0", source)
        self.assertIn("\t\t.checks = 0U,\n", source)
        source = vm_vectors.generate(parse(case(draws=[0, 2**32 - 1])))
        self.assertIn(f"static const uint32_t draws_0[] = {{\n\t0U, {2**32 - 1}U,\n}};", source)
        source = vm_vectors.generate(parse(case()))
        self.assertNotIn("port_random", source)
        self.assertNotIn(".draw", source)

    def test_bounds(self) -> None:
        # The bounds are an expectation of their own, also when no call is expected, and they
        # do not give the port random.
        source = vm_vectors.generate(parse(expecting(bounds=[])))
        self.assertIn("\t\t.bound_count = 0U,\n", source)
        self.assertNotIn("bounds_0", source)
        self.assertIn("\t\t.checks = VM_CHECK_BOUNDS,\n", source)
        self.assertNotIn("port_random", source)
        source = vm_vectors.generate(parse(expecting(bounds=[1, 65536])))
        self.assertIn("static const uint32_t bounds_0[] = {\n\t1U, 65536U,\n};", source)

    def test_payload_file_and_mode_slot(self) -> None:
        # Each member gives the port its own; false gives none.
        source = vm_vectors.generate(parse(case(payload_file=True)))
        self.assertIn("\t\t.port_payload_file = true,\n", source)
        self.assertNotIn("port_mode_slot", source)
        self.assertIn("\t\t.checks = 0U,\n", source)
        source = vm_vectors.generate(parse(case(mode_slot=True)))
        self.assertIn("\t\t.port_mode_slot = true,\n", source)
        self.assertNotIn("port_payload_file", source)
        source = vm_vectors.generate(parse(case(payload_file=False, mode_slot=False)))
        self.assertNotIn("port_", source)

    def test_payload_files_and_mode_slots(self) -> None:
        # The calls are expectations of their own, also when none is expected, and they do
        # not give the port its members.
        source = vm_vectors.generate(parse(expecting(payload_files=[], mode_slots=[])))
        self.assertIn("\t\t.payload_file_count = 0U,\n", source)
        self.assertIn("\t\t.mode_slot_count = 0U,\n", source)
        self.assertNotIn("payload_files_0", source)
        self.assertNotIn("mode_slots_0", source)
        self.assertIn("\t\t.checks = VM_CHECK_PAYLOAD_FILES | VM_CHECK_MODE_SLOTS,\n", source)
        self.assertNotIn("port_", source)
        source = vm_vectors.generate(
            parse(expecting(payload_files=[f"{2**63 - 1} restore"], mode_slots=["0 restore"]))
        )
        self.assertIn(
            "static const struct vm_check_call payload_files_0[] = {\n"
            f"\t{{{2**63 - 1}LL, PNP_VM_PAYLOAD_FILE_RESTORE}},\n}};",
            source,
        )
        self.assertIn(
            "static const struct vm_check_call mode_slots_0[] = {\n"
            "\t{0LL, PNP_VM_MODE_SLOT_RESTORE},\n};",
            source,
        )

    def test_an_expectation_that_is_empty_is_compared(self) -> None:
        source = vm_vectors.generate(parse(expecting(strokes=[], writes=[])))
        self.assertIn("\t\t.stroke_count = 0U,\n", source)
        self.assertIn("\t\t.write_count = 0U,\n", source)
        self.assertIn("\t\t.checks = VM_CHECK_STROKES | VM_CHECK_WRITES,\n", source)
        # A list without an item has no array: the member stays a null pointer.
        self.assertNotIn("strokes_0", source)
        self.assertNotIn("writes_0", source)

    def test_numbers_at_their_limits(self) -> None:
        # A time and a sum of 0 are expectations like any other.
        source = vm_vectors.generate(parse(expecting(time=0, delay_ms=0)))
        self.assertIn("\t\t.time = 0LL,\n", source)
        self.assertIn("\t\t.delay_ms = 0ULL,\n", source)
        self.assertIn("\t\t.checks = VM_CHECK_TIME | VM_CHECK_DELAY,\n", source)
        source = vm_vectors.generate(parse(expecting(time=2**63 - 1, delay_ms=2**64 - 1)))
        self.assertIn(f"\t\t.time = {2**63 - 1}LL,\n", source)
        self.assertIn(f"\t\t.delay_ms = {2**64 - 1}ULL,\n", source)

    def test_image_without_a_byte(self) -> None:
        source = vm_vectors.generate(parse(case(image="", expect={"end": "refused none"})))
        self.assertNotIn("image_0", source)
        self.assertIn("\t\t.size = 0U,\n", source)
        self.assertIn("\t\t.end = VM_CHECK_REFUSED,\n", source)

    def test_buffer_holds_the_largest_image(self) -> None:
        cases = parse(
            case(name="group/short"),
            case(name="group/long", image="0400" * 300),
            case(name="group/middle", image="0400" * 7),
        )
        self.assertIn("uint8_t vm_check_buffer[600] = {0};", vm_vectors.generate(cases))

    def test_every_end_and_fault_has_a_name(self) -> None:
        for end, name in vm_vectors.ENDS.items():
            with self.subTest(end=end):
                source = vm_vectors.generate(parse(expecting(end=f"{end} none")))
                self.assertIn(f"\t\t.end = {name},\n", source)
        for fault, name in vm_vectors.FAULTS.items():
            with self.subTest(fault=fault):
                source = vm_vectors.generate(parse(expecting(end=f"done {fault}")))
                self.assertIn(f"\t\t.fault = {name},\n", source)

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_tables_are_the_c_that_the_comparison_declares(self) -> None:
        cases = parse(
            case(),
            FULL,
            case(name="group/empty", image="", expect={"end": "refused none"}),
            case(name="group/none", expect={"end": "done truncated", "strokes": [], "leds": []}),
            case(name="group/no-event", events=[], expect={"end": "blocked none", "waits": []}),
            # Every end and every fault, by its name in C.
            *(case(name=f"end/{end}", expect={"end": f"{end} none"}) for end in vm_vectors.ENDS),
            *(
                case(name=f"fault/{fault}", expect={"end": f"done {fault}"})
                for fault in vm_vectors.FAULTS
            ),
        )
        for name, source in (
            ("none.c", vm_vectors.generate([])),
            ("some.c", vm_vectors.generate(cases)),
        ):
            with self.subTest(name=name):
                tables = self.write(name, source)
                result = subprocess.run(
                    [
                        *CC,
                        "-std=c11",
                        "-Wall",
                        "-Wextra",
                        "-Wpedantic",
                        "-Werror",
                        "-fsyntax-only",
                        f"-I{ROOT / 'include'}",
                        f"-I{ROOT / 'tests' / 'lib' / 'vm' / 'src'}",
                        str(tables),
                    ],
                    capture_output=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 0, result.stderr.decode("utf-8", "replace"))


class GenerateCommandTest(ScratchTestCase):
    """The command that writes the tables."""

    def main(self, *arguments: str) -> tuple[int, str]:
        """The exit status of the command line and what it wrote to standard error."""
        errors = io.StringIO()
        with contextlib.redirect_stderr(errors):
            try:
                status = vm_vectors.main(list(arguments))
            except SystemExit as stop:
                status = stop.code if isinstance(stop.code, int) else 1
        return status, errors.getvalue()

    def test_tables_of_two_files(self) -> None:
        first = self.write("first.json", vector_file(case(name="a/one")))
        second = self.write("second.json", vector_file(case(name="b/one"), FULL))
        output = self.scratch / "tables.c"
        self.assertEqual(
            self.main("generate", "--output", str(output), str(first), str(second)), (0, "")
        )
        self.assertEqual(
            output.read_text(encoding="utf-8"),
            vm_vectors.generate(vm_vectors.load([first, second])),
        )

    def test_malformed_vector(self) -> None:
        vectors = self.write("vectors.json", vector_file(case(image="040")))
        output = self.scratch / "tables.c"
        status, errors = self.main("generate", "--output", str(output), str(vectors))
        self.assertEqual(status, 2)
        self.assertEqual(errors, f"vm_vectors.py: {vectors}: group/case: image: half a byte\n")
        self.assertFalse(output.exists())

    def test_output_that_cannot_be_written(self) -> None:
        vectors = self.write("vectors.json", vector_file(case()))
        output = self.scratch / "absent" / "tables.c"
        status, errors = self.main("generate", "--output", str(output), str(vectors))
        self.assertEqual(status, 2)
        self.assertIn(str(output), errors)

    def test_usage_errors(self) -> None:
        vectors = self.write("vectors.json", vector_file(case()))
        for arguments in (
            (),
            ("generate",),
            ("generate", str(vectors)),
            ("generate", "--output", str(self.scratch / "tables.c")),
            ("check", str(vectors)),
        ):
            with self.subTest(arguments=arguments):
                status, errors = self.main(*arguments)
                self.assertEqual(status, 2)
                self.assertIn("usage: vm_vectors.py", errors)

    def test_script_as_a_program(self) -> None:
        vectors = self.write("vectors.json", vector_file(case()))
        output = self.scratch / "tables.c"
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "generate", "--output", str(output), str(vectors)],
            capture_output=True,
            check=False,
        )
        self.assertEqual((result.returncode, result.stdout, result.stderr), (0, b"", b""))
        self.assertEqual(output.read_text(encoding="utf-8"), vm_vectors.generate(parse(case())))


class VectorFilesTest(unittest.TestCase):
    """The vector files of the repository."""

    def test_every_ruling_is_a_rule_of_the_readme(self) -> None:
        readme = (ROOT / "lib" / "vm" / "README.md").read_text(encoding="utf-8")
        rules = set(re.findall(r"^\| (R[0-9]+) \|", readme, flags=re.MULTILINE))
        self.assertTrue(rules)
        files = sorted(VECTORS.glob("*.json"))
        self.assertTrue(files)
        for path in files:
            for document in json.loads(path.read_text(encoding="utf-8"))["cases"]:
                if "ruling" in document:
                    with self.subTest(file=path.name, name=document["name"]):
                        self.assertIn(document["ruling"], rules)


# Two cases that the machine passes, and one whose expectation is wrong. Their
# images hold units that are no instruction: the machine passes over them.
TWO_UNITS = {
    "name": "frame/two-units",
    "image": "ffff ffff",
    "expect": {"end": "done none", "time": 0, "boundaries": [0, 1, 2]},
}
ODD_LENGTH = {"name": "image/odd-length", "image": "ffff ff", "expect": {"end": "refused none"}}
WRONG_FRAME = {
    "name": "frame/wrong-frame",
    "image": "ffff ffff",
    "expect": {"end": "done none", "boundaries": [0, 2]},
}


def wrong(
    name: str,
    image: str,
    *,
    events: list[str] | None = None,
    lock_save: bool = False,
    draws: list[int] | None = None,
    payload_file: bool = False,
    mode_slot: bool = False,
    **expect: Any,
) -> dict[str, Any]:
    """A case that expects a clean end, with expectations added or changed.

    The case has the members events, lock_save, draws, payload_file and mode_slot when they
    are given.
    """
    document = {"name": f"wrong/{name}", "image": image, "expect": {"end": "done none", **expect}}
    if events is not None:
        document["events"] = events
    if lock_save:
        document["lock_save"] = True
    if draws is not None:
        document["draws"] = draws
    if payload_file:
        document["payload_file"] = True
    if mode_slot:
        document["mode_slot"] = True
    return document


# A random integer to a register, between the bounds that it starts with: a call of random
# with the bound 10.
INTEGER = "e8e8 0000 e8e8 e801 0001 a842 0000"


# Vectors that are wrong, each with the difference that the comparison must find. A
# comparison that lets one of them pass would let a machine that is wrong pass as well.
WRONG = (
    # How a run ends, the frame of an image, and what an image holds at the end.
    (
        wrong("end", "ffff", end="running none"),
        "ended as done with fault none, expected running with fault none",
    ),
    (
        wrong("fault", "e8e8 0000"),
        "ended as done with fault pool, expected done with fault none",
    ),
    (
        wrong("fault-missing", "ffff", end="done pool"),
        "ended as done with fault none, expected done with fault pool",
    ),
    (
        wrong("refused", "ffff ff"),
        "ended as refused with fault none, expected done with fault none",
    ),
    (wrong("time-late", "ffff", time=1), "ended at 0 ms, expected 1 ms"),
    (wrong("delay-missing", "ffff", delay_ms=1), "delays of 0 ms, expected 1 ms"),
    (wrong("stroke-missing", "ffff", strokes=["4"]), "0 keystrokes, expected 1"),
    (wrong("report-missing", "ffff", reports=["0 0000040000000000"]), "0 reports, expected 1"),
    (wrong("write-missing", "ffff", writes=["4281 1"]), "0 writes, expected 1"),
    (wrong("led-missing", "ffff", leds=[1]), "0 LED commands, expected 1"),
    (wrong("exfil-missing", "ffff", exfil=["1"]), "0 exfiltrated values, expected 1"),
    (
        wrong("statement-missing", "ffff", attackmodes=["1"]),
        "0 attack mode statements, expected 1",
    ),
    (
        wrong("boundary-first", "e8e8 e8e8 ffff", boundaries=[0, 1, 2, 3]),
        "boundary 0: unit 2, expected 0",
    ),
    (wrong("boundary-early", "ffff ffff", boundaries=[0, 2]), "boundary 1: unit 1, expected 2"),
    (wrong("boundary-late", "f6e9 6842", boundaries=[0, 1, 2]), "boundary 1: unit 2, expected 1"),
    (
        wrong("boundary-missing", "ffff ffff", boundaries=[0, 1]),
        "boundary 2: unit 2, none expected",
    ),
    (
        wrong("boundary-beyond", "ffff", boundaries=[0, 1, 2]),
        "the framing ends at unit 1, expected 2 next",
    ),
    (
        wrong("register-count", "e8e8 0500 e8e8", registers=["5", "0"]),
        "registers: the pool has 1, the case lists 2",
    ),
    (
        wrong("register-missing", "e8e8 0500 0600 e8e8", registers=["5"]),
        "registers: the pool has 2, the case lists 1",
    ),
    (
        wrong("register-without-pool", "ffff ffff", registers=["ffff"]),
        "registers: the pool has 0, the case lists 1",
    ),
    (wrong("register-low", "e8e8 0500 e8e8", registers=["4"]), "register 1: 5, expected 4"),
    (wrong("register-high", "e8e8 0500 e8e8", registers=["6"]), "register 1: 5, expected 6"),
    (
        wrong("reserved-low", "ffff", reserved={"4280": "0"}),
        "reserved variable 4280: 1, expected 0",
    ),
    (
        wrong("reserved-high", "ffff", reserved={"4280": "2"}),
        "reserved variable 4280: 1, expected 2",
    ),
    (
        wrong("reserved-unknown", "ffff", reserved={"4267": "0"}),
        "the case states 4267, which is no reserved variable",
    ),
    # The other ends and faults, each by its name in the message.
    (
        wrong("restart-missing", "ffff", end="restart none"),
        "ended as done with fault none, expected restart with fault none",
    ),
    (
        wrong("truncated-missing", "ffff", end="done truncated"),
        "ended as done with fault none, expected done with fault truncated",
    ),
    (
        wrong("block-missing", "ffff", end="done block"),
        "ended as done with fault none, expected done with fault block",
    ),
    (
        wrong("target-missing", "ffff", end="done target"),
        "ended as done with fault none, expected done with fault target",
    ),
    (
        wrong("stack-missing", "ffff", end="done stack"),
        "ended as done with fault none, expected done with fault stack",
    ),
    (
        wrong("unsupported-missing", "ffff", end="done unsupported"),
        "ended as done with fault none, expected done with fault unsupported",
    ),
    # Keystrokes and delays.
    (wrong("time-early", "0400", time=4), "ended at 5 ms, expected 4 ms"),
    (wrong("delay-short", "0014", delay_ms=21), "delays of 20 ms, expected 21 ms"),
    (wrong("delay-long", "0014", delay_ms=19), "delays of 20 ms, expected 19 ms"),
    (wrong("stroke-low", "0400", strokes=["5"]), "keystroke 0: 0004, expected 0005"),
    (wrong("stroke-high", "0400", strokes=["3"]), "keystroke 0: 0004, expected 0003"),
    (wrong("stroke-unexpected", "0400", strokes=[]), "keystroke 0: 0004, none expected"),
    (
        wrong("report-early", "0400", reports=["1 0000040000000000", "5 0000000000000000"]),
        "report 0: 0000040000000000 at 0 ms, expected 0000040000000000 at 1 ms",
    ),
    (
        wrong("report-late", "0400", reports=["0 0000040000000000", "4 0000000000000000"]),
        "report 1: 0000000000000000 at 5 ms, expected 0000000000000000 at 4 ms",
    ),
    (
        wrong("report-bytes-low", "0400", reports=["0 0000050000000000", "5 0000000000000000"]),
        "report 0: 0000040000000000 at 0 ms, expected 0000050000000000 at 0 ms",
    ),
    (
        wrong("report-bytes-high", "0400", reports=["0 0000030000000000", "5 0000000000000000"]),
        "report 0: 0000040000000000 at 0 ms, expected 0000030000000000 at 0 ms",
    ),
    (
        wrong("report-unexpected", "0400", reports=["0 0000040000000000"]),
        "report 1: 0000000000000000 at 5 ms, none expected",
    ),
    (
        wrong(
            "report-count",
            "0400",
            reports=["0 0000040000000000", "5 0000000000000000", "5 0000000000000000"],
        ),
        "2 reports, expected 3",
    ),
    # Assignments: the jitter maximum, 20 at first, becomes TRUE.
    (
        wrong("write-value-low", "e801 a342 6842 0000", writes=["42a3 2"]),
        "write 0: 42a3 = 1, expected 42a3 = 2",
    ),
    (
        wrong("write-value-high", "e801 a342 6842 0000", writes=["42a3 0"]),
        "write 0: 42a3 = 1, expected 42a3 = 0",
    ),
    (
        wrong("write-id-low", "e801 a342 6842 0000", writes=["42a4 1"]),
        "write 0: 42a3 = 1, expected 42a4 = 1",
    ),
    (
        wrong("write-id-high", "e801 a342 6842 0000", writes=["42a2 1"]),
        "write 0: 42a3 = 1, expected 42a2 = 1",
    ),
    (
        wrong("write-unexpected", "e801 a342 6842 0000", writes=[]),
        "write 0: 42a3 = 1, none expected",
    ),
    (
        wrong("reserved-unlisted", "e801 a342 6842 0000", reserved={}),
        "reserved variable 42a3: 1, expected 14",
    ),
    # A jump into the operand of the instruction after it.
    (
        wrong("not-a-boundary", "f8f8 0300 f6e9 0400", boundaries=[0, 2, 4]),
        "an instruction runs at unit 3, which is no boundary",
    ),
    # The green LED, the exfiltration of TRUE, attack mode HID.
    (wrong("led-low", "ebed", leds=[2]), "LED command 0: 1, expected 2"),
    (wrong("led-high", "ebed", leds=[0]), "LED command 0: 1, expected 0"),
    (wrong("led-unexpected", "ebed", leds=[]), "LED command 0: 1, none expected"),
    (wrong("exfil-low", "f6e9 6842", exfil=["2"]), "exfiltrated value 0: 1, expected 2"),
    (wrong("exfil-high", "f6e9 6842", exfil=["0"]), "exfiltrated value 0: 1, expected 0"),
    (wrong("exfil-unexpected", "f6e9 6842", exfil=[]), "exfiltrated value 0: 1, none expected"),
    (
        wrong("statement-text-low", "f1f1 f1f1", attackmodes=["1 vid=3412"]),
        'attack mode statement 0: "1", expected "1 vid=3412"',
    ),
    (
        wrong("statement-text-high", "f1f1 f1f1", attackmodes=["0"]),
        'attack mode statement 0: "1", expected "0"',
    ),
    (
        wrong("statement-unexpected", "f1f1 f1f1", attackmodes=[]),
        'attack mode statement 0: "1", none expected',
    ),
    # Waits for an event, the end blocked, and the clock that events move.
    (wrong("wait-missing", "ffff", waits=["0 button"]), "0 calls of wait, expected 1"),
    (
        wrong("wait-without-member", "eaea", end="blocked none"),
        "ended as done with fault unsupported, expected blocked with fault none",
    ),
    (
        wrong("blocked-missing", "eaea", events=[]),
        "ended as blocked with fault none, expected done with fault none",
    ),
    (
        wrong("blocked-unexpected", "ffff", events=[], end="blocked none"),
        "ended as done with fault none, expected blocked with fault none",
    ),
    (
        wrong("wait-late", "eaea", events=[], end="blocked none", waits=["1 button"]),
        "wait 0: button at 0 ms, expected button at 1 ms",
    ),
    (
        wrong("wait-early", "0400 eaea", events=[], end="blocked none", waits=["4 button"]),
        "wait 0: button at 5 ms, expected button at 4 ms",
    ),
    (
        wrong("wait-events-other", "eaea", events=[], end="blocked none", waits=["0 caps_on"]),
        "wait 0: button at 0 ms, expected caps_on at 0 ms",
    ),
    (
        wrong("wait-events-fewer", "03ea", events=[], end="blocked none", waits=["0 caps_on"]),
        "wait 0: caps_on+caps_off at 0 ms, expected caps_on at 0 ms",
    ),
    (
        wrong("wait-unexpected", "eaea", events=[], end="blocked none", waits=[]),
        "wait 0: button at 0 ms, none expected",
    ),
    (
        wrong("wait-count", "eaea", events=[], end="blocked none", waits=["0 button", "0 button"]),
        "1 calls of wait, expected 2",
    ),
    (
        wrong("time-of-the-event", "eaea 0400", events=["10 button"], time=10),
        "ended at 15 ms, expected 10 ms",
    ),
    (
        wrong(
            "report-after-the-event",
            "eaea 0400",
            events=["10 button"],
            reports=["0 0000040000000000", "5 0000000000000000"],
        ),
        "report 0: 0000040000000000 at 10 ms, expected 0000040000000000 at 0 ms",
    ),
    # Requests for the handler: the payload of the first defines one whose body is its close.
    (
        wrong("handler-taken", "eaee 0001 ebf4 0001", events=["5 handler"], handlers=[False]),
        "request 0 for the handler: true, expected false",
    ),
    (
        wrong("handler-dropped", "ffff", events=["0 handler"], handlers=[True]),
        "request 0 for the handler: false, expected true",
    ),
    (
        wrong("handler-unexpected", "ffff", events=["0 handler"], handlers=[]),
        "request 0 for the handler: false, none expected",
    ),
    (
        wrong("handler-count", "ffff", events=["0 handler"], handlers=[False, False]),
        "1 requests for the handler, expected 2",
    ),
    (wrong("handler-missing", "ffff", handlers=[True]), "0 requests for the handler, expected 1"),
    (
        wrong("time-of-the-handler", "eaee 0001 0400 ebf4 0001", events=["20 handler"], time=20),
        "ended at 25 ms, expected 20 ms",
    ),
    # The save of the lock state, with the port's member lock_save and without it.
    (
        wrong("lock-saves-fewer", "eaeb", lock_save=True, lock_saves=2),
        "1 calls of lock_save, expected 2",
    ),
    (
        wrong("lock-saves-more", "eaeb eaeb", lock_save=True, lock_saves=1),
        "2 calls of lock_save, expected 1",
    ),
    (
        wrong("lock-save-missing", "ffff", lock_save=True, lock_saves=1),
        "0 calls of lock_save, expected 1",
    ),
    (
        wrong("lock-save-without-member", "eaeb", lock_saves=0),
        "ended as done with fault unsupported, expected done with fault none",
    ),
    (
        wrong("lock-save-member", "eaeb", lock_save=True, end="done unsupported"),
        "ended as done with fault none, expected done with fault unsupported",
    ),
    # The draws of random values and of gaps, with the port's member random and without it.
    (wrong("draw-beyond-the-bound", INTEGER, draws=[10]), "draw 0: 10, not below the bound 10"),
    (wrong("draw-missing", INTEGER, draws=[]), "draw 0: no number left for the bound 10"),
    (
        wrong("draw-after-the-last", INTEGER + " e801 0001 a842 0000", draws=[9]),
        "draw 1: no number left for the bound 10",
    ),
    (wrong("bound-other", INTEGER, draws=[0], bounds=[11]), "draw 0: bound 10, expected 11"),
    (wrong("bound-unexpected", INTEGER, draws=[0], bounds=[]), "draw 0: bound 10, none expected"),
    (
        wrong("bound-of-a-gap", "e801 a242 6842 0000 0400 0500", draws=[0, 0], bounds=[20, 20]),
        "draw 0: bound 21, expected 20",
    ),
    (
        wrong("random-calls-fewer", INTEGER, draws=[0, 0], bounds=[10, 10]),
        "1 calls of random, expected 2",
    ),
    (
        wrong("draw-without-member", INTEGER, bounds=[]),
        "ended as done with fault unsupported, expected done with fault none",
    ),
    (
        wrong("draw-member", INTEGER, draws=[0], end="done unsupported"),
        "ended as done with fault none, expected done with fault unsupported",
    ),
    # The calls of payload_file and of mode_slot, with the port's members and without them.
    (
        wrong("payload-file-late", "f8e9", payload_file=True, payload_files=["1 hide"]),
        "payload_file 0: hide at 0 ms, expected hide at 1 ms",
    ),
    (
        wrong("payload-file-early", "0400 f9e9", payload_file=True, payload_files=["4 restore"]),
        "payload_file 0: restore at 5 ms, expected restore at 4 ms",
    ),
    (
        wrong("payload-file-other", "f8e9", payload_file=True, payload_files=["0 restore"]),
        "payload_file 0: hide at 0 ms, expected restore at 0 ms",
    ),
    (
        wrong("payload-file-unexpected", "f8e9", payload_file=True, payload_files=[]),
        "payload_file 0: hide at 0 ms, none expected",
    ),
    (
        wrong("payload-files-fewer", "f8e9", payload_file=True, payload_files=["0 hide"] * 2),
        "1 calls of payload_file, expected 2",
    ),
    (
        wrong("payload-file-without-member", "f8e9", mode_slot=True, payload_files=[]),
        "ended as done with fault unsupported, expected done with fault none",
    ),
    (
        wrong("payload-file-member", "f9e9", payload_file=True, end="done unsupported"),
        "ended as done with fault none, expected done with fault unsupported",
    ),
    (
        wrong("mode-slot-late", "0400 eae9", mode_slot=True, mode_slots=["6 save"]),
        "mode_slot 0: save at 5 ms, expected save at 6 ms",
    ),
    (
        wrong("mode-slot-other", "ebe9", mode_slot=True, mode_slots=["0 save"]),
        "mode_slot 0: restore at 0 ms, expected save at 0 ms",
    ),
    (
        wrong("mode-slot-unexpected", "eae9", mode_slot=True, mode_slots=[]),
        "mode_slot 0: save at 0 ms, none expected",
    ),
    (
        wrong("mode-slots-fewer", "ebe9", mode_slot=True, mode_slots=["0 restore"] * 2),
        "1 calls of mode_slot, expected 2",
    ),
    (
        wrong("mode-slot-without-member", "eae9", payload_file=True, mode_slots=[]),
        "ended as done with fault unsupported, expected done with fault none",
    ),
    (
        wrong("mode-slot-member", "eae9", mode_slot=True, end="done unsupported"),
        "ended as done with fault none, expected done with fault unsupported",
    ),
)


class RunTest(ScratchTestCase):
    """The command that builds the machine for the host and runs cases."""

    # Both sanitisers, and a stop at the first undefined behaviour: without the
    # stop the program reports the behaviour and still ends with 0.
    SANITIZERS = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]

    def run_script(
        self, *arguments: str, directory: Path | None = None
    ) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "run", *arguments],
            capture_output=True,
            text=True,
            check=False,
            cwd=directory,
        )

    def test_command_of_the_compiler(self) -> None:
        tables, program = Path("tables.c"), Path("program")
        plain = vm_vectors.host_command(["a-compiler", "--an-argument"], False, tables, program)
        sanitized = vm_vectors.host_command(["a-compiler", "--an-argument"], True, tables, program)
        self.assertEqual(plain[:2], ["a-compiler", "--an-argument"])
        self.assertEqual(plain[-3:], ["tables.c", "-o", "program"])
        for flag in (
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Wpedantic",
            "-Wshadow",
            "-Wconversion",
            "-Werror",
            "-fno-common",
        ):
            with self.subTest(flag=flag):
                self.assertIn(flag, plain)
        self.assertEqual(
            [argument for argument in sanitized if argument not in plain], self.SANITIZERS
        )
        sources = [Path(argument).name for argument in plain if argument.endswith(".c")]
        self.assertIn("vm_exec.c", sources)
        self.assertIn("vm_check.c", sources)
        # The test suite's own main() needs Zephyr: it is not a part of the host program.
        self.assertEqual(sources.count("main.c"), 1)

    def test_words_of_a_compiler(self) -> None:
        self.assertEqual(vm_vectors.compiler_command("cc"), ["cc"])
        self.assertEqual(vm_vectors.compiler_command("ccache gcc"), ["ccache", "gcc"])
        self.assertEqual(vm_vectors.compiler_command("'/a path/cc' -O0"), ["/a path/cc", "-O0"])
        for text in (" ", "cc '"):
            with self.subTest(text=text), self.assertRaises(VectorError):
                vm_vectors.compiler_command(text)

    def test_cases_of_the_repository_when_no_file_is_named(self) -> None:
        files = sorted(VECTORS.glob("*.json"))
        self.assertTrue(files)
        with mock.patch.object(vm_vectors, "run", return_value=0) as ran:
            self.assertEqual(vm_vectors.main(["run"]), 0)
        self.assertEqual(ran.call_args.args[0], vm_vectors.load(files))

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_cases_that_pass(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS, ODD_LENGTH))
        result = self.run_script(str(vectors))
        self.assertEqual(
            (result.returncode, result.stdout, result.stderr),
            (0, "2 vectors and the interface: 0 failed\n", ""),
        )

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_case_that_fails(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS, WRONG_FRAME))
        result = self.run_script(str(vectors))
        self.assertEqual(result.returncode, 1)
        self.assertEqual(
            result.stdout,
            "FAIL frame/wrong-frame: boundary 1: unit 1, expected 2\n"
            "2 vectors and the interface: 1 failed\n",
        )

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_wrong_vectors_fail(self) -> None:
        vectors = self.write("vectors.json", vector_file(*(document for document, _ in WRONG)))
        # With the sanitisers: a difference takes paths that a run without one never does.
        result = self.run_script("--sanitize", str(vectors))
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        lines = result.stdout.splitlines()
        for document, message in WRONG:
            with self.subTest(name=document["name"]):
                self.assertIn(f"FAIL {document['name']}: {message}", lines)
        self.assertEqual(lines[-1], f"{len(WRONG)} vectors and the interface: {len(WRONG)} failed")
        self.assertEqual(len(lines), len(WRONG) + 1)

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_build_directory_of_one_dot(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        directory = self.scratch / "build"
        directory.mkdir()
        result = self.run_script("--build-dir", ".", str(vectors), directory=directory)
        self.assertEqual(
            (result.returncode, result.stdout, result.stderr),
            (0, "1 vectors and the interface: 0 failed\n", ""),
        )
        self.assertTrue((directory / "vm_host").is_file())

    @unittest.skipUnless(COMPILER, "no C compiler on this host")
    def test_build_directory_keeps_the_program(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        directory = self.scratch / "build" / "host"
        result = self.run_script("--build-dir", str(directory), str(vectors))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((directory / "vm_host").is_file())
        self.assertEqual(
            (directory / "vm_cases.c").read_text(encoding="utf-8"),
            vm_vectors.generate(parse(TWO_UNITS)),
        )

    def test_directory_that_cannot_be_made(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A build directory below a file, and one that is a file: not even a user
        # who may write anywhere can make them.
        for directory in (vectors / "build", vectors):
            with self.subTest(directory=directory):
                result = self.run_script("--build-dir", str(directory), str(vectors))
                self.assertEqual((result.returncode, result.stdout), (1, ""))
                self.assertTrue(
                    result.stderr.startswith(
                        "vm_vectors.py: cannot write the tables of the host program: "
                    ),
                    result.stderr,
                )
        # No temporary directory.
        errors = io.StringIO()
        with (
            mock.patch.object(
                vm_vectors.tempfile, "TemporaryDirectory", side_effect=OSError("no room")
            ),
            contextlib.redirect_stderr(errors),
        ):
            self.assertEqual(vm_vectors.main(["run", str(vectors)]), 1)
        self.assertEqual(
            errors.getvalue(),
            "vm_vectors.py: cannot make a directory for the host program: no room\n",
        )

    def test_compiler_that_is_not_there(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        compiler = self.scratch / "no-compiler"
        result = self.run_script("--cc", str(compiler), str(vectors))
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertIn(f"vm_vectors.py: cannot run the compiler '{compiler}'", result.stderr)

    def test_compiler_of_the_environment(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        compiler = self.scratch / "no-compiler"
        result = subprocess.run(
            [sys.executable, str(SCRIPT), "run", str(vectors)],
            env={**os.environ, "CC": str(compiler)},
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn(f"vm_vectors.py: cannot run the compiler '{compiler}'", result.stderr)

    def test_compiler_that_fails(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        compiler = self.write("refuse", "#!/bin/sh\nexit 1\n")
        compiler.chmod(0o755)
        result = self.run_script("--cc", str(compiler), str(vectors))
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertEqual(result.stderr, "vm_vectors.py: the host program was not built\n")

    def test_compiler_with_an_argument(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A compiler that notes its first argument and builds nothing.
        compiler = self.write("note", '#!/bin/sh\nprintf "%s" "$1" > "$0.first"\nexit 1\n')
        compiler.chmod(0o755)
        result = self.run_script("--cc", f"{compiler} --an-argument", str(vectors))
        self.assertEqual(result.returncode, 1)
        self.assertEqual((self.scratch / "note.first").read_text(encoding="utf-8"), "--an-argument")

    def test_compiler_of_the_environment_with_an_argument(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A compiler that notes its first argument and builds nothing.
        compiler = self.write("note", '#!/bin/sh\nprintf "%s" "$1" > "$0.first"\nexit 1\n')
        compiler.chmod(0o755)
        environment = {**os.environ, "CC": f"{compiler} --of-the-environment"}
        # The compiler of --cc comes before the one of the environment.
        for options, first in (
            ((), "--of-the-environment"),
            (("--cc", f"{compiler} --of-the-option"), "--of-the-option"),
        ):
            with self.subTest(options=options):
                result = subprocess.run(
                    [sys.executable, str(SCRIPT), "run", *options, str(vectors)],
                    env=environment,
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertEqual(result.returncode, 1)
                self.assertEqual((self.scratch / "note.first").read_text(encoding="utf-8"), first)

    def test_sanitisers_reach_the_compiler(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A compiler that notes its arguments, one to a line, and builds nothing.
        compiler = self.write("note", '#!/bin/sh\nprintf "%s\\n" "$@" > "$0.arguments"\nexit 1\n')
        compiler.chmod(0o755)
        for options, sanitizers in (((), []), (("--sanitize",), self.SANITIZERS)):
            # In a temporary directory, and in a build directory.
            for directory in ((), ("--build-dir", str(self.scratch / "build"))):
                with self.subTest(options=options, directory=directory):
                    result = self.run_script(
                        "--cc", str(compiler), *options, *directory, str(vectors)
                    )
                    self.assertEqual(result.returncode, 1)
                    noted = (self.scratch / "note.arguments").read_text(encoding="utf-8")
                    self.assertEqual(
                        [argument for argument in noted.splitlines() if "sanitize" in argument],
                        sanitizers,
                    )

    def test_program_that_cannot_be_started(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        for name, writes in (
            # A compiler that writes no program, and one that writes a file that
            # cannot be run.
            ("nothing", ""),
            ("unrunnable", 'while [ "$1" != "-o" ]; do shift; done\nprintf "" > "$2"\n'),
        ):
            with self.subTest(name=name):
                compiler = self.write(name, f"#!/bin/sh\n{writes}exit 0\n")
                compiler.chmod(0o755)
                result = self.run_script("--cc", str(compiler), str(vectors))
                self.assertEqual((result.returncode, result.stdout), (1, ""))
                self.assertTrue(
                    result.stderr.startswith("vm_vectors.py: cannot run the host program: "),
                    result.stderr,
                )

    def test_program_that_is_stopped(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A compiler whose program stops itself with a signal. The signal is
        # SIGKILL: after a signal that dumps core, such as SIGSEGV, some systems
        # keep a crash report of the program for every run of this test.
        compiler = self.write(
            "stopper",
            '#!/bin/sh\nwhile [ "$1" != "-o" ]; do shift; done\n'
            "printf '#!/bin/sh\\nkill -KILL $$\\n' > \"$2\"\nchmod +x \"$2\"\n",
        )
        compiler.chmod(0o755)
        result = self.run_script("--cc", str(compiler), str(vectors))
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertEqual(result.stderr, "vm_vectors.py: the host program was stopped by signal 9\n")

    def test_program_that_does_not_end(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # A compiler whose program sleeps.
        compiler = self.write(
            "sleeper",
            '#!/bin/sh\nwhile [ "$1" != "-o" ]; do shift; done\n'
            "printf '#!/bin/sh\\nexec sleep 60\\n' > \"$2\"\nchmod +x \"$2\"\n",
        )
        compiler.chmod(0o755)
        result = self.run_script("--cc", str(compiler), "--timeout", "1", str(vectors))
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertEqual(
            result.stderr, "vm_vectors.py: the host program did not end within the limit of 1 s\n"
        )

    def test_time_limit(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        for options, seconds in (
            ((), 300),
            (("--timeout", "7"), 7),
            (("--timeout", "007"), 7),
            (("--timeout", "86400"), 86400),
        ):
            with self.subTest(options=options):
                with mock.patch.object(vm_vectors, "run", return_value=0) as ran:
                    self.assertEqual(vm_vectors.main(["run", *options, str(vectors)]), 0)
                self.assertEqual(ran.call_args.args[4], seconds)

    def test_time_limit_that_is_none(self) -> None:
        vectors = self.write("vectors.json", vector_file(TWO_UNITS))
        # Digits of ASCII only, which int() alone does not require, and a day at
        # most: a limit beyond what a float holds would stop the script.
        for seconds in (
            "0",
            "000",
            "-1",
            "soon",
            "1.5",
            " 5",
            "1_0",
            "\N{FULLWIDTH DIGIT FIVE}",
            "86401",
            "1" + "0" * 400,
        ):
            with self.subTest(seconds=seconds):
                result = self.run_script("--timeout", seconds, str(vectors))
                self.assertEqual((result.returncode, result.stdout), (2, ""))
                self.assertIn("usage: vm_vectors.py", result.stderr)
                self.assertIn(
                    f"argument --timeout: {seconds!r} is not a whole number of seconds from 1 "
                    "to 86400",
                    result.stderr,
                )

    def test_no_case(self) -> None:
        vectors = self.write("vectors.json", vector_file())
        result = self.run_script(str(vectors))
        self.assertEqual(
            (result.returncode, result.stdout, result.stderr),
            (2, "", "vm_vectors.py: no case to run\n"),
        )

    def test_malformed_vector(self) -> None:
        vectors = self.write("vectors.json", vector_file(case(image="040")))
        result = self.run_script(str(vectors))
        self.assertEqual((result.returncode, result.stdout), (2, ""))
        self.assertEqual(
            result.stderr, f"vm_vectors.py: {vectors}: group/case: image: half a byte\n"
        )


def traces(output: str) -> list[list[str]]:
    """The output of the trace, one list of lines per run, from "# <name>" to "."."""
    runs: list[list[str]] = []
    for line in output.splitlines():
        if line.startswith("# "):
            runs.append([])
        runs[-1].append(line)
    return runs


def what_a_trace_says(lines: list[str]) -> dict[str, Any]:
    """The lines of one run, in the members of a vector.

    "instructions" is the I lines, "handler" the H lines, and "delivered" the T lines: the
    time and the name of each event that the run delivered, and whether it ended a wait, or
    for a request for the handler whether the machine took it. "handlers" is the answers to
    the requests alone, "lock_saves" counts the K lines, "bounds" is the bounds of the N
    lines and "draws" the numbers that they give, None for a call that went wrong.
    "payload_files" and "mode_slots" are the F and the M lines.
    """
    events: dict[str, list[list[str]]] = {kind: [] for kind in "BIHDSRLXAWPTKNFMGVE"}
    for line in lines[1:-1]:
        kind, _, rest = line.partition(" ")
        events[kind].append(rest.split())
    (end,) = events["E"]
    said: dict[str, Any] = {
        "end": end[0],
        "fault": end[1],
        "time": int(end[2]),
        "steps": int(end[3]),
        "instructions": [(int(unit), int(word, 16)) for unit, word in events["I"]],
        "delay_ms": sum(int(ms) for (ms,) in events["D"]),
        "strokes": tuple(int(key, 16) for (key,) in events["S"]),
        "reports": tuple((int(time), bytes.fromhex(report)) for time, report in events["R"]),
        "leds": tuple(int(led, 16) for (led,) in events["L"]),
        "exfil": tuple(int(value, 16) for (value,) in events["X"]),
        "attackmodes": tuple(" ".join(words) for words in events["A"]),
        "writes": tuple((int(key, 16), int(value, 16)) for key, value in events["W"]),
        "waits": tuple((int(time), tuple(names.split("+"))) for time, names in events["P"]),
        "delivered": tuple(
            (int(time), name, {"0": False, "1": True}[ended]) for time, name, ended in events["T"]
        ),
        "handler": [(int(unit), {"0": 0, "1": 1}[value]) for unit, value in events["H"]],
        "lock_saves": len(events["K"]),
        "bounds": tuple(int(bound) for bound, _ in events["N"]),
        "draws": tuple(None if number == "-" else int(number) for _, number in events["N"]),
        "payload_files": tuple((int(time), word) for time, word in events["F"]),
        "mode_slots": tuple((int(time), word) for time, word in events["M"]),
        "boundaries": None,
        "registers": None,
        "reserved": {},
    }
    said["handlers"] = tuple(taken for _, name, taken in said["delivered"] if name == "handler")
    # A machine that refused its image frames nothing and holds nothing.
    if events["B"]:
        (units,) = events["B"]
        said["boundaries"] = tuple(int(unit) for unit in units)
        (registers,) = events["G"]
        said["registers"] = tuple(int(value, 16) for value in registers)
        (values,) = events["V"]
        said["reserved"] = {
            int(key, 16): int(value, 16) for key, value in (pair.split("=") for pair in values)
        }
    return said


@unittest.skipUnless(COMPILER, "no C compiler on this host")
class TraceTest(unittest.TestCase):
    """The trace of the host program that the script builds: it prints what the machine does."""

    program: Path

    @classmethod
    def setUpClass(cls) -> None:
        build = tempfile.TemporaryDirectory()
        cls.addClassCleanup(build.cleanup)
        directory = Path(build.name)
        vectors = directory / "vectors.json"
        vectors.write_text(vector_file(TWO_UNITS), encoding="utf-8")
        # With the sanitisers: they see what the trace does with its memory as well.
        result = subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "run",
                "--sanitize",
                "--build-dir",
                build.name,
                str(vectors),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        cls.program = directory / "vm_host"
        if not cls.program.is_file():
            raise AssertionError(f"the host program was not built: {result.stderr}")

    def trace(self, jobs: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.program), "trace"], input=jobs, capture_output=True, text=True, check=False
        )

    def test_lines_of_a_run(self) -> None:
        # A pool of one register, then two units that are no instruction.
        result = self.trace("job one\nimage e8e80500e8e8ffffffff\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        lines = result.stdout.splitlines()
        self.assertEqual(
            [line for line in lines if not line.startswith("V ")],
            ["# one", "B 3 4 5", "I 3 ffff", "I 4 ffff", "G 5", "E done none 0 3", "."],
        )
        # One value per reserved variable, after the registers.
        self.assertRegex(lines[5], r"^V( 42[0-9a-f]{2}=[0-9a-f]{1,4}){44}$")

    def test_job_without_an_image(self) -> None:
        # A job starts without the image of the job before it.
        result = self.trace("job one\nimage e8e80500e8e8ffffffff\nrun\njob two\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(traces(result.stdout)[1], ["# two", "E refused none 0 0", "."])

    def test_every_run_starts_from_the_image_as_read(self) -> None:
        # The payload adds 1 to its register: a run of the image as the run
        # before it left it would end with 2 there.
        result = self.trace("job again\nimage e8e80000e8e8e801000100016842e802\nrun\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        first, again = traces(result.stdout)
        self.assertEqual(again, first)
        self.assertEqual(what_a_trace_says(first)["registers"], (1,))

    def test_step_limit(self) -> None:
        # Three units that are no instruction: the payload ends at the fourth step.
        result = self.trace(
            "job limits\nimage ffffffffffff\nsteps 2\nrun\nsteps 0\nrun\n"
            "steps 4294967295\nrestarts 4294967295\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [run[-2] for run in traces(result.stdout)],
            ["E running none 0 2", "E running none 0 0", "E done none 0 4"],
        )

    def test_input_given_again(self) -> None:
        # A later input of an id replaces the earlier one, as the input of a case
        # replaces that of its file: the job holds one value per id, however
        # often the id comes, and more often than a job holds inputs.
        result = self.trace("job input\nimage ffff\n" + "input 42a3 1\n" * 100 + "run\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        # The register takes the jitter maximum, which the caller supplies.
        image = "image e8e80000e8e8e8010001a3420000\n"
        twice = self.trace(f"job input\n{image}input 42a3 1\ninput 42a3 2\nrun\n")
        once = self.trace(f"job input\n{image}input 42a3 2\nrun\n")
        self.assertEqual((twice.returncode, twice.stderr), (0, ""))
        self.assertEqual(twice.stdout, once.stdout)
        said = what_a_trace_says(traces(once.stdout)[0])
        self.assertEqual((said["end"], said["fault"], said["registers"]), ("done", "none", (2,)))

    def test_lines_that_are_refused(self) -> None:
        # The lines after it are still read; the job keeps its limits and its
        # inputs, and an image that cannot be read leaves it without one.
        refused, done = "E refused none 0 0", "E done none 0 2"
        for line, message, end in (
            ("image 0g00", "x: bad image", refused),
            ("image 040", "x: bad image", refused),
            ("input 42a3", "x: bad input", done),
            ("input 42a3 1 2", "x: bad input", done),
            ("input 42a3 10000", "x: bad input", done),
            ("input 142a3 1", "x: bad input", done),
            ("input 0x42a3 1", "x: bad input", done),
            ("input 42a3 -1", "x: bad input", done),
            ("steps", "x: bad steps", done),
            ("steps 1OO", "x: bad steps", done),
            ("steps -5", "x: bad steps", done),
            ("steps +5", "x: bad steps", done),
            ("steps 4294967296", "x: bad steps", done),
            ("restarts x", "x: bad restarts", done),
            ("restarts 1.5", "x: bad restarts", done),
            # An event that cannot be read gives the port no wait member.
            ("event", "x: bad event", done),
            ("event 5", "x: bad event", done),
            ("event button", "x: bad event", done),
            ("event 5 bogus", "x: bad event", done),
            ("event 5 Button", "x: bad event", done),
            ("event 5 caps-on", "x: bad event", done),
            ("event 5 button now", "x: bad event", done),
            ("event handler", "x: bad event", done),
            ("event 5 Handler", "x: bad event", done),
            ("event 5 handlers", "x: bad event", done),
            ("event 5 handler now", "x: bad event", done),
            ("event 5 handler+button", "x: bad event", done),
            ("event 5  button", "x: bad event", done),
            ("event 5 ", "x: bad event", done),
            ("event -5 button", "x: bad event", done),
            ("event +5 button", "x: bad event", done),
            ("event 0x5 button", "x: bad event", done),
            ("event 1.5 button", "x: bad event", done),
            (f"event {2**63} button", "x: bad event", done),
            # Ten times a number that fits, which wraps around to 4 in 64 bits.
            ("event 18446744073709551620 button", "x: bad event", done),
            # A draw that cannot be read gives the port no random member.
            ("draw", "x: bad draw", done),
            ("draw x", "x: bad draw", done),
            ("draw -1", "x: bad draw", done),
            ("draw +1", "x: bad draw", done),
            ("draw 1.5", "x: bad draw", done),
            ("draw 0x5", "x: bad draw", done),
            ("draw 1 2", "x: bad draw", done),
            ("draw  1", "x: bad draw", done),
            (f"draw {2**32}", "x: bad draw", done),
            ("stop", "unknown command: stop", done),
            # The message gives the line whole; run, events, lock_save, draws,
            # payload_file and mode_slot take no argument, and a line of a space is not
            # empty.
            ("stop now", "unknown command: stop now", done),
            ("run now", "unknown command: run now", done),
            ("events now", "unknown command: events now", done),
            ("lock_save now", "unknown command: lock_save now", done),
            ("lock_saves", "unknown command: lock_saves", done),
            ("draws now", "unknown command: draws now", done),
            ("bounds", "unknown command: bounds", done),
            ("payload_file now", "unknown command: payload_file now", done),
            ("payload_files", "unknown command: payload_files", done),
            ("mode_slot 1", "unknown command: mode_slot 1", done),
            ("mode_slots", "unknown command: mode_slots", done),
            (" run", "unknown command:  run", done),
            (" ", "unknown command:  ", done),
        ):
            with self.subTest(line=line):
                result = self.trace(f"job x\nimage ffff\n{line}\nrun\n")
                self.assertEqual((result.returncode, result.stderr), (1, f"{message}\n"))
                self.assertEqual(traces(result.stdout)[0][-2], end)
        # An empty line is passed over.
        result = self.trace("job x\n\nimage ffff\n\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(traces(result.stdout)[0][-2], done)

    def test_events_of_a_run(self) -> None:
        # A keystroke, a wait for the button, a keystroke; the button at 100.
        result = self.trace("job one\nimage 0400eaea0500\nevent 100 button\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [line for line in result.stdout.splitlines() if not line.startswith("V ")],
            [
                "# one",
                "B 0 1 2 3",
                "I 0 4",
                "S 4",
                "R 0 0000040000000000",
                "R 5 0000000000000000",
                "I 1 eaea",
                "P 5 button",
                "T 100 button 1",
                "I 2 5",
                "S 5",
                "R 100 0000050000000000",
                "R 105 0000000000000000",
                "G",
                "E done none 105 6",
                ".",
            ],
        )

    def test_handler_of_a_run(self) -> None:
        # The definition of a handler that types 05; the request comes after the end.
        result = self.trace("job one\nimage eaee00010500ebf40001\nevent 5 handler\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [line for line in result.stdout.splitlines() if not line.startswith("V ")],
            [
                "# one",
                "B 0 2 3 5",
                "I 0 eeea",
                "W 4281 1",
                "T 5 handler 1",
                "H 2 1",
                "I 2 5",
                "S 5",
                "R 5 0000050000000000",
                "R 10 0000000000000000",
                "I 3 f4eb",
                "H 3 0",
                "G",
                "E done none 10 5",
                ".",
            ],
        )
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual((said["handlers"], said["handler"]), ((True,), [(2, 1), (3, 0)]))

    def test_handler_dropped(self) -> None:
        # A request is an event of the job: it gives the port the member wait, and a wait
        # for the button drops it. A payload without a handler drops it as well.
        result = self.trace(
            "job wait\nimage eaee00010500ebf40001eaea\nevent 5 handler\nrun\n"
            "job none\nimage ffff\nevent 0 handler\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        wait, none = (what_a_trace_says(run) for run in traces(result.stdout))
        self.assertEqual((wait["end"], wait["time"], wait["handlers"]), ("blocked", 5, (False,)))
        self.assertEqual(wait["waits"], ((0, ("button",)),))
        self.assertEqual((none["end"], none["handlers"], none["handler"]), ("done", (False,), []))

    def test_blocked_end(self) -> None:
        # A wait for either change of Caps Lock, and events that do not end it: one before
        # the wait, one of another lock key. The job keeps its events from run to run.
        result = self.trace(
            "job b\nimage 03ea\nevents\nrun\nevent 0 caps_on\nevent 5 num_on\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        first, second = (
            [line for line in run if line[0] in "IPTE"] for run in traces(result.stdout)
        )
        self.assertEqual(first, ["I 0 ea03", "P 0 caps_on+caps_off", "E blocked none 0 1"])
        self.assertEqual(
            second,
            [
                "T 0 caps_on 0",
                "I 0 ea03",
                "P 0 caps_on+caps_off",
                "T 5 num_on 0",
                "E blocked none 5 2",
            ],
        )

    def test_events_after_the_end(self) -> None:
        # Two events at one time, and one later: each is delivered, the run ends at the last.
        result = self.trace(
            "job e\nimage ffff\nevent 5 button\nevent 5 caps_on\nevent 9 num_on\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        (run,) = traces(result.stdout)
        said = what_a_trace_says(run)
        self.assertEqual(
            said["delivered"], ((5, "button", False), (5, "caps_on", False), (9, "num_on", False))
        )
        self.assertEqual((said["end"], said["time"], said["steps"]), ("done", 9, 4))

    def test_events_of_a_job(self) -> None:
        # A job starts without the events and the wait member of the job before it.
        result = self.trace("job one\nimage eaea\nevents\nrun\njob two\nimage eaea\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [run[-2] for run in traces(result.stdout)],
            ["E blocked none 0 1", "E done unsupported 0 1"],
        )

    def test_lock_state_of_a_run(self) -> None:
        # The save, then a restore with Caps Lock on: one call of lock_save, then a
        # keystroke of Caps Lock, traced as a keystroke of the restore.
        result = self.trace("job one\nimage eaebebeb000000000000\nlock_save\ninput 4290 1\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [line for line in result.stdout.splitlines() if not line.startswith("V ")],
            [
                "# one",
                "B 0 1 5",
                "I 0 ebea",
                "K",
                "I 1 ebeb",
                "S 39",
                "R 0 0000390000000000",
                "R 5 0000000000000000",
                "G",
                "E done none 5 4",
                ".",
            ],
        )
        self.assertEqual(what_a_trace_says(traces(result.stdout)[0])["lock_saves"], 1)

    def test_lock_save_of_a_job(self) -> None:
        # A job starts without the lock_save member of the job before it.
        result = self.trace("job one\nimage eaeb\nlock_save\nrun\njob two\nimage eaeb\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [run[-2] for run in traces(result.stdout)],
            ["E done none 0 2", "E done unsupported 0 1"],
        )

    # A pool of two registers, and a random integer to each: two calls of random with the
    # bound 10, which the integer has until the payload writes its bounds.
    TWO_INTEGERS = "image e8e800000000e8e8e8010001a8420000e8010002a8420000\n"

    def test_draws_of_a_run(self) -> None:
        # Every run starts from the first draw of the job.
        result = self.trace(f"job one\n{self.TWO_INTEGERS}draw 7\ndraw 0\nrun\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        first, again = traces(result.stdout)
        self.assertEqual(
            [line for line in first if not line.startswith("V ")],
            [
                "# one",
                "B 4 8 12",
                "I 4 1e8",
                "N 10 7",
                "I 8 1e8",
                "N 10 0",
                "G 7 0",
                "E done none 0 3",
                ".",
            ],
        )
        self.assertEqual(again, first)
        said = what_a_trace_says(first)
        self.assertEqual((said["bounds"], said["draws"]), ((10, 10), (7, 0)))
        # Jitter on, then three keystrokes: each gap is drawn from 0 to 20, the last one also
        # when no press follows.
        result = self.trace(
            "job gaps\nimage e801a24268420000040005000600\ndraw 3\ndraw 20\ndraw 0\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual((said["bounds"], said["draws"]), ((21, 21, 21), (3, 20, 0)))
        self.assertEqual([time for time, _ in said["reports"]], [0, 5, 8, 13, 33, 38])

    def test_draws_that_go_wrong(self) -> None:
        # A call with no number left, and a call whose number is not below the bound: each
        # gives 0 and prints - for the number, and the run goes on.
        missing = "no number left for the bound 10"
        for draws, lines, message, registers in (
            ("draw 3\n", ["N 10 3", "N 10 -"], f"x: draw 1: {missing}", (3, 0)),
            ("draws\n", ["N 10 -", "N 10 -"], f"x: draw 0: {missing}", (0, 0)),
            # The number that is not below its bound is taken: the next call takes the next.
            (
                "draw 10\ndraw 4\n",
                ["N 10 -", "N 10 4"],
                "x: draw 0: 10, not below the bound 10",
                (0, 4),
            ),
        ):
            with self.subTest(draws=draws):
                result = self.trace(f"job x\n{self.TWO_INTEGERS}{draws}run\n")
                self.assertEqual(result.returncode, 1)
                self.assertEqual(result.stderr.splitlines()[0], message)
                (run,) = traces(result.stdout)
                self.assertEqual([line for line in run if line.startswith("N ")], lines)
                said = what_a_trace_says(run)
                self.assertEqual((said["end"], said["fault"]), ("done", "none"))
                self.assertEqual(said["registers"], registers)
        # Each call that goes wrong is reported.
        result = self.trace(f"job x\n{self.TWO_INTEGERS}draws\nrun\n")
        self.assertEqual(
            result.stderr,
            "x: draw 0: no number left for the bound 10\n"
            "x: draw 1: no number left for the bound 10\n",
        )

    def test_draws_of_a_job(self) -> None:
        # A job starts without the draws and the random member of the job before it.
        result = self.trace(
            f"job one\n{self.TWO_INTEGERS}draw 1\ndraw 2\nrun\njob two\n{self.TWO_INTEGERS}run\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [run[-2] for run in traces(result.stdout)],
            ["E done none 0 3", "E done unsupported 0 1"],
        )

    def test_payload_file_and_mode_slot_of_a_run(self) -> None:
        # A keystroke, then the four statements: each call with the time of its step.
        result = self.trace("job one\nimage 0400f8e9eae9f9e9ebe9\npayload_file\nmode_slot\nrun\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            [line for line in result.stdout.splitlines() if not line.startswith("V ")],
            [
                "# one",
                "B 0 1 2 3 4 5",
                "I 0 4",
                "S 4",
                "R 0 0000040000000000",
                "R 5 0000000000000000",
                "I 1 e9f8",
                "F 5 hide",
                "I 2 e9ea",
                "M 5 save",
                "I 3 e9f9",
                "F 5 restore",
                "I 4 e9eb",
                "M 5 restore",
                "G",
                "E done none 5 7",
                ".",
            ],
        )
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual(
            (said["payload_files"], said["mode_slots"]),
            (((5, "hide"), (5, "restore")), ((5, "save"), (5, "restore"))),
        )

    def test_payload_file_and_mode_slot_of_a_job(self) -> None:
        # A job starts without the members of the job before it, and one member does not
        # stand for the other.
        result = self.trace(
            "job both\nimage f8e9eae9\npayload_file\nmode_slot\nrun\n"
            "job none\nimage f8e9eae9\nrun\n"
            "job file\nimage f8e9eae9\npayload_file\nrun\n"
            "job slot\nimage eae9f8e9\nmode_slot\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        runs = traces(result.stdout)
        self.assertEqual(
            [run[-2] for run in runs],
            [
                "E done none 0 3",
                "E done unsupported 0 1",
                "E done unsupported 0 2",
                "E done unsupported 0 2",
            ],
        )
        self.assertEqual(
            [[line for line in run if line[0] in "FM"] for run in runs],
            [["F 0 hide", "M 0 save"], [], ["F 0 hide"], ["M 0 save"]],
        )

    def test_most_draws(self) -> None:
        # A job holds 64 draws: the next one is refused.
        result = self.trace(f"job x\n{self.TWO_INTEGERS}" + "draw 1\n" * 65 + "run\n")
        self.assertEqual((result.returncode, result.stderr), (1, "x: bad draw\n"))
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual((said["draws"], said["registers"]), ((1, 1), (1, 1)))

    def test_events_out_of_order(self) -> None:
        # An event before the event before it is refused, one at the same time is not.
        result = self.trace(
            "job x\nimage ffff\nevent 5 button\nevent 4 button\nevent 5 caps_on\nrun\n"
        )
        self.assertEqual((result.returncode, result.stderr), (1, "x: bad event\n"))
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual(said["delivered"], ((5, "button", False), (5, "caps_on", False)))

    def test_most_events(self) -> None:
        # A job holds 64 events: the next one is refused.
        result = self.trace("job x\nimage eaea\n" + "event 1 button\n" * 65 + "run\n")
        self.assertEqual((result.returncode, result.stderr), (1, "x: bad event\n"))
        said = what_a_trace_says(traces(result.stdout)[0])
        self.assertEqual(said["delivered"], ((1, "button", True),) + ((1, "button", False),) * 63)
        self.assertEqual((said["end"], said["fault"], said["time"]), ("done", "none", 1))

    def test_lines_leave_at_once(self) -> None:
        # Each line leaves the program when it is printed, also into a pipe: the
        # trace of a job can be read while the program waits for the next job,
        # and is not lost when the program is stopped.
        read, write = os.pipe()
        self.addCleanup(os.close, read)
        self.addCleanup(os.close, write)
        os.write(write, b"job one\nimage ffff\nrun\n")
        output = b""
        with subprocess.Popen(
            [str(self.program), "trace"], stdin=read, stdout=subprocess.PIPE
        ) as program:
            # The program waits for the next job: take what it printed, for up to
            # 20 seconds, then stop it.
            for _ in range(100):
                try:
                    output = program.communicate(timeout=0.2)[0]
                except subprocess.TimeoutExpired as waiting:
                    output = waiting.stdout or b""
                if output.endswith(b"\n.\n"):
                    break
            program.kill()
        self.assertEqual([run[-2] for run in traces(output.decode())], ["E done none 0 2"])

    def test_vectors(self) -> None:
        cases = vm_vectors.load(sorted(VECTORS.glob("*.json")))
        self.assertTrue(cases)
        # Each case runs twice as it is, then once with a limit of one step.
        jobs = []
        for case in cases:
            jobs += [f"job {case.name}", f"image {case.image.hex()}"]
            jobs += [f"input {key:x} {value:x}" for key, value in case.inputs]
            if case.events is not None:
                jobs += ["events", *(f"event {time} {name}" for time, name in case.events)]
            if case.lock_save:
                jobs.append("lock_save")
            if case.draws is not None:
                jobs += ["draws", *(f"draw {number}" for number in case.draws)]
            if case.payload_file:
                jobs.append("payload_file")
            if case.mode_slot:
                jobs.append("mode_slot")
            jobs += [f"steps {case.steps}", f"restarts {case.restarts}", "run", "run"]
            jobs += ["steps 1", "run"]
        result = self.trace("\n".join(jobs) + "\n")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        runs = traces(result.stdout)
        self.assertEqual(len(runs), 3 * len(cases))
        for index, case in enumerate(cases):
            first, again, short = runs[3 * index : 3 * index + 3]
            with self.subTest(name=case.name):
                self.assertEqual(first[0], f"# {case.name}")
                # Every run starts from the image as the job read it.
                self.assertEqual(again, first)
                said = what_a_trace_says(first)
                self.assertEqual((said["end"], said["fault"]), (case.end, case.fault))
                for member in (
                    "time",
                    "delay_ms",
                    "strokes",
                    "reports",
                    "registers",
                    "boundaries",
                    "writes",
                    "leds",
                    "exfil",
                    "attackmodes",
                    "waits",
                    "handlers",
                    "lock_saves",
                    "bounds",
                    "payload_files",
                    "mode_slots",
                ):
                    if getattr(case, member) is not None:
                        self.assertEqual(said[member], getattr(case, member), member)
                for key, value in case.reserved or ():
                    self.assertEqual(said["reserved"][key], value, f"reserved {key:x}")
                # A run that ends with its payload or blocked has delivered every
                # event, each at its time.
                if said["end"] in ("done", "blocked"):
                    self.assertEqual(
                        [(time, name) for time, name, _ in said["delivered"]],
                        list(case.events or ()),
                    )
                # An instruction is traced with its unit and its word, and starts at
                # a boundary, the first one at the first.
                for unit, word in said["instructions"]:
                    self.assertLess(unit, len(case.image) // 2)
                    self.assertEqual(
                        word, int.from_bytes(case.image[2 * unit : 2 * unit + 2], "little")
                    )
                    if case.boundaries is not None:
                        self.assertIn(unit, case.boundaries)
                if case.boundaries is not None and said["instructions"]:
                    self.assertEqual(said["instructions"][0][0], case.boundaries[0])
                # A run that the step limit stops before its end is still running.
                if said["steps"] > 1:
                    self.assertEqual(what_a_trace_says(short)["end"], "running")


if __name__ == "__main__":
    unittest.main()
