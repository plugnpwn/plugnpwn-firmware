# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Turn the test vectors of the PnP Script virtual machine into C tables, and run them.

A vector is an image with what the machine must do with it. The vectors are
in JSON files under ``tests/vectors/vm``, many to a file; the test suite and
the host program compare the machine with them through the tables that this
script writes (``tests/lib/vm/src/vm_check.h`` declares the tables).

A vector file::

    {
      "about": "<what the cases of this file are>",
      "inputs": {"<id>": "<value>"},
      "cases": [
        {
          "name": "<group>/<name>",
          "what": "<the rule that the case shows>",
          "image": "<the image in hexadecimal digits>",
          "expect": {"end": "done none"}
        }
      ]
    }

Numbers that an image can hold (the words of keystrokes, register values,
exfiltrated values, ids and values of reserved variables) are strings of
hexadecimal digits. Times, counts, unit indices, LED commands, draws and
bounds are JSON numbers written as integers, without a fraction or an
exponent; the time of a report, of an event, of a wait and of a call of
``payload_file`` or ``mode_slot`` is decimal digits inside its string. White
space in an image is ignored. An object that gives a member twice is refused.

Members of a case, all but ``name``, ``image`` and ``expect`` optional:

``name``
    Unique among all files, at most 100 characters: lower-case letters,
    digits and ``_ . / -``, the first of them a letter or a digit.
``what``, ``source``, ``compilers``, ``ruling``
    For the reader: the rule that the case shows, the PnP Script source of
    the image, the list of the compilers that produce the image from it, and
    the number of the rule of ``lib/vm/README.md`` that the expectation rests
    on, such as ``R12``. The tables do not carry them.
``image``
    The bytes of the image.
``inputs``
    Reserved variables that the caller of the machine supplies, as
    ``{"<id>": "<value>"}``: the machine takes the value at every read of
    the variable. The ``inputs`` of the file apply to each of its cases;
    those of a case come on top. A case has at most 65535 of them.
``steps``
    The most steps to run; 200000 when absent.
``restarts``
    How many restarts of the payload to follow; 0 when absent.
``events``
    The events that the caller delivers, in order, each ``"<time> <name>"``:
    the time in milliseconds in decimal digits, never before the time of the
    event before it, and one of the names ``button``, ``storage_active``,
    ``storage_idle``, ``caps_on``, ``caps_off``, ``num_on``, ``num_off``,
    ``scroll_on`` and ``scroll_off``, or ``handler``: there the caller asks
    for the button handler instead of delivering an event. A case with this
    member, even with an empty list, gives the machine a port with the member
    ``wait``; without it the port has none, and a wait for an event ends the
    payload as unsupported.
``lock_save``
    ``true`` or ``false``. ``true`` gives the machine a port with the member
    ``lock_save``, which counts its calls; with ``false``, as without the
    member, the port has none, and the save and the restore of the lock
    state end the payload as unsupported.
``draws``
    The numbers that the port's member ``random`` gives, in order: each
    call takes the next one. A case with this member, even with an empty
    list, gives the machine a port with the member ``random``; without it
    the port has none, and a random value that ``inputs`` do not supply ends
    the payload as unsupported. A number that is not below the bound that
    the call asks for, and a call after the last number, fail the case.
``payload_file``, ``mode_slot``
    ``true`` or ``false``. ``true`` gives the machine a port with that
    member; with ``false``, as without the member, the port has none, and
    the statements that the member serves end the payload as unsupported:
    the hide and the restore of the payload's file for ``payload_file``, the
    save and the restore of the attack mode for ``mode_slot``.

The clock of a run starts at 0. Before each step every event whose time is
not after the clock is delivered, in order, and a request for the handler is
made in its place among them. After the step, a wait for a time takes the
clock to its end, or to the time of the next event when that comes first. A
wait for an event, and the end of the payload, take the clock to the time of
the next event; with no event left they end the run, as ``blocked`` and as
``done``. The step limit ends a run as ``running``.

Members of ``expect``, all but ``end`` optional; a member that is absent is
not compared:

``end``
    How the run ends and the fault of the machine, ``"<end> <fault>"``. The
    end is ``done``, ``running`` (the step limit was reached), ``restart``
    (one restart more than the case follows), ``refused`` (the machine did
    not accept the image) or ``blocked`` (the machine waits for an event,
    and no event is left). The fault is ``none``, ``truncated``, ``pool``,
    ``block``, ``target``, ``stack`` or ``unsupported``. A blocked machine
    has no fault: its end is ``blocked none``. A machine that refused its
    image has no fault either, and no registers, boundaries or reserved
    variables to compare: its end is ``refused none``, and beside it these
    three members are refused.
``time``
    The clock when the run ends, in milliseconds from the start.
``delay_ms``
    The sum of the delays.
``strokes``
    The keystrokes in order: the usage, with the modifiers in the high byte.
``reports``
    The keyboard reports in order, each ``"<time> <sixteen digits>"``: the
    time in milliseconds in decimal digits, then the eight bytes of the
    report in hexadecimal.
``registers``
    The registers at the end, the first one first: as many as the pool of
    the image holds.
``boundaries``
    The unit of every instruction from the first one on, in file order, and
    the number of units when the image frames to its end. The list has at
    least the unit of the first instruction. The run must then start every
    instruction at one of these units, the first one at the first, so a case
    whose run jumps into an operand or into the pool leaves this member out.
