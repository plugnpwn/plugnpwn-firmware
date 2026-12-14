# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check that the BOOTSEL button's sample runs from RAM and reads nothing in flash.

On the RP2350 the BOOTSEL button shares its line with the chip select of the
flash. To read the button, rpi_pico_bootsel_sample() in
drivers/input/input_rpi_pico_bootsel_window.c disables the output of that pad
for a few microseconds. The core fetches code and reads constants through the
same chip select, so the sample runs from RAM with interrupts locked, calls
nothing, and touches no register but those of IO_QSPI, TIMER0 and the SIO. The
C code is written that way, but only the compiled code can show it: a helper
of Zephyr that gains a call, an option or another compiler can change the code
while every build and test passes. The script reads the sample in built images
and checks:

1. The image has exactly one symbol rpi_pico_bootsel_sample, local or global,
   with a size, and none named rpi_pico_bootsel_sample.<suffix>, the name of a
   clone that the compiler made of the function.
2. The sample lies inside the output section .ramfunc, which is linked in SRAM
   and loaded from flash.
3. The sample calls nothing and leaves only by returning. It has no bl, blx,
   svc, bkpt, udf, tbb or tbh. Every direct branch (b, b<cond>, cbz, cbnz)
   stays inside the sample, which also rules out a veneer placed right after
   it. Nothing writes pc but a return: bx lr, or pc taken from the stack by
   pop, ldm or ldr. Every PC-relative load and adr takes an address inside the
   sample. Every word of the sample disassembles, and every address that the
   disassembly shows lies inside the sample.
4. No value that can become an address points at flash (0x10000000 to
   0x1fffffff), at SRAM outside the sample or at a peripheral outside IO_QSPI,
   TIMER0 and the SIO. These values are the words of the literal pool, every
   pair of movw and movt (a movt alone stands for every value it can start)
   and the immediates of mov and mvn. Every load and store reaches IO_QSPI,
   TIMER0, the SIO or the stack, and a load may also read the sample itself.
   To know the addresses, the script follows constants and offsets from the
   stack pointer through moves, additions, subtractions, logical operations and
   shifts, and through the words that the code keeps on the stack, on every
   path through the code; where paths meet, a register keeps a value only if
   it has it on all of them. An access whose address it cannot follow fails,
   and an instruction that no path reaches is checked with every register
   unknown. A PC-relative load gives its register the word that it loads.
5. The disassembly of the sample holds at least one instruction.

An image without the symbol and without a clone of it does not hold the
sample, and the script skips it.

Usage::

    python3 scripts/check_bootsel_sample.py <build>/zephyr/zephyr.elf ...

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
from collections.abc import Callable, Sequence
from pathlib import Path

PROG = "check_bootsel_sample.py"
SYMBOL = "rpi_pico_bootsel_sample"
SECTION = ".ramfunc"
MASK = 0xFFFFFFFF

# The RP2350's address map, from hardware/regs/addressmap.h of the hal_rpi_pico
# module, and the private peripheral bus of Armv8-M. Ranges are half-open.
FLASH = (0x10000000, 0x20000000)  # from XIP_BASE up to SRAM_BASE: the flash and its aliases
SRAM = (0x20000000, 0x20082000)  # SRAM_BASE to SRAM_END
PERIPHERALS = (
    (0x40000000, 0x50000000),  # the APB peripherals, from SYSINFO_BASE
    (0x50000000, 0x60000000),  # the AHB peripherals, from DMA_BASE
    (0xD0000000, 0xE0000000),  # the SIO, from SIO_BASE, and its non-secure alias
    (0xE0000000, 0xE0100000),  # the core's private peripheral bus, from PPB_BASE
)
# The registers that the sample uses. An APB block has its atomic XOR, set and
# clear aliases in the three 4 KiB pages above it; the SIO has no atomic
# aliases, and its registers end below offset 0x200.
ALLOWED = (
    ("IO_QSPI", 0x40030000, 0x40034000),
    ("TIMER0", 0x400B0000, 0x400B4000),
    ("SIO", 0xD0000000, 0xD0000200),
)

