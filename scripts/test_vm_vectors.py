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
                )
            ],
        )

    def test_every_end_and_fault(self) -> None:
        for end in vm_vectors.ENDS:
            for fault in vm_vectors.FAULTS:
                # A machine that refused its image has no fault.
                if end == "refused" and fault != "none":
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
            # A member of the case that is put among the expectations.
            (expecting(ruling="R1"), "expect: unknown member 'ruling'"),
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
        for member in ("reports", "writes", "leds", "attackmodes"):
            for value in ("1", 1):
                with self.subTest(member=member, value=value):
                    self.assertEqual(
                        self.refused(vector_file(expecting(**{member: value}))),
                        f"file.json: group/case: {member}: not a list",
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
            ".checks = VM_CHECK_TIME | VM_CHECK_DELAY | VM_CHECK_STROKES | VM_CHECK_REPORTS | "
            "VM_CHECK_REGISTERS | VM_CHECK_BOUNDARIES | VM_CHECK_RESERVED | VM_CHECK_WRITES | "
            "VM_CHECK_LEDS | VM_CHECK_EXFIL | VM_CHECK_ATTACKMODES,",
        ):
            with self.subTest(member=member):
                self.assertIn(f"\t\t{member}\n", source)
        self.assertIn("const size_t vm_check_case_count = 2U;", source)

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


if __name__ == "__main__":
    unittest.main()