``reserved``
    Values of reserved variables at the end, as ``{"<id>": "<value>"}``,
    each compared as stated, also when it is the value that the variable had
    at the start. Every variable that is not listed must end with its value
    at the start. An id that is no reserved variable fails the case.
``writes``
    The writes of reserved variables in order, each ``"<id> <value>"``.
``leds``
    The LED commands in order: 0 off, 1 green, 2 red.
``exfil``
    The exfiltrated values in order.
``attackmodes``
    The attack mode statements in order, each as the text that
    ``tests/lib/vm/src/vm_check.c`` gives it, of at most 559 characters.
``waits``
    The calls of the port's member ``wait`` in order, each
    ``"<time> <names>"``: the time in milliseconds in decimal digits, then
    the names of the events that end the wait, joined by ``+``: each name
    once, in the order in which ``events`` above names them, ``button``
    first.
``handlers``
    What the requests for the button handler return, in order: ``true``
    when the machine takes the request, ``false`` when it drops it.
``lock_saves``
    The number of calls of the port's member ``lock_save``.
``bounds``
    The bounds that the calls of the port's member ``random`` ask for, in
    order, each from 1 to 65536.
``payload_files``
    The calls of the port's member ``payload_file`` in order, each
    ``"<time> <word>"``: the time in milliseconds in decimal digits, then
    ``hide`` or ``restore``.
``mode_slots``
    The calls of the port's member ``mode_slot`` in order, each
    ``"<time> <word>"``: the time as above, then ``save`` or ``restore``.

Usage::

    python3 scripts/vm_vectors.py generate --output <file.c> <vectors.json>...
    python3 scripts/vm_vectors.py run [--cc <compiler>] [--sanitize]
                                      [--build-dir <directory>]
                                      [--timeout <seconds>] [<vectors.json>...]

``generate`` writes the tables. ``run`` builds the machine, the comparison and
the tables with the C compiler of the host, without Zephyr, and runs every
case: the program is ``tests/host/vm``. Without a vector file it takes all of
``tests/vectors/vm``. The compiler is the one that ``--cc`` names, else the
one in the environment variable ``CC``, else ``cc``; it may come with
arguments, as in ``ccache gcc``. ``--sanitize`` adds the address and
undefined-behaviour sanitisers. The program stays in the build directory when
``--build-dir`` names one. A program that has not ended after the seconds of
``--timeout``, a whole number from 1 to 86400 and 300 unless given, is
stopped.