CONDITIONS = (
    *("eq", "ne", "cs", "hs", "cc", "lo", "mi", "pl", "vs"),
    *("vc", "hi", "ls", "ge", "lt", "gt", "le", "al"),
)
_COND = f"(?:{'|'.join(CONDITIONS)})"
_WIDTH = r"(?:\.n|\.w)?"
_FORBIDDEN = re.compile(r"(?:bl|blx|blxns|svc|bkpt|udf|tbb|tbh)" + _COND + "?" + _WIDTH)
_DIRECT_BRANCH = re.compile(r"(?:b" + _COND + "?|cbn?z)" + _WIDTH)
_RETURNS = (
    re.compile(r"bx" + _COND + "?" + _WIDTH + r"\s+lr"),
    re.compile(r"pop" + _COND + "?" + _WIDTH + r"\s+\{[^}]*\bpc\}"),
    re.compile(r"ldm(?:ia|fd)?" + _COND + "?" + _WIDTH + r"\s+sp!,\s*\{[^}]*\bpc\}"),
    re.compile(r"ldr" + _COND + "?" + _WIDTH + r"\s+pc,\s*\[sp\],\s*#4"),
)
_MOVW = re.compile(r"movw" + _COND + "?")
_MOVT = re.compile(r"movt" + _COND + "?")
_MOV = re.compile(r"movs?" + _COND + "?" + _WIDTH)
_MVN = re.compile(r"mvns?" + _COND + "?" + _WIDTH)
_IT = re.compile(r"it[te]{0,3}")
# An instruction of objdump -d --no-show-raw-insn: its address, its mnemonic and the rest.
_LINE = re.compile(r"\s*([0-9a-f]+):\s+(\S+)(?:\s+(.*))?")
_IMMEDIATE = re.compile(r"#(-?)(0x[0-9a-f]+|\d+)\b")
# The address that ends a branch or a comment, as in "20000092 <name+0x92>" or "(200000ac <x>)".
_TARGET = re.compile(r"\b([0-9a-f]+)\s*(?:<[^>]*>)?\s*\)?\s*$")
_CACHE_ENTRY = re.compile(r"(CMAKE_NM|CMAKE_OBJDUMP):[A-Z]+=(.*)")

ALIASES = {"sb": "r9", "sl": "r10", "fp": "r11", "ip": "r12"}
REGISTERS = tuple(f"r{number}" for number in range(13)) + ("sp", "lr", "pc")
CLOBBERED = ("r0", "r1", "r2", "r3", "r12", "lr")  # what a called function may change
NO_DESTINATION = frozenset(
    {"cmp", "cmn", "tst", "teq", "msr", "nop", "dsb", "dmb", "isb", "cpsid", "cpsie", "wfi"}
    | {"wfe", "sev", "yield", "bkpt", "svc", "udf"}
)
ADD = frozenset({"add", "adds", "addw"})
SUB = frozenset({"sub", "subs", "subw"})
LOGIC: dict[str, Callable[[int, int], int]] = {
    "orr": lambda a, b: a | b,
    "and": lambda a, b: a & b,
    "eor": lambda a, b: a ^ b,
    "bic": lambda a, b: a & ~b,
    "lsl": lambda a, b: a << b if b < 32 else 0,
    "lsr": lambda a, b: a >> b if b < 32 else 0,
}
LOGIC.update({f"{name}s": operation for name, operation in LOGIC.items()})
# The memory instructions of the floating-point unit whose addresses the check does not follow.
FLOATING_POINT_BLOCKS = ("vldm", "vstm", "vlldm", "vlstm")
MAX_STEPS = 100000

# What the analysis knows of a register or a word on the stack: ("c", n), the
# constant n, or ("s", k), the stack pointer at the entry of the sample plus k
# bytes, with k None when it is not known. A value that is not known is absent.
Value = tuple[str, int | None]
CONSTANT = "c"
STACK = "s"


class ImageError(Exception):
    """A problem that keeps the script from reading an image."""


@dataclasses.dataclass
class Sample:
    """What the script found out about the sample of one image."""

    start: int | None = None
    end: int | None = None
    section: tuple[int, int, int] | None = None  # start, size and load address of SECTION
    instructions: int = 0
    pool: list[int] = dataclasses.field(default_factory=list)
    accesses: list[int] = dataclasses.field(default_factory=list)
    stack: bool = False
    failures: list[str] = dataclasses.field(default_factory=list)

    def fail(self, condition: int, text: str) -> None:
        """Record a failure of one of the numbered conditions."""
        self.failures.append(f"condition {condition}: {text}")

    def inside(self, low: int, high: int) -> bool:
        """Return whether the addresses low to high, both included, lie in the sample."""
        return (
            self.start is not None and self.end is not None and self.start <= low <= high < self.end
        )