The exit status is 0 when the tables were written or every case passed; 1
when the program could not be built or started, did not end in time, was
stopped by a signal or failed a case; and 2 on a usage error, on a vector
file that cannot be read or is not well formed, on tables that cannot be
written to ``--output`` and when there is no case to run. The message about
a vector file names the file and, when the fault lies in a case, the case.
"""

import argparse
import dataclasses
import itertools
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
from collections.abc import Iterable, Mapping, Sequence
from pathlib import Path
from typing import Any

PROG = "vm_vectors.py"

# The top of the repository, and what the host program is built from.
ROOT = Path(__file__).resolve().parent.parent
VECTORS = ROOT / "tests" / "vectors" / "vm"
HOST_SOURCES = ("lib/vm/*.c", "tests/lib/vm/src/vm_check.c", "tests/host/vm/*.c")
HOST_INCLUDES = ("include", "tests/lib/vm/src")
HOST_FLAGS = (
    "-std=c11",
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Wshadow",
    "-Wconversion",
    "-Wno-sign-conversion",
    "-Werror",
    # No common symbols: the address sanitiser does not guard one.
    "-fno-common",
    "-O1",
    "-g",
)
SANITIZE_FLAGS = ("-fsanitize=address,undefined", "-fno-sanitize-recover=undefined")
# The most seconds that the host program may take, and the most that --timeout
# takes: a day.
DEFAULT_TIMEOUT = 300
TIMEOUT_MAX = 86400

DEFAULT_STEPS = 200000
REPORT_SIZE = 8
WORD_MAX = 0xFFFF
# The last time that the machine can be told, in milliseconds.
TIME_MAX = 2**63 - 1
# The most characters of a case's name.
NAME_MAX = 100
# The most inputs of a case: the tables count them in 16 bits.
INPUT_MAX = 0xFFFF
# The most characters of an attack mode statement: the comparison builds the
# text of a statement in 560 bytes.
STATEMENT_MAX = 559
# The largest number that the port's random can give, and the bounds that the
# machine can ask of it.
DRAW_MAX = 0xFFFFFFFF
BOUND_MIN = 1
BOUND_MAX = 0x10000

# How a run ends and the faults, by the words of a vector and the names in C.
ENDS = {
    "done": "VM_CHECK_DONE",
    "running": "VM_CHECK_RUNNING",
    "restart": "VM_CHECK_RESTART",
    "refused": "VM_CHECK_REFUSED",
    "blocked": "VM_CHECK_BLOCKED",
}
FAULTS = {
    "none": "PNP_VM_FAULT_NONE",
    "truncated": "PNP_VM_FAULT_TRUNCATED",
    "pool": "PNP_VM_FAULT_POOL",
    "block": "PNP_VM_FAULT_BLOCK",
    "target": "PNP_VM_FAULT_TARGET",
    "stack": "PNP_VM_FAULT_STACK",
    "unsupported": "PNP_VM_FAULT_UNSUPPORTED",
}
# The events, by the names of a vector and in C, in the order of their bits in a wait.
EVENTS = {
    "button": "PNP_VM_EVENT_BUTTON",
    "storage_active": "PNP_VM_EVENT_STORAGE_ACTIVE",
    "storage_idle": "PNP_VM_EVENT_STORAGE_IDLE",
    "caps_on": "PNP_VM_EVENT_CAPS_ON",
    "caps_off": "PNP_VM_EVENT_CAPS_OFF",
    "num_on": "PNP_VM_EVENT_NUM_ON",
    "num_off": "PNP_VM_EVENT_NUM_OFF",
    "scroll_on": "PNP_VM_EVENT_SCROLL_ON",
    "scroll_off": "PNP_VM_EVENT_SCROLL_OFF",
}
# The name among the events that asks for the button handler, and its value in the tables.
HANDLER = "handler"
HANDLER_C = "VM_CHECK_HANDLER"
# What the calls of the port's members payload_file and mode_slot ask for, by the words of a
# vector and in C.
PAYLOAD_FILE = {"hide": "PNP_VM_PAYLOAD_FILE_HIDE", "restore": "PNP_VM_PAYLOAD_FILE_RESTORE"}
MODE_SLOT = {"save": "PNP_VM_MODE_SLOT_SAVE", "restore": "PNP_VM_MODE_SLOT_RESTORE"}

FILE_MEMBERS = frozenset({"about", "inputs", "cases"})
CASE_MEMBERS = frozenset(
    {
        "name",
        "what",
        "source",
        "compilers",
        "ruling",
        "image",
        "inputs",
        "steps",
        "restarts",
        "events",
        "lock_save",
        "draws",
        "payload_file",
        "mode_slot",
        "expect",
    }
)
EXPECT_MEMBERS = frozenset(
    {
        "end",
        "time",
        "delay_ms",
        "strokes",
        "reports",
        "registers",
        "boundaries",
        "reserved",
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
    }
)

_NAME = re.compile(r"[a-z0-9][a-z0-9_./-]*")
_RULING = re.compile(r"R[1-9][0-9]*")
_HEX = re.compile(r"[0-9a-fA-F]+")
# The text of an attack mode statement goes into a C string as it is.
_STATEMENT = re.compile(r"[0-9a-z=, ]*")


class VectorError(Exception):
    """A fault in what the script was given, which stops it with exit status 2."""


class _Object(dict[str, Any]):
    """A JSON object, with the first member that its text gives twice."""

    repeated: str | None = None


def _object(pairs: Iterable[tuple[str, Any]]) -> _Object:
    members = _Object()
    for key, value in pairs:
        if key in members and members.repeated is None:
            members.repeated = key
        members[key] = value
    return members


def _once(members: Mapping[str, Any], what: str) -> None:
    """Refuse an object whose text gives a member twice."""
    repeated = getattr(members, "repeated", None)
    if repeated is not None:
        raise VectorError(f"{what}: the member {repeated!r} is given twice")


@dataclasses.dataclass(frozen=True)
class Case:
    """One case, with its numbers as numbers. ``None`` is an absent member."""

    name: str
    image: bytes
    inputs: tuple[tuple[int, int], ...]
    steps: int
    restarts: int
    end: str
    fault: str
    # The events and the requests for the handler as times and names; None gives the
    # machine a port without wait.
    events: tuple[tuple[int, str], ...] | None = None
    # The port has the member lock_save.
    lock_save: bool = False
    # The numbers that the port's member random gives; None gives the machine a port without
    # random.
    draws: tuple[int, ...] | None = None
    # The port has the member payload_file, and the member mode_slot.
    payload_file: bool = False
    mode_slot: bool = False
    time: int | None = None
    delay_ms: int | None = None
    strokes: tuple[int, ...] | None = None
    reports: tuple[tuple[int, bytes], ...] | None = None
    registers: tuple[int, ...] | None = None
    boundaries: tuple[int, ...] | None = None
    reserved: tuple[tuple[int, int], ...] | None = None
    writes: tuple[tuple[int, int], ...] | None = None
    leds: tuple[int, ...] | None = None
    exfil: tuple[int, ...] | None = None
    attackmodes: tuple[str, ...] | None = None
    waits: tuple[tuple[int, tuple[str, ...]], ...] | None = None
    handlers: tuple[bool, ...] | None = None
    lock_saves: int | None = None
    bounds: tuple[int, ...] | None = None
    # The calls of payload_file and of mode_slot, as times and the words of a vector.
    payload_files: tuple[tuple[int, str], ...] | None = None
    mode_slots: tuple[tuple[int, str], ...] | None = None


def _word(text: Any, what: str) -> int:
    """The value of a string of hexadecimal digits that fits 16 bits."""
    if not isinstance(text, str) or _HEX.fullmatch(text) is None:
        raise VectorError(f"{what}: {text!r} is not a string of hexadecimal digits")
    value = int(text, 16)
    if value > WORD_MAX:
        raise VectorError(f"{what}: {text!r} does not fit 16 bits")
    return value


def _count(value: Any, what: str, maximum: int, minimum: int = 0) -> int:
    """A JSON number written as an integer, from a minimum, 0 unless given, to a maximum."""
    if isinstance(value, float):
        # JSON can write 5 as 5.0 or 5e0 as well; only 5 is taken.
        raise VectorError(f"{what}: {value!r} is not written as an integer")
    if not isinstance(value, int) or isinstance(value, bool) or not minimum <= value <= maximum:
        raise VectorError(f"{what}: {value!r} is not a whole number from {minimum} to {maximum}")
    return value


def _list(value: Any, what: str) -> list[Any]:
    if not isinstance(value, list):
        raise VectorError(f"{what}: not a list")
    return value


def _words(value: Any, what: str) -> tuple[int, ...]:
    return tuple(_word(item, what) for item in _list(value, what))


def _pairs(value: Any, what: str) -> tuple[tuple[int, int], ...]:
    """Reserved variables with a value, from ``{"<id>": "<value>"}``."""
    if not isinstance(value, dict):
        raise VectorError(f"{what}: not an object")
    _once(value, what)
    pairs: dict[int, int] = {}
    for key, item in value.items():
        variable = _word(key, what)
        if variable in pairs:
            raise VectorError(f"{what}: the id {variable:x} is given twice")
        pairs[variable] = _word(item, what)
    return tuple(pairs.items())


def _image(text: Any) -> bytes:
    if not isinstance(text, str):
        raise VectorError("image: not a string")
    digits = "".join(text.split())
    if digits and _HEX.fullmatch(digits) is None:
        raise VectorError("image: not hexadecimal digits")
    if len(digits) % 2 != 0:
        raise VectorError("image: half a byte")
    return bytes.fromhex(digits)


def _end(text: Any) -> tuple[str, str]:
    words = text.split() if isinstance(text, str) else []
    if len(words) != 2 or words[0] not in ENDS or words[1] not in FAULTS:
        raise VectorError(f"end: {text!r} is not '<end> <fault>'")
    return words[0], words[1]


def _digits(word: str) -> bool:
    """Whether a word is decimal digits, of the ten that ASCII has."""
    return word.isascii() and word.isdigit()


def _time(digits: str, what: str) -> int:
    """A time in milliseconds from decimal digits, up to the last time."""
    # int() refuses more than 4,300 digits; the last time has 19.
    digits = digits.lstrip("0") or "0"
    if len(digits) > len(str(TIME_MAX)):
        raise VectorError(f"{what}: a time of {len(digits)} digits is too large")
    return _count(int(digits), what, TIME_MAX)


def _report(text: Any) -> tuple[int, bytes]:
    words = text.split() if isinstance(text, str) else []
    if (
        len(words) != 2
        or not _digits(words[0])
        or len(words[1]) != 2 * REPORT_SIZE
        or _HEX.fullmatch(words[1]) is None
    ):
        raise VectorError(f"reports: {text!r} is not '<time> <sixteen digits>'")
    return _time(words[0], "reports"), bytes.fromhex(words[1])


def _event(text: Any) -> tuple[int, str]:
    words = text.split() if isinstance(text, str) else []
    if len(words) != 2 or not _digits(words[0]):
        raise VectorError(f"events: {text!r} is not '<time> <name>'")
    if words[1] not in EVENTS and words[1] != HANDLER:
        raise VectorError(f"events: {words[1]!r} is not the name of an event")
    return _time(words[0], "events"), words[1]


def _events(value: Any) -> tuple[tuple[int, str], ...]:
    entries = _list(value, "events")
    events = tuple(_event(entry) for entry in entries)
    for index, (earlier, later) in enumerate(itertools.pairwise(events)):
        if later[0] < earlier[0]:
            raise VectorError(f"events: {entries[index + 1]!r} comes before the event before it")
    return events


def _wait(text: Any) -> tuple[int, tuple[str, ...]]:
    words = text.split() if isinstance(text, str) else []
    if len(words) != 2 or not _digits(words[0]):
        raise VectorError(f"waits: {text!r} is not '<time> <names>'")
    names = tuple(words[1].split("+"))
    for name in names:
        if name not in EVENTS:
            raise VectorError(f"waits: {name!r} is not the name of an event")
    order = list(EVENTS)
    if any(
        order.index(later) <= order.index(earlier) for earlier, later in itertools.pairwise(names)
    ):
        raise VectorError(f"waits: {text!r} does not name its events once each, in their order")
    return _time(words[0], "waits"), names


def _boolean(value: Any, what: str) -> bool:
    """A JSON boolean, and nothing that stands for one."""
    if not isinstance(value, bool):
        raise VectorError(f"{what}: {value!r} is not true or false")
    return value


def _handlers(value: Any) -> tuple[bool, ...]:
    return tuple(_boolean(answer, "handlers") for answer in _list(value, "handlers"))


def _draws(value: Any) -> tuple[int, ...]:
    return tuple(_count(number, "draws", DRAW_MAX) for number in _list(value, "draws"))


def _bounds(value: Any) -> tuple[int, ...]:
    return tuple(_count(bound, "bounds", BOUND_MAX, BOUND_MIN) for bound in _list(value, "bounds"))


def _call(text: Any, member: str, words: Mapping[str, str]) -> tuple[int, str]:
    """A call of payload_file or mode_slot, ``"<time> <word>"``, with one of the member's words."""
    parts = text.split() if isinstance(text, str) else []
    if len(parts) != 2 or not _digits(parts[0]):
        raise VectorError(f"{member}: {text!r} is not '<time> <word>'")
    if parts[1] not in words:
        choices = " or ".join(repr(word) for word in words)
        raise VectorError(f"{member}: {parts[1]!r} is not {choices}")
    return _time(parts[0], member), parts[1]


def _calls(value: Any, member: str, words: Mapping[str, str]) -> tuple[tuple[int, str], ...]:
    return tuple(_call(item, member, words) for item in _list(value, member))


def _write(text: Any) -> tuple[int, int]:
    words = text.split() if isinstance(text, str) else []
    if len(words) != 2:
        raise VectorError(f"writes: {text!r} is not '<id> <value>'")
    return _word(words[0], "writes"), _word(words[1], "writes")


def _boundaries(value: Any) -> tuple[int, ...]:
    units = tuple(_count(item, "boundaries", WORD_MAX) for item in _list(value, "boundaries"))
    if not units:
        raise VectorError("boundaries: no boundary")
    if any(later <= earlier for earlier, later in itertools.pairwise(units)):
        raise VectorError("boundaries: not in rising order")
    return units


def _statements(value: Any) -> tuple[str, ...]:
    statements = _list(value, "attackmodes")
    for statement in statements:
        if not isinstance(statement, str) or _STATEMENT.fullmatch(statement) is None:
            raise VectorError(f"attackmodes: {statement!r} is not the text of a statement")
        if len(statement) > STATEMENT_MAX:
            length = len(statement)
            raise VectorError(
                f"attackmodes: a statement of {length} characters, more than {STATEMENT_MAX}"
            )
    return tuple(statements)