@dataclasses.dataclass
class Instruction:
    """One instruction of the sample's disassembly."""

    address: int
    mnemonic: str
    operands: str
    comment: str
    conditional: bool = False  # inside an IT block
    operation: str = ""  # the mnemonic without its width and, inside an IT block, its condition

    @property
    def where(self) -> str:
        """Return the instruction as a failure names it."""
        return f"{self.address:#x}: {self.mnemonic} {self.operands}".rstrip()


class State:
    """What the analysis knows before an instruction: registers and words on the stack."""

    def __init__(
        self, registers: dict[str, Value] | None = None, slots: dict[int, Value] | None = None
    ) -> None:
        self.registers = dict(registers) if registers is not None else {"sp": (STACK, 0)}
        self.slots = dict(slots) if slots is not None else {}  # by their offset k

    def copy(self) -> "State":
        """Return a copy that can change on its own."""
        return State(self.registers, self.slots)

    def __eq__(self, other: object) -> bool:
        return (
            isinstance(other, State)
            and self.registers == other.registers
            and self.slots == other.slots
        )

    def get(self, register: str | None) -> Value | None:
        """Return the value of a register, or None when it is not known."""
        return None if register is None else self.registers.get(register)

    def set(self, register: str | None, value: Value | None) -> None:
        """Give a register a value, or forget its value with None."""
        if register is None:
            return
        if register == "sp" and (value is None or value[0] != STACK):
            # The stack pointer stays on the stack, at an offset no longer known.
            value = (STACK, None)
        if value is None:
            self.registers.pop(register, None)
        else:
            self.registers[register] = value


def unknown_state() -> State:
    """Return the state in which nothing is known but that sp points into the stack."""
    return State({"sp": (STACK, None)}, {})


def join(first: State, second: State) -> State:
    """Return what holds both in the first and in the second state."""
    registers = {
        name: value for name, value in first.registers.items() if second.get(name) == value
    }
    registers.setdefault("sp", (STACK, None))
    slots = {k: value for k, value in first.slots.items() if second.slots.get(k) == value}
    return State(registers, slots)


def overlaps(low: int, high: int, region: tuple[int, int]) -> bool:
    """Return whether the addresses low to high, both included, meet a region."""
    return low < region[1] and high >= region[0]


def allowed(low: int, high: int) -> bool:
    """Return whether the addresses low to high, both included, lie in one allowed block."""
    return any(start <= low and high < end for _, start, end in ALLOWED)


def why_not(sample: Sample, low: int, high: int) -> str | None:
    """Return why the values low to high may not be addresses for the sample, or None."""
    if overlaps(low, high, FLASH):
        return "a flash address"
    if overlaps(low, high, SRAM) and not sample.inside(low, high):
        return "an SRAM address outside the sample"
    if any(overlaps(low, high, region) for region in PERIPHERALS) and not allowed(low, high):
        return "a peripheral address outside IO_QSPI, TIMER0 and the SIO"
    return None


def check_value(sample: Sample, low: int, high: int, where: str) -> None:
    """Condition 4 for the values low to high, both included, that an instruction can form."""
    reason = why_not(sample, low, high)
    if reason is not None:
        shown = f"{low:#010x}" if low == high else f"{low:#010x} to {high:#010x}"
        sample.fail(4, f"{shown} is {reason} ({where})")


def find_sample(symbols: str) -> Sample | None:
    """Conditions 1 and 5 on the output of nm -S; None when the image has no sample."""
    found = []
    clones = []
    for line in symbols.splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[-1] == SYMBOL:
            found.append(fields)
        elif fields[-1].startswith(SYMBOL + "."):
            clones.append(fields[-1])
    if not found and not clones:
        return None

    sample = Sample()
    if len(found) != 1:
        sample.fail(1, f"{len(found)} symbols named {SYMBOL}")
    if clones:
        sample.fail(1, f"clones made by the compiler: {', '.join(sorted(clones))}")
    if not found:
        sample.fail(5, f"no symbol {SYMBOL}")
    elif len(found[0]) != 4:
        sample.fail(1, f"{SYMBOL} has no size")
    else:
        sample.start = int(found[0][0], 16)
        sample.end = sample.start + int(found[0][1], 16)
    return sample