def _unknown(members: Mapping[str, Any], known: frozenset[str], what: str) -> None:
    _once(members, what)
    extra = sorted(set(members) - known)
    if extra:
        raise VectorError(f"{what}: unknown member {extra[0]!r}")


def _for_the_reader(document: Mapping[str, Any]) -> None:
    """Check the members of a case that the tables do not carry."""
    for member in ("what", "source", "ruling"):
        if member in document and not isinstance(document[member], str):
            raise VectorError(f"{member}: not a string")
    ruling = document.get("ruling")
    if ruling is not None and _RULING.fullmatch(ruling) is None:
        raise VectorError(f"ruling: {ruling!r} is not the number of a rule")
    compilers = document.get("compilers", [])
    if not isinstance(compilers, list) or not all(isinstance(item, str) for item in compilers):
        raise VectorError("compilers: not a list of strings")


def parse_case(document: Any, file_inputs: Mapping[int, int]) -> Case:
    """Check one case of a vector file and return it with its numbers as numbers."""
    if not isinstance(document, dict):
        raise VectorError("not an object")
    _unknown(document, CASE_MEMBERS, "case")
    for member in ("name", "image", "expect"):
        if member not in document:
            raise VectorError(f"no member {member!r}")
    name = document["name"]
    if not isinstance(name, str) or _NAME.fullmatch(name) is None:
        raise VectorError(f"name: {name!r} is not a name")
    if len(name) > NAME_MAX:
        raise VectorError(f"name: {len(name)} characters, more than {NAME_MAX}")
    _for_the_reader(document)
    expect = document["expect"]
    if not isinstance(expect, dict):
        raise VectorError("expect: not an object")
    _unknown(expect, EXPECT_MEMBERS, "expect")
    if "end" not in expect:
        raise VectorError("expect: no member 'end'")
    end, fault = _end(expect["end"])
    if end == "refused":
        if fault != "none":
            raise VectorError(
                f"end: {expect['end']!r}: a machine that refused its image has no fault"
            )
        for member in ("registers", "boundaries", "reserved"):
            if member in expect:
                raise VectorError(f"expect: {member!r} beside the end 'refused'")
    if end == "blocked" and fault != "none":
        raise VectorError(f"end: {expect['end']!r}: a blocked machine has no fault")
    inputs = dict(file_inputs)
    inputs.update(_pairs(document.get("inputs", {}), "inputs"))
    if len(inputs) > INPUT_MAX:
        raise VectorError(f"inputs: {len(inputs)} ids, more than {INPUT_MAX}")

    def optional(member: str, convert: Any) -> Any:
        return convert(expect[member]) if member in expect else None

    return Case(
        name=name,
        image=_image(document["image"]),
        inputs=tuple(inputs.items()),
        steps=_count(document.get("steps", DEFAULT_STEPS), "steps", 0xFFFFFFFF),
        restarts=_count(document.get("restarts", 0), "restarts", 0xFFFFFFFF),
        end=end,
        fault=fault,
        events=_events(document["events"]) if "events" in document else None,
        lock_save=_boolean(document.get("lock_save", False), "lock_save"),
        draws=_draws(document["draws"]) if "draws" in document else None,
        payload_file=_boolean(document.get("payload_file", False), "payload_file"),
        mode_slot=_boolean(document.get("mode_slot", False), "mode_slot"),
        time=optional("time", lambda value: _count(value, "time", TIME_MAX)),
        delay_ms=optional("delay_ms", lambda value: _count(value, "delay_ms", 2**64 - 1)),
        strokes=optional("strokes", lambda value: _words(value, "strokes")),
        reports=optional(
            "reports", lambda value: tuple(_report(item) for item in _list(value, "reports"))
        ),
        registers=optional("registers", lambda value: _words(value, "registers")),
        boundaries=optional("boundaries", _boundaries),
        reserved=optional("reserved", lambda value: _pairs(value, "reserved")),
        writes=optional(
            "writes", lambda value: tuple(_write(item) for item in _list(value, "writes"))
        ),
        leds=optional(
            "leds",
            lambda value: tuple(_count(item, "leds", 2) for item in _list(value, "leds")),
        ),
        exfil=optional("exfil", lambda value: _words(value, "exfil")),
        attackmodes=optional("attackmodes", _statements),
        waits=optional("waits", lambda value: tuple(_wait(item) for item in _list(value, "waits"))),
        handlers=optional("handlers", _handlers),
        lock_saves=optional("lock_saves", lambda value: _count(value, "lock_saves", 0xFFFFFFFF)),
        bounds=optional("bounds", _bounds),
        payload_files=optional(
            "payload_files", lambda value: _calls(value, "payload_files", PAYLOAD_FILE)
        ),
        mode_slots=optional("mode_slots", lambda value: _calls(value, "mode_slots", MODE_SLOT)),
    )