def check_section(sample: Sample, sections: str) -> None:
    """Condition 2 on the output of objdump -h."""
    assert sample.start is not None and sample.end is not None
    lines = sections.splitlines()
    for index, line in enumerate(lines):
        fields = line.split()
        if len(fields) < 7 or fields[1] != SECTION:
            continue
        size, start, load = (int(field, 16) for field in fields[2:5])
        flags = lines[index + 1] if index + 1 < len(lines) else ""
        sample.section = (start, size, load)
        if not (start <= sample.start and sample.end <= start + size):
            sample.fail(
                2,
                f"{sample.start:#x} to {sample.end - 1:#x} is not inside {SECTION}, "
                f"{start:#x} to {start + size - 1:#x}",
            )
        if not (SRAM[0] <= start and start + size <= SRAM[1]):
            sample.fail(2, f"{SECTION} is not linked in SRAM")
        if "LOAD" not in flags or not (FLASH[0] <= load and load + size <= FLASH[1]):
            sample.fail(2, f"{SECTION} is not loaded from flash (load address {load:#x})")
        return
    sample.fail(2, f"no section {SECTION}")


def is_return(instruction: Instruction) -> bool:
    """Return whether an instruction is one of the spellings of a return."""
    whole = f"{instruction.mnemonic} {instruction.operands}".strip()
    return any(pattern.fullmatch(whole) for pattern in _RETURNS)


def writes_pc(instruction: Instruction) -> bool:
    """Return whether an instruction can write pc."""
    first = instruction.operands.split(",")[0].strip()
    return (
        first == "pc"
        or re.search(r"\{[^}]*\bpc\}", instruction.operands) is not None
        or instruction.mnemonic.startswith("bx")
    )


def parse_immediate(text: str) -> int | None:
    """Return the value of an operand such as #-4 or #0x40, or None for anything else."""
    match = re.fullmatch(r"#(-?)(0x[0-9a-f]+|\d+)", text.strip())
    if match is None:
        return None
    value = int(match[2], 16) if match[2].startswith("0x") else int(match[2], 10)
    return -value if match[1] else value


def check_code(sample: Sample, disassembly: str) -> None:
    """Conditions 3, 4 and 5 on the output of objdump -d for a sample whose range is known."""
    movw: dict[str, int] = {}
    instructions: list[Instruction] = []
    words: dict[int, int] = {}
    for line in disassembly.splitlines():
        match = _LINE.fullmatch(line)
        if match is None:
            continue
        address = int(match[1], 16)
        mnemonic = match[2]
        operands, _, comment = (match[3] or "").partition("@")
        instruction = Instruction(address, mnemonic, operands.strip(), comment.strip())
        where = instruction.where

        if not sample.inside(address, address):
            sample.fail(3, f"code outside the sample: {where}")

        if mnemonic == ".word":
            value = int(instruction.operands, 16)
            sample.pool.append(value)
            words[address] = value
            check_value(sample, value, value, where)
            continue
        if mnemonic.startswith(".inst"):
            sample.fail(3, f"a word that does not disassemble: {where}")
            continue
        if mnemonic.startswith("."):
            continue

        sample.instructions += 1
        instructions.append(instruction)

        if _FORBIDDEN.fullmatch(mnemonic):
            sample.fail(3, f"a forbidden instruction: {where}")
            continue
        if _DIRECT_BRANCH.fullmatch(mnemonic):
            target = _TARGET.search(instruction.operands)
            if target is None or not sample.inside(int(target[1], 16), int(target[1], 16)):
                sample.fail(3, f"a branch out of the sample: {where}")
            continue
        if is_return(instruction):
            continue
        if writes_pc(instruction):
            sample.fail(3, f"a write to pc: {where}")
            continue
        if mnemonic.startswith("adr") or re.search(r"\bpc\b", instruction.operands):
            target = _TARGET.search(instruction.comment) if instruction.comment else None
            if target is None and mnemonic.startswith("adr"):
                target = _TARGET.search(instruction.operands)
            if target is None:
                sample.fail(3, f"a PC-relative access without a known address: {where}")
            elif not sample.inside(int(target[1], 16), int(target[1], 16)):
                sample.fail(3, f"a PC-relative access out of the sample: {where}")

        check_immediate(sample, instruction, movw)

    if sample.instructions == 0:
        sample.fail(5, "the disassembly holds no instruction")
        return
    check_accesses(sample, instructions, words)


def check_immediate(sample: Sample, instruction: Instruction, movw: dict[str, int]) -> None:
    """Condition 4 for the immediate of a mov, mvn, movw or movt instruction."""
    immediate = _IMMEDIATE.search(instruction.operands)
    if immediate is None:
        return
    register = instruction.operands.split(",")[0].strip()
    digits = immediate[2]
    value = int(digits, 16) if digits.startswith("0x") else int(digits, 10)
    value = (-value if immediate[1] else value) & MASK
    where = instruction.where
    if _MOVW.fullmatch(instruction.mnemonic):
        movw[register] = value
    elif _MOVT.fullmatch(instruction.mnemonic):
        if register in movw:
            pair = (value << 16) | movw.pop(register)
            check_value(sample, pair, pair, where)
        else:
            check_value(sample, value << 16, (value << 16) | 0xFFFF, f"{where}, a movt alone")
    elif _MOV.fullmatch(instruction.mnemonic):
        check_value(sample, value, value, where)
    elif _MVN.fullmatch(instruction.mnemonic):
        value = ~value & MASK
        check_value(sample, value, value, where)


def signed(number: int) -> int:
    """Return a 32-bit value as a signed number."""
    return number - (1 << 32) if number & 0x80000000 else number


def plus(first: Value | None, second: Value | None) -> Value | None:
    """Return the sum of two values, when it is a constant or an address on the stack."""
    if first is None or second is None:
        return None
    if first[0] == CONSTANT and second[0] == CONSTANT:
        assert first[1] is not None and second[1] is not None
        return (CONSTANT, (first[1] + second[1]) & MASK)
    if first[0] == CONSTANT:
        first, second = second, first
    if first[0] == STACK and second[0] == CONSTANT:
        assert second[1] is not None
        return (STACK, None if first[1] is None else first[1] + signed(second[1]))
    return None


def minus(first: Value | None, second: Value | None) -> Value | None:
    """Return the difference of two values, when the second one is a constant."""
    if first is None or second is None or second[0] != CONSTANT:
        return None
    assert second[1] is not None
    return plus(first, (CONSTANT, -second[1] & MASK))


def register_of(text: str) -> str | None:
    """Return the register that an operand names, or None."""
    name = text.strip().rstrip("!").strip()
    name = ALIASES.get(name, name)
    return name if name in REGISTERS else None


def split_operands(operands: str) -> list[str]:
    """Return the operands, split at the commas outside brackets and braces."""
    parts = []
    depth = 0
    current = ""
    for character in operands:
        if character in "[{":
            depth += 1
        elif character in "]}":
            depth -= 1
        if character == "," and depth == 0:
            parts.append(current.strip())
            current = ""
        else:
            current += character
    if current.strip():
        parts.append(current.strip())
    return parts


def register_list(text: str) -> list[str] | None:
    """Return the registers of a list such as {r4, r5, lr} or {r4-r7}, lowest first."""
    names = []
    for item in text.strip().strip("{}").split(","):
        item = item.strip()
        if not item:
            continue
        if "-" in item:
            low, high = (register_of(name) for name in item.split("-", 1))
            if low is None or high is None:
                return None
            names.extend(REGISTERS[REGISTERS.index(low) : REGISTERS.index(high) + 1])
        else:
            name = register_of(item)
            if name is None:
                return None
            names.append(name)
    return sorted(set(names), key=REGISTERS.index)


def value_of(text: str, state: State, shift: str | None = None) -> Value | None:
    """Return the value of an operand: an immediate, or a register with an optional shift."""
    number = parse_immediate(text)
    if number is not None:
        return (CONSTANT, number & MASK)
    value = state.get(register_of(text))
    if shift is None:
        return value
    match = re.fullmatch(r"(lsl|lsr)\s+#(\d+)", shift.strip())
    if value is None or value[0] != CONSTANT or value[1] is None or match is None:
        return None
    return (CONSTANT, LOGIC[match[1]](value[1], int(match[2])) & MASK)


def operation_of(instruction: Instruction) -> str:
    """Return the mnemonic without its width and, inside an IT block, its condition."""
    operation = instruction.mnemonic.split(".")[0]
    if instruction.conditional:
        for condition in CONDITIONS:
            if operation.endswith(condition) and len(operation) > len(condition):
                return operation[: -len(condition)]
    return operation


def access_size(operation: str, operands: Sequence[str]) -> int:
    """Return how many bytes a load or a store of one register moves."""
    if operation.startswith("pl"):
        return 1  # a preload: pld, pldw or pli
    if operation in ("vldr", "vstr"):
        return 8 if operands and operands[0].startswith("d") else 4
    core = operation[:-1] if operation.endswith("t") else operation  # ldrt and the like
    if core.endswith("d"):
        return 8
    if core.endswith("b"):
        return 1
    if core.endswith("h"):
        return 2
    return 4