def parse_file(text: str, origin: str) -> list[Case]:
    """Check a vector file and return its cases. ``origin`` names it in an error."""
    try:
        document = json.loads(text, object_pairs_hook=_object)
    except (ValueError, RecursionError) as error:
        # Beside the errors of the syntax, a number of more digits than int()
        # reads, and nesting deeper than the parser goes.
        raise VectorError(f"{origin}: not JSON: {error}") from error
    if not isinstance(document, dict):
        raise VectorError(f"{origin}: not an object")
    try:
        _unknown(document, FILE_MEMBERS, "file")
        if not isinstance(document.get("about", ""), str):
            raise VectorError("about: not a string")
        file_inputs = dict(_pairs(document.get("inputs", {}), "inputs"))
        if "cases" not in document:
            raise VectorError("no member 'cases'")
        documents = _list(document["cases"], "cases")
    except VectorError as error:
        raise VectorError(f"{origin}: {error}") from error
    cases = []
    for index, case in enumerate(documents):
        label = case.get("name") if isinstance(case, dict) else None
        label = label if isinstance(label, str) else f"case {index}"
        try:
            cases.append(parse_case(case, file_inputs))
        except VectorError as error:
            raise VectorError(f"{origin}: {label}: {error}") from error
    return cases


def load(paths: Iterable[Path]) -> list[Case]:
    """Read vector files, in the order given, and check that every name is used once."""
    cases: list[Case] = []
    seen: dict[str, Path] = {}
    for path in paths:
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as error:
            raise VectorError(f"{path}: {error}") from error
        for case in parse_file(text, str(path)):
            if case.name in seen:
                raise VectorError(f"{path}: {case.name}: the name is also in {seen[case.name]}")
            seen[case.name] = path
            cases.append(case)
    return cases


def _array(kind: str, name: str, items: Sequence[str], per_line: int) -> list[str]:
    """The lines of one constant array."""
    lines = [f"static const {kind} {name}[] = {{"]
    for start in range(0, len(items), per_line):
        lines.append("\t" + ", ".join(items[start : start + per_line]) + ",")
    lines.append("};")
    return lines


def _hex_bytes(data: bytes) -> list[str]:
    return [f"0x{byte:02x}" for byte in data]


def _hex_words(words: Iterable[int]) -> list[str]:
    return [f"0x{word:04x}" for word in words]


def _pair_items(pairs: Iterable[tuple[int, int]]) -> list[str]:
    return [f"{{0x{key:04x}, 0x{value:04x}}}" for key, value in pairs]


def _event_items(events: Iterable[tuple[int, str]]) -> list[str]:
    return [f"{{{time}LL, {EVENTS.get(name, HANDLER_C)}}}" for time, name in events]


def _call_items(calls: Iterable[tuple[int, str]], words: Mapping[str, str]) -> list[str]:
    return [f"{{{time}LL, {words[word]}}}" for time, word in calls]


def _wait_items(waits: Iterable[tuple[int, tuple[str, ...]]]) -> list[str]:
    """Each wait with its events as the bits of the enum that C gives them."""
    return [
        f"{{{time}LL, {' | '.join(f'(1U << {EVENTS[name]})' for name in names)}}}"
        for time, names in waits
    ]


class _Members:
    """The members of one case in the table, and the arrays that they point to."""

    def __init__(self, index: int, name: str) -> None:
        self.index = index
        self.arrays: list[str] = []
        self.members = [f'.name = "{name}"']
        self.checks: list[str] = []

    def add(self, member: str, value: str) -> None:
        self.members.append(f".{member} = {value}")

    def array(
        self, kind: str, member: str, count: str, items: Sequence[str], per_line: int
    ) -> None:
        """Add an array, if it has items, and the members that point to it and count it."""
        if items:
            name = f"{member}_{self.index}"
            self.arrays.extend(_array(kind, name, items, per_line))
            self.add(member, name)
        self.add(count, f"{len(items)}U")

    def expectation(
        self,
        check: str,
        kind: str,
        member: str,
        count: str,
        items: Sequence[str] | None,
        per_line: int,
    ) -> None:
        """Add an expectation that is a list, if the case has it."""
        if items is not None:
            self.checks.append(check)
            self.array(kind, member, count, items, per_line)


def _case_members(index: int, case: Case) -> _Members:
    """One case as the members of its entry in the table."""
    entry = _Members(index, case.name)
    if case.image:
        entry.arrays.extend(_array("uint8_t", f"image_{index}", _hex_bytes(case.image), 12))
        entry.add("image", f"image_{index}")
    entry.add("size", f"{len(case.image)}U")
    entry.add("steps", f"{case.steps}U")
    entry.add("restarts", f"{case.restarts}U")
    if case.inputs:
        entry.array("struct vm_check_pair", "inputs", "input_count", _pair_items(case.inputs), 4)
    if case.events is not None:
        entry.add("port_wait", "true")
        entry.array("struct vm_check_event", "events", "event_count", _event_items(case.events), 2)
    if case.lock_save:
        entry.add("port_lock_save", "true")
    if case.draws is not None:
        entry.add("port_random", "true")
        entry.array("uint32_t", "draws", "draw_count", [f"{number}U" for number in case.draws], 10)
    if case.payload_file:
        entry.add("port_payload_file", "true")
    if case.mode_slot:
        entry.add("port_mode_slot", "true")
    entry.add("end", ENDS[case.end])
    entry.add("fault", FAULTS[case.fault])
    if case.time is not None:
        entry.checks.append("VM_CHECK_TIME")
        entry.add("time", f"{case.time}LL")
    if case.delay_ms is not None:
        entry.checks.append("VM_CHECK_DELAY")
        entry.add("delay_ms", f"{case.delay_ms}ULL")

    def items(values: Any, convert: Any) -> list[str] | None:
        return None if values is None else convert(values)

    entry.expectation(
        "VM_CHECK_STROKES",
        "uint16_t",
        "strokes",
        "stroke_count",
        items(case.strokes, _hex_words),
        10,
    )
    entry.expectation(
        "VM_CHECK_REPORTS",
        "struct vm_check_report",
        "reports",
        "report_count",
        items(
            case.reports,
            lambda reports: [
                f"{{{time}LL, {{{', '.join(_hex_bytes(report))}}}}}" for time, report in reports
            ],
        ),
        1,
    )
    entry.expectation(
        "VM_CHECK_REGISTERS",
        "uint16_t",
        "registers",
        "register_count",
        items(case.registers, _hex_words),
        10,
    )
    entry.expectation(
        "VM_CHECK_BOUNDARIES",
        "uint16_t",
        "boundaries",
        "boundary_count",
        items(case.boundaries, lambda units: [f"{unit}U" for unit in units]),
        12,
    )
    entry.expectation(
        "VM_CHECK_RESERVED",
        "struct vm_check_pair",
        "reserved",
        "reserved_count",
        items(case.reserved, _pair_items),
        4,
    )
    entry.expectation(
        "VM_CHECK_WRITES",
        "struct vm_check_pair",
        "writes",
        "write_count",
        items(case.writes, _pair_items),
        4,
    )
    entry.expectation(
        "VM_CHECK_LEDS",
        "uint8_t",
        "leds",
        "led_count",
        items(case.leds, lambda leds: [f"{led}U" for led in leds]),
        16,
    )
    entry.expectation(
        "VM_CHECK_EXFIL", "uint16_t", "exfil", "exfil_count", items(case.exfil, _hex_words), 10
    )
    entry.expectation(
        "VM_CHECK_ATTACKMODES",
        "char *const",
        "attackmodes",
        "attackmode_count",
        items(case.attackmodes, lambda statements: [f'"{text}"' for text in statements]),
        1,
    )
    entry.expectation(
        "VM_CHECK_WAITS",
        "struct vm_check_wait",
        "waits",
        "wait_count",
        items(case.waits, _wait_items),
        1,
    )
    entry.expectation(
        "VM_CHECK_HANDLERS",
        "bool",
        "handlers",
        "handler_count",
        items(case.handlers, lambda answers: ["true" if answer else "false" for answer in answers]),
        8,
    )
    if case.lock_saves is not None:
        entry.checks.append("VM_CHECK_LOCK_SAVES")
        entry.add("lock_saves", f"{case.lock_saves}U")
    entry.expectation(
        "VM_CHECK_BOUNDS",
        "uint32_t",
        "bounds",
        "bound_count",
        items(case.bounds, lambda bounds: [f"{bound}U" for bound in bounds]),
        10,
    )
    entry.expectation(
        "VM_CHECK_PAYLOAD_FILES",
        "struct vm_check_call",
        "payload_files",
        "payload_file_count",
        items(case.payload_files, lambda calls: _call_items(calls, PAYLOAD_FILE)),
        2,
    )
    entry.expectation(
        "VM_CHECK_MODE_SLOTS",
        "struct vm_check_call",
        "mode_slots",
        "mode_slot_count",
        items(case.mode_slots, lambda calls: _call_items(calls, MODE_SLOT)),
        2,
    )
    entry.add("checks", " | ".join(entry.checks) if entry.checks else "0U")
    return entry


def generate(cases: Sequence[Case]) -> str:
    """The C source of the tables for these cases."""
    lines = [
        f"/* Written by {PROG} from the vector files: do not edit. */",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        "#include <plugnpwn/vm.h>",
        "",
        '#include "vm_check.h"',
        "",
    ]
    table = []
    for index, case in enumerate(cases):
        entry = _case_members(index, case)
        lines.extend(entry.arrays)
        table.append("\t{")
        table.extend(f"\t\t{member}," for member in entry.members)
        table.append("\t},")
    largest = max((len(case.image) for case in cases), default=0)
    lines.append("const struct vm_check_case vm_check_cases[] = {")
    lines.extend(table)
    if not cases:
        # An array needs a member: this one is never run.
        lines.append('\t{.name = ""},')
    lines.append("};")
    lines.append("")
    lines.append(f"const size_t vm_check_case_count = {len(cases)}U;")
    lines.append("")
    lines.append(f"uint8_t vm_check_buffer[{max(largest, 2)}] = {{0}};")
    lines.append("")
    lines.append("const size_t vm_check_buffer_size = sizeof(vm_check_buffer);")
    return "\n".join(lines) + "\n"