def store_slots(state: State, address: Value | None, size: int, values: list[Value | None]) -> None:
    """Record a store of size bytes: keep the known words, forget the ones it overwrites."""
    if address is None or address[0] != STACK:
        return
    offset = address[1]
    if offset is None:
        state.slots.clear()
        return
    for k in [k for k in state.slots if k < offset + size and offset < k + 4]:
        del state.slots[k]
    if size % 4 == 0:
        for index, value in enumerate(values):
            if value is not None:
                state.slots[offset + 4 * index] = value


def load_slots(state: State, address: Value | None, count: int) -> list[Value | None]:
    """Return the known words that a load of count words takes from the stack."""
    if address is None or address[0] != STACK or address[1] is None:
        return [None] * count
    offset = address[1]
    return [state.slots.get(offset + 4 * index) for index in range(count)]


Access = Callable[[Instruction, Value | None, int, bool], None]


def memory(
    instruction: Instruction, state: State, out: State, words: dict[int, int], access: Access
) -> None:
    """Follow a load or a store whose address is in brackets."""
    operation = instruction.operation
    match = re.search(r"\[([^\]]*)\](!?)", instruction.operands)
    assert match is not None
    inner = split_operands(match[1])
    writeback = match[2] == "!"
    after = instruction.operands[match.end() :].strip()
    post = after[1:].strip() if after.startswith(",") else None
    listed = split_operands(instruction.operands[: match.start()])
    before = [register_of(text) for text in listed]
    load = operation.startswith(("ldr", "lda", "vldr"))
    store = operation.startswith(("str", "stl", "vstr"))
    size = access_size(operation, listed)
    base_name = register_of(inner[0]) if inner else None

    if base_name == "pc":
        # A literal: condition 3 checks where it is, and the register takes the word.
        target = _TARGET.search(instruction.comment) if instruction.comment else None
        literal = int(target[1], 16) if target is not None else None
        if load:
            for index, name in enumerate(before):
                word = words.get(literal + 4 * index) if literal is not None else None
                out.set(name, None if word is None else (CONSTANT, word))
        return

    base = state.get(base_name)
    offset: Value | None = (CONSTANT, 0)
    if len(inner) > 1:
        offset = value_of(inner[1], state, inner[2] if len(inner) > 2 else None)
    address = base if post is not None else plus(base, offset)
    if base is not None and base[0] == STACK and address is None:
        address = (STACK, None)  # an index that only the run knows stays on the stack
    access(instruction, address, size, store)

    if writeback:
        out.set(base_name, address)
    if post is not None:
        out.set(base_name, plus(base, value_of(post, state)))

    if load:
        count = 2 if size == 8 else 1
        taken = load_slots(state, address, count) if size in (4, 8) else [None] * count
        for name, value in zip(before[:count], taken, strict=False):
            out.set(name, value)
        for name in before[count:]:
            out.set(name, None)
    elif store:
        values = before
        if operation.startswith(("strex", "stlex")):
            out.set(before[0] if before else None, None)  # the status of the exclusive store
            values = before[1:]
        store_slots(out, address, size, [state.get(name) for name in values])


def multiple(instruction: Instruction, state: State, out: State, access: Access) -> None:
    """Follow push, pop, ldm and stm."""
    operation = instruction.operation
    parts = split_operands(instruction.operands)
    if operation in ("push", "pop"):
        base_name: str | None = "sp"
        writeback = True
        names = register_list(parts[0]) if parts else None
        load = operation == "pop"
        decrement_before = operation == "push"
    else:
        load = operation.startswith("ldm")
        mode = operation[3:]
        base_name = register_of(parts[0]) if parts else None
        writeback = bool(parts) and parts[0].endswith("!")
        names = register_list(parts[1]) if len(parts) > 1 else None
        decrement_before = mode in (("db", "ea") if load else ("db", "fd"))

    base = state.get(base_name)
    if names is None:
        access(instruction, None, 4, not load)
        return
    size = 4 * len(names)
    address = plus(base, (CONSTANT, -size & MASK)) if decrement_before else base
    access(instruction, address, size, not load)

    if load:
        for name, value in zip(names, load_slots(state, address, len(names)), strict=True):
            out.set(name, value)
    else:
        store_slots(out, address, size, [state.get(name) for name in names])
    if writeback and base_name not in names:
        out.set(base_name, plus(base, (CONSTANT, (-size if decrement_before else size) & MASK)))


def data(instruction: Instruction, state: State, out: State) -> None:
    """Follow an instruction that does not access memory: its destination takes what it can."""
    operation = instruction.operation
    parts = split_operands(instruction.operands)
    destination = register_of(parts[0]) if parts else None
    if operation.startswith("v"):
        # A move of the floating-point unit can write core registers anywhere in its list.
        for part in parts:
            out.set(register_of(part), None)
        return
    if destination is None:
        return
    sources = parts[1:]
    value: Value | None = None
    if operation in ("mov", "movs"):
        if len(sources) == 1:
            value = value_of(sources[0], state)
    elif operation in ("mvn", "mvns"):
        number = parse_immediate(sources[0]) if len(sources) == 1 else None
        value = None if number is None else (CONSTANT, ~number & MASK)
    elif operation == "movw":
        number = parse_immediate(sources[0]) if sources else None
        value = None if number is None else (CONSTANT, number & 0xFFFF)
    elif operation == "movt":
        number = parse_immediate(sources[0]) if sources else None
        low = state.get(destination)
        if number is not None and low is not None and low[0] == CONSTANT and low[1] is not None:
            value = (CONSTANT, ((number & 0xFFFF) << 16) | (low[1] & 0xFFFF))
    elif operation == "adr":
        target = _TARGET.search(instruction.operands)
        value = None if target is None else (CONSTANT, int(target[1], 16))
    elif operation in ADD or operation in SUB or operation in LOGIC:
        value = arithmetic(instruction, parts, state)
    if len(parts) > 1 and (
        operation in ("umull", "smull", "umlal", "smlal", "umaal")
        or operation.startswith(("smlal", "smlsl"))
    ):
        out.set(register_of(parts[1]), None)
    out.set(destination, value)


def arithmetic(instruction: Instruction, parts: list[str], state: State) -> Value | None:
    """Return the result of an addition, a subtraction, a logical operation or a shift."""
    operation = instruction.operation
    sources = parts[1:]
    if len(sources) == 1:
        first, second, shift = parts[0], sources[0], None
    elif len(sources) >= 2:
        first, second = sources[0], sources[1]
        shift = sources[2] if len(sources) > 2 else None
    else:
        return None
    if register_of(first) == "pc":
        target = _TARGET.search(instruction.comment) if instruction.comment else None
        return None if target is None else (CONSTANT, int(target[1], 16))
    a = value_of(first, state)
    b = value_of(second, state, shift)
    if operation in ADD:
        return plus(a, b)
    if operation in SUB:
        return minus(a, b)
    if a is None or b is None or a[0] != CONSTANT or b[0] != CONSTANT:
        return None
    assert a[1] is not None and b[1] is not None
    return (CONSTANT, LOGIC[operation](a[1], b[1]) & MASK)


def step(instruction: Instruction, state: State, words: dict[int, int], access: Access) -> State:
    """Return the state after an instruction, and report each of its accesses to access."""
    out = state.copy()
    operation = instruction.operation
    if _FORBIDDEN.fullmatch(instruction.mnemonic):
        for name in CLOBBERED:
            out.set(name, None)
    elif (
        _DIRECT_BRANCH.fullmatch(instruction.mnemonic)
        or _IT.fullmatch(operation)
        or operation in NO_DESTINATION
    ):
        pass
    elif operation.startswith(FLOATING_POINT_BLOCKS):
        access(instruction, None, 4, operation.startswith(("vstm", "vlstm")))
        data(instruction, state, out)
    elif "[" in instruction.operands:
        memory(instruction, state, out, words, access)
    elif operation in ("push", "pop") or operation.startswith(("ldm", "stm")):
        multiple(instruction, state, out, access)
    elif operation in ("vpush", "vpop"):
        out.set("sp", None)
    else:
        data(instruction, state, out)
    return join(state, out) if instruction.conditional else out


def successors(instruction: Instruction, following: int | None) -> list[int | None]:
    """Return the addresses that can run after an instruction; following is the next one."""
    if _FORBIDDEN.fullmatch(instruction.mnemonic):
        return [following]
    if _DIRECT_BRANCH.fullmatch(instruction.mnemonic):
        target = _TARGET.search(instruction.operands)
        found: list[int | None] = [int(target[1], 16)] if target is not None else []
        if instruction.conditional or instruction.operation != "b":
            found.append(following)
        return found
    if is_return(instruction) or writes_pc(instruction):
        return [following] if instruction.conditional else []
    return [following]