def compiler_command(text: str) -> list[str]:
    """The words of a compiler as it is named: a program, and the arguments it comes with."""
    try:
        words = shlex.split(text)
    except ValueError as error:
        raise VectorError(f"the compiler {text!r}: {error}") from error
    if not words:
        raise VectorError(f"the compiler {text!r}: no program")
    return words


def host_command(compiler: Sequence[str], sanitize: bool, tables: Path, program: Path) -> list[str]:
    """The command that builds the host program with the tables of some cases."""
    sources = [str(source) for pattern in HOST_SOURCES for source in sorted(ROOT.glob(pattern))]
    return [
        *compiler,
        *HOST_FLAGS,
        *(SANITIZE_FLAGS if sanitize else ()),
        *(f"-I{ROOT / directory}" for directory in HOST_INCLUDES),
        *sources,
        str(tables),
        "-o",
        str(program),
    ]


def run(
    cases: Sequence[Case], compiler: Sequence[str], sanitize: bool, directory: Path, seconds: int
) -> int:
    """Build the host program in a directory and run it; its exit status says how it went."""
    tables = directory / "vm_cases.c"
    program = directory / "vm_host"
    try:
        directory.mkdir(parents=True, exist_ok=True)
        tables.write_text(generate(cases), encoding="utf-8")
    except OSError as error:
        print(f"{PROG}: cannot write the tables of the host program: {error}", file=sys.stderr)
        return 1
    try:
        built = subprocess.run(host_command(compiler, sanitize, tables, program), check=False)
    except OSError as error:
        print(f"{PROG}: cannot run the compiler {compiler[0]!r}: {error}", file=sys.stderr)
        return 1
    if built.returncode != 0:
        print(f"{PROG}: the host program was not built", file=sys.stderr)
        return 1
    try:
        # By its whole path: a name without a directory is looked for elsewhere.
        ended = subprocess.run([str(program.resolve())], check=False, timeout=seconds)
    except subprocess.TimeoutExpired:
        print(
            f"{PROG}: the host program did not end within the limit of {seconds} s",
            file=sys.stderr,
        )
        return 1
    except OSError as error:
        print(f"{PROG}: cannot run the host program: {error}", file=sys.stderr)
        return 1
    if ended.returncode < 0:
        # The program says nothing of its own then.
        print(
            f"{PROG}: the host program was stopped by signal {-ended.returncode}",
            file=sys.stderr,
        )
    return 0 if ended.returncode == 0 else 1


def _seconds(text: str) -> int:
    """The time limit of the command line: ASCII digits, and no more than a day."""
    digits = text.lstrip("0")
    if (
        not text.isascii()
        or not text.isdigit()
        or not digits
        or len(digits) > len(str(TIMEOUT_MAX))
        or int(digits) > TIMEOUT_MAX
    ):
        raise argparse.ArgumentTypeError(
            f"{text!r} is not a whole number of seconds from 1 to {TIMEOUT_MAX}"
        )
    return int(digits)


def _parse_arguments(argv: Sequence[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Turn the test vectors of the PnP Script virtual machine into C tables, "
        "and run them on the host.",
    )
    commands = parser.add_subparsers(dest="command", required=True)
    generate_command = commands.add_parser(
        "generate", help="write the C tables for the cases of some vector files"
    )
    generate_command.add_argument(
        "--output", required=True, metavar="<file.c>", help="the C source file to write"
    )
    generate_command.add_argument(
        "vectors", nargs="+", metavar="<vectors.json>", help="a vector file"
    )
    run_command = commands.add_parser(
        "run", help="build the machine for the host and run the cases of some vector files"
    )
    run_command.add_argument(
        "--cc",
        metavar="<compiler>",
        help="the C compiler, with its arguments if any "
        "(default: the environment variable CC, else cc)",
    )
    run_command.add_argument(
        "--sanitize",
        action="store_true",
        help="build with the address and undefined-behaviour sanitisers",
    )
    run_command.add_argument(
        "--build-dir",
        metavar="<directory>",
        help="where to build, and keep, the program (default: a temporary directory)",
    )
    run_command.add_argument(
        "--timeout",
        type=_seconds,
        default=DEFAULT_TIMEOUT,
        metavar="<seconds>",
        help=f"the most seconds that the program may take, from 1 to {TIMEOUT_MAX} "
        f"(default: {DEFAULT_TIMEOUT})",
    )
    run_command.add_argument(
        "vectors",
        nargs="*",
        metavar="<vectors.json>",
        help="a vector file (default: every file of tests/vectors/vm)",
    )
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    """Run the command line and return the exit status."""
    arguments = _parse_arguments(argv)
    try:
        if arguments.command == "generate":
            cases = load(Path(path) for path in arguments.vectors)
            Path(arguments.output).write_text(generate(cases), encoding="utf-8")
            return 0
        paths = [Path(path) for path in arguments.vectors] or sorted(VECTORS.glob("*.json"))
        cases = load(paths)
        if not cases:
            raise VectorError("no case to run")
        compiler = compiler_command(arguments.cc or os.environ.get("CC") or "cc")
        if arguments.build_dir is not None:
            directory = Path(arguments.build_dir)
            return run(cases, compiler, arguments.sanitize, directory, arguments.timeout)
        try:
            temporary = tempfile.TemporaryDirectory()
        except OSError as error:
            print(f"{PROG}: cannot make a directory for the host program: {error}", file=sys.stderr)
            return 1
        with temporary as name:
            return run(cases, compiler, arguments.sanitize, Path(name), arguments.timeout)
    except (VectorError, OSError) as error:
        print(f"{PROG}: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