def check_accesses(sample: Sample, instructions: list[Instruction], words: dict[int, int]) -> None:
    """Condition 4 for the address of every load and store, on every path of the sample."""
    assert sample.start is not None
    pending = 0
    for instruction in instructions:
        instruction.conditional = pending > 0
        if pending:
            pending -= 1
        instruction.operation = operation_of(instruction)
        base = instruction.mnemonic.split(".")[0]
        if _IT.fullmatch(base):
            pending = len(base) - 1

    index = {instruction.address: number for number, instruction in enumerate(instructions)}
    if sample.start not in index:
        sample.fail(4, f"no instruction at the start of the sample, {sample.start:#x}")
        return

    def ignore(*_: object) -> None:
        pass

    states = {sample.start: State()}
    work = [sample.start]
    steps = 0
    while work:
        steps += 1
        if steps > MAX_STEPS:
            sample.fail(4, "the analysis of the loads and stores did not settle")
            return
        address = work.pop()
        number = index[address]
        out = step(instructions[number], states[address], words, ignore)
        following = instructions[number + 1].address if number + 1 < len(instructions) else None
        for successor in successors(instructions[number], following):
            if successor not in index:
                continue  # out of the sample: condition 3 reports it
            new = out if successor not in states else join(states[successor], out)
            if successor not in states or new != states[successor]:
                states[successor] = new
                work.append(successor)

    def access(instruction: Instruction, address: Value | None, size: int, store: bool) -> None:
        verb = "writes" if store else "reads"
        if address is None:
            sample.fail(4, f"{instruction.where} {verb} an address that the check cannot follow")
            return
        if address[0] == STACK:
            sample.stack = True
            return
        assert address[1] is not None
        low = address[1]
        high = low + size - 1
        if sample.inside(low, high):
            if not store:
                return  # a load from the sample itself, which travels with it
            reason = "the sample's own code"
        elif allowed(low, high):
            sample.accesses.append(low)
            return
        else:
            reason = why_not(sample, low, high) or "outside IO_QSPI, TIMER0 and the SIO"
        sample.fail(4, f"{instruction.where} {verb} {low:#010x}, {reason}")

    for instruction in instructions:
        step(instruction, states.get(instruction.address, unknown_state()), words, access)


def describe(sample: Sample) -> str:
    """Return what the script found out about a sample, for its verdict line."""
    if sample.start is None or sample.end is None:
        return f"no {SYMBOL} with a size"
    text = f"{SYMBOL} at {sample.start:#x}, size {sample.end - sample.start:#x}"
    if sample.section is not None:
        start, size, load = sample.section
        text += f", in {SECTION} at {start:#x}, size {size:#x}, loaded from {load:#x}"
    accesses = hexes(sorted(set(sample.accesses)))
    text += f"; {sample.instructions} instructions; pool {hexes(sample.pool)}; accesses {accesses}"
    return text + (" and the stack" if sample.stack else "")


def hexes(values: Sequence[int]) -> str:
    """Return values in hexadecimal, each once, in their order, or "none"."""
    return " ".join(f"{value:#x}" for value in dict.fromkeys(values)) or "none"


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


def check_image(elf: Path) -> Sample | None:
    """Check the sample of one image; return None when the image holds no sample."""
    nm, objdump = find_tools(elf)
    sample = find_sample(run_tool(nm, "-S", str(elf)))
    if sample is not None and sample.start is not None:
        check_section(sample, run_tool(objdump, "-h", str(elf)))
        disassembly = run_tool(
            objdump, "-d", "-z", "--no-show-raw-insn", f"--disassemble={SYMBOL}", str(elf)
        )
        check_code(sample, disassembly)
    return sample


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def main(argv: Sequence[str] | None = None) -> int:
    """Check the images that the command line names and return the exit status."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description=f"Check that {SYMBOL} runs from RAM and reads nothing in flash.",
        allow_abbrev=False,
    )
    parser.add_argument("images", nargs="*", metavar="ELF", help="zephyr.elf of a build")
    arguments = parser.parse_args(argv)

    checked = failed = skipped = 0
    for image in arguments.images:
        try:
            sample = check_image(Path(image))
        except ImageError as error:
            print(f"FAIL {image}: {error}")
            checked += 1
            failed += 1
            continue
        if sample is None:
            print(f"SKIP {image}: no {SYMBOL}")
            skipped += 1
            continue
        checked += 1
        failed += bool(sample.failures)
        print(f"{'FAIL' if sample.failures else 'PASS'} {image}: {describe(sample)}")
        for failure in sample.failures:
            print(f"  {failure}")

    skips = f", {skipped} skipped" if skipped else ""
    if failed:
        print(f"{failed} of {_count(checked, 'image')} failed{skips}")
        return 1
    if checked == 0:
        print(f"no image checked: no image holds {SYMBOL}{skips}")
        return 1
    print(f"{_count(checked, 'image')} checked{skips}")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
