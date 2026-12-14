# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_bootsel_sample.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. Each directory under fixtures/bootsel_sample holds what
the nm and the objdump of the Zephyr SDK printed for one image, built for
plugnpwn/rp2350a/m33_0 from a small application with a copy of the sample, with
the path of the image left out of the output: nm.txt for nm -S, of which only
the lines that name rpi_pico are kept, sections.txt for objdump -h and
disassembly.txt for the disassembly of the sample. The copies are:

- sound: the sample as the driver has it.
- sound_debug: the same, built with CONFIG_DEBUG_OPTIMIZATIONS=y.
- busy_wait: the settle wait calls k_busy_wait(), which lies in flash.
- const_table: the guard reads a mask from a const table, which lies in flash.
- pad_read: built with CONFIG_DEBUG_OPTIMIZATIONS=y, the guard also reads the
  register of the chip select's pad in PADS_QSPI, a block that the sample must
  not touch.

Each file starts with two lines, its copyright and its licence, before the
output of the tool; the script skips them as it skips every line that it does
not parse.

The tests check these copies, samples written by hand for one rule each, and
the script itself, which they run with stand-ins for nm and objdump that print
the fixtures.
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Sequence
from pathlib import Path

import check_bootsel_sample
from check_bootsel_sample import Sample

SCRIPT = Path(__file__).resolve().with_name("check_bootsel_sample.py")
FIXTURES = SCRIPT.parent / "fixtures" / "bootsel_sample"

# What the sound sample reads and writes: SS_STATUS and SS_CTRL of IO_QSPI, TIMERAWL of TIMER0,
# GPIO_HI_IN of the SIO.
ACCESSES = "accesses 0x40030018 0x4003001c 0x400b0028 0xd0000008 and the stack"
POOL = "pool 0x400b0000 0x40030000"

# The options of the tools, as the script passes them before the image, and the fixture that
# each stand-in prints for them.
OUTPUTS = {
    "nm": {"-S": "nm.txt"},
    "objdump": {
        "-h": "sections.txt",
        "-d -z --no-show-raw-insn --disassemble=rpi_pico_bootsel_sample": "disassembly.txt",
    },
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

START = 0x20000000


def read_fixture(name: str, file: str) -> str:
    """Return a file of a fixture directory."""
    return (FIXTURES / name / file).read_text(encoding="utf-8")


def section_table(
    size: int = 0x40,
    start: int = START,
    load: int = 0x10004000,
    flags: str = "CONTENTS, ALLOC, LOAD, READONLY, CODE",
) -> str:
    """Return the output of objdump -h for an image whose .ramfunc holds only the sample."""
    return (
        "\nzephyr.elf:     file format elf32-littlearm\n\nSections:\n"
        "Idx Name          Size      VMA       LMA       File off  Algn\n"
        f"  9 .ramfunc      {size:08x}  {start:08x}  {load:08x}  00004788  2**2\n"
        f"                  {flags}\n"
    )


def disassembly(*lines: str) -> str:
    """Return the output of objdump -d for a sample at START with these lines."""
    return (
        "\nzephyr.elf:     file format elf32-littlearm\n\n\n"
        "Disassembly of section .ramfunc:\n\n"
        f"{START:08x} <rpi_pico_bootsel_sample>:\n" + "".join(f"{line}\n" for line in lines)
    )


def analyse(symbols: str, sections: str, code: str) -> Sample | None:
    """Run the checks on the outputs of the tools, as the script does for one image."""
    sample = check_bootsel_sample.find_sample(symbols)
    if sample is not None and sample.start is not None:
        check_bootsel_sample.check_section(sample, sections)
        check_bootsel_sample.check_code(sample, code)
    return sample


# A sound sample written by hand: it reads TIMERAWL through a literal and GPIO_HI_IN through a
# mov.w, and keeps a register on the stack.
SOUND = (
    "20000000:\tpush\t{r4, lr}",
    "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
    "20000004:\tldr\tr0, [r3, #40]\t@ 0x28",
    "20000006:\tmov.w\tr2, #3489660928\t@ 0xd0000000",
    "2000000a:\tldr\tr1, [r2, #8]",
    "2000000c:\tpop\t{r4, pc}",
    "2000000e:\tnop",
    "20000010:\t.word\t0x400b0000",
)


def failures(*lines: str, size: int = 0x14) -> list[str]:
    """Return the failures of a sample at START with these lines and this size."""
    sample = analyse(
        f"{START:08x} {size:08x} T rpi_pico_bootsel_sample\n",
        section_table(size),
        disassembly(*lines),
    )
    assert sample is not None
    return sample.failures


def replaced(lines: Sequence[str], old: str, *new: str) -> tuple[str, ...]:
    """Return lines with the one that starts with old replaced by the new lines."""
    matching = [index for index, line in enumerate(lines) if line.startswith(old)]
    assert len(matching) == 1, old
    index = matching[0]
    return (*lines[:index], *new, *lines[index + 1 :])


def unfollowable(where: str) -> str:
    """Return the failure of an access whose address the check cannot follow."""
    return f"condition 4: {where} reads an address that the check cannot follow"


class FixtureTest(unittest.TestCase):
    """The checks on the images of the fixtures."""

    def check_fixture(self, name: str) -> Sample:
        sample = analyse(
            read_fixture(name, "nm.txt"),
            read_fixture(name, "sections.txt"),
            read_fixture(name, "disassembly.txt"),
        )
        assert sample is not None
        return sample

    def test_sound(self) -> None:
        sample = self.check_fixture("sound")
        self.assertEqual(sample.failures, [])
        self.assertEqual(
            check_bootsel_sample.describe(sample),
            "rpi_pico_bootsel_sample at 0x20000000, size 0xb0, in .ramfunc at 0x20000000, "
            f"size 0xb0, loaded from 0x10004670; 58 instructions; {POOL}; {ACCESSES}",
        )

    def test_sound_with_debug_optimisations(self) -> None:
        sample = self.check_fixture("sound_debug")
        self.assertEqual(sample.failures, [])
        self.assertEqual(sample.instructions, 81)
        self.assertEqual(
            sorted(set(sample.accesses)), [0x40030018, 0x4003001C, 0x400B0028, 0xD0000008]
        )

    def test_call_into_flash(self) -> None:
        self.assertEqual(
            self.check_fixture("busy_wait").failures,
            [
                "condition 3: a forbidden instruction: "
                "0x20000060: bl 200000a0 <__z_impl_k_busy_wait_veneer>"
            ],
        )

    def test_constant_in_flash(self) -> None:
        self.assertEqual(
            self.check_fixture("const_table").failures,
            [
                "condition 4: 0x10003ec4 is a flash address (0x200000bc: .word 0x10003ec4)",
                "condition 4: 0x20000032: ldr.w r3, [r9, r3, lsl #2] reads an address that the "
                "check cannot follow",
            ],
        )

    def test_register_outside_the_three_blocks(self) -> None:
        self.assertEqual(
            self.check_fixture("pad_read").failures,
            [
                "condition 4: 0x40040000 is a peripheral address outside IO_QSPI, TIMER0 and the "
                "SIO (0x200000d0: .word 0x40040000)",
                "condition 4: 0x20000042: ldr r2, [r2, #24] reads 0x40040018, a peripheral address "
                "outside IO_QSPI, TIMER0 and the SIO",
            ],
        )


class SymbolTest(unittest.TestCase):
    """Conditions 1 and 5: the symbol of the sample."""

    def test_no_sample(self) -> None:
        self.assertIsNone(
            check_bootsel_sample.find_sample(
                "10001000 00000010 T main\n20000000 T __ramfunc_start\n"
            )
        )

    def test_one_symbol(self) -> None:
        sample = check_bootsel_sample.find_sample(read_fixture("sound", "nm.txt"))
        assert sample is not None
        self.assertEqual((sample.start, sample.end, sample.failures), (START, START + 0xB0, []))

    def test_local_symbol(self) -> None:
        sample = check_bootsel_sample.find_sample("20000000 000000b0 t rpi_pico_bootsel_sample\n")
        assert sample is not None
        self.assertEqual(sample.failures, [])

    def test_two_symbols(self) -> None:
        sample = check_bootsel_sample.find_sample(
            "20000000 000000b0 t rpi_pico_bootsel_sample\n"
            "200000b0 000000b0 t rpi_pico_bootsel_sample\n"
        )
        assert sample is not None
        self.assertEqual(sample.failures, ["condition 1: 2 symbols named rpi_pico_bootsel_sample"])

    def test_clone(self) -> None:
        sample = check_bootsel_sample.find_sample(
            "20000000 000000b0 T rpi_pico_bootsel_sample\n"
            "100004f0 00000040 t rpi_pico_bootsel_sample.part.0\n"
        )
        assert sample is not None
        self.assertEqual(
            sample.failures,
            ["condition 1: clones made by the compiler: rpi_pico_bootsel_sample.part.0"],
        )

    def test_only_a_clone(self) -> None:
        # The image holds the sample under another name: it is checked, not skipped.
        sample = check_bootsel_sample.find_sample(
            "20000000 000000b0 t rpi_pico_bootsel_sample.constprop.0\n"
        )
        assert sample is not None
        self.assertIsNone(sample.start)
        self.assertEqual(
            sample.failures,
            [
                "condition 1: 0 symbols named rpi_pico_bootsel_sample",
                "condition 1: clones made by the compiler: rpi_pico_bootsel_sample.constprop.0",
                "condition 5: no symbol rpi_pico_bootsel_sample",
            ],
        )

    def test_no_size(self) -> None:
        sample = check_bootsel_sample.find_sample("20000000 T rpi_pico_bootsel_sample\n")
        assert sample is not None
        self.assertIsNone(sample.start)
        self.assertEqual(sample.failures, ["condition 1: rpi_pico_bootsel_sample has no size"])


class SectionTest(unittest.TestCase):
    """Condition 2: the section of the sample."""

    def section_failures(self, symbols: str, sections: str) -> list[str]:
        sample = check_bootsel_sample.find_sample(symbols)
        assert sample is not None
        check_bootsel_sample.check_section(sample, sections)
        return sample.failures

    def test_fixture(self) -> None:
        self.assertEqual(
            self.section_failures(
                read_fixture("sound", "nm.txt"), read_fixture("sound", "sections.txt")
            ),
            [],
        )

    def test_sample_in_flash(self) -> None:
        self.assertEqual(
            self.section_failures(
                "100004f0 000000b0 T rpi_pico_bootsel_sample\n",
                read_fixture("sound", "sections.txt"),
            ),
            [
                "condition 2: 0x100004f0 to 0x1000059f is not inside .ramfunc, "
                "0x20000000 to 0x200000af"
            ],
        )

    def test_sample_beyond_the_section(self) -> None:
        self.assertEqual(
            self.section_failures(
                "20000000 000000c0 T rpi_pico_bootsel_sample\n", section_table(0xB0)
            ),
            [
                "condition 2: 0x20000000 to 0x200000bf is not inside .ramfunc, "
                "0x20000000 to 0x200000af"
            ],
        )

    def test_section_outside_sram(self) -> None:
        self.assertEqual(
            self.section_failures(
                "20081f80 000000b0 T rpi_pico_bootsel_sample\n", section_table(0xB0, 0x20081F80)
            ),
            ["condition 2: .ramfunc is not linked in SRAM"],
        )

    def test_section_not_loaded(self) -> None:
        self.assertEqual(
            self.section_failures(
                f"{START:08x} 000000b0 T rpi_pico_bootsel_sample\n",
                section_table(0xB0, flags="ALLOC, READONLY, CODE"),
            ),
            ["condition 2: .ramfunc is not loaded from flash (load address 0x10004000)"],
        )

    def test_section_loaded_from_sram(self) -> None:
        self.assertEqual(
            self.section_failures(
                f"{START:08x} 000000b0 T rpi_pico_bootsel_sample\n",
                section_table(0xB0, load=0x20000000),
            ),
            ["condition 2: .ramfunc is not loaded from flash (load address 0x20000000)"],
        )

    def test_no_section(self) -> None:
        sections = read_fixture("sound", "sections.txt").replace(".ramfunc", ".ramtext ")
        self.assertEqual(
            self.section_failures(read_fixture("sound", "nm.txt"), sections),
            ["condition 2: no section .ramfunc"],
        )


class CodeTest(unittest.TestCase):
    """Conditions 3, 4 and 5 on samples written by hand."""

    def test_sound(self) -> None:
        self.assertEqual(failures(*SOUND), [])

    def test_forbidden_instructions(self) -> None:
        # In place of the nop after the return: the rule holds on every path or none.
        for mnemonic, operands in (
            ("bl", "10001000 <k_busy_wait>"),
            ("bl.w", "10001000 <k_busy_wait>"),
            ("blx", "r3"),
            ("blxns", "r3"),
            ("svc", "0"),
            ("bkpt", "0x0000"),
            ("udf", "#255"),
            ("tbb", "[pc, r3]"),
            ("tbh", "[r2, r3, lsl #1]"),
        ):
            with self.subTest(mnemonic):
                lines = replaced(SOUND, "2000000e:", f"2000000e:\t{mnemonic}\t{operands}")
                self.assertEqual(
                    failures(*lines),
                    [f"condition 3: a forbidden instruction: 0x2000000e: {mnemonic} {operands}"],
                )

    def test_conditional_call(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tldr\tr0, [r3, #40]\t@ 0x28",
            "20000006:\tcmp\tr0, #0",
            "20000008:\tit\teq",
            "2000000a:\tbleq\t10001000 <k_busy_wait>",
            "2000000e:\tpop\t{r4, pc}",
            "20000010:\t.word\t0x400b0000",
        )
        self.assertEqual(
            failures(*lines),
            ["condition 3: a forbidden instruction: 0x2000000a: bleq 10001000 <k_busy_wait>"],
        )

    def test_branch_out_of_the_sample(self) -> None:
        for branch, target in (
            ("b.n", "20000014 <rpi_pico_bootsel_sample+0x14>"),
            ("b.w", "10001000 <k_busy_wait>"),
            ("bne.n", "1fffffe0 <__ramfunc_load_start>"),
            ("cbz", "r0, 20000020 <after_the_sample>"),
        ):
            with self.subTest(branch):
                lines = replaced(SOUND, "2000000e:", f"2000000e:\t{branch}\t{target}")
                self.assertEqual(
                    failures(*lines),
                    [f"condition 3: a branch out of the sample: 0x2000000e: {branch} {target}"],
                )

    def test_branch_inside_the_sample(self) -> None:
        lines = replaced(
            SOUND, "2000000e:", "2000000e:\tb.n\t20000004 <rpi_pico_bootsel_sample+0x4>"
        )
        self.assertEqual(failures(*lines), [])

    def test_returns(self) -> None:
        for instruction in (
            "bx\tlr",
            "pop.w\t{r4, pc}",
            "ldmia.w\tsp!, {r4, pc}",
            "ldr.w\tpc, [sp], #4",
        ):
            with self.subTest(instruction):
                lines = replaced(SOUND, "2000000c:", f"2000000c:\t{instruction}")
                self.assertEqual(failures(*lines), [])

    def test_writes_to_pc(self) -> None:
        for mnemonic, operands in (
            ("bx", "r3"),
            ("mov", "pc, r3"),
            ("ldr", "pc, [r3, #4]"),
            ("ldmia.w", "r3, {r4, pc}"),
        ):
            with self.subTest(mnemonic):
                lines = replaced(SOUND, "2000000c:", f"2000000c:\t{mnemonic}\t{operands}")
                self.assertEqual(
                    failures(*lines),
                    [f"condition 3: a write to pc: 0x2000000c: {mnemonic} {operands}"],
                )

    def test_pc_relative_load_out_of_the_sample(self) -> None:
        lines = replaced(
            SOUND,
            "20000002:",
            "20000002:\tldr\tr3, [pc, #252]\t@ (20000100 <__ramfunc_end+0x4c>)",
        )
        self.assertIn(
            "condition 3: a PC-relative access out of the sample: 0x20000002: ldr r3, [pc, #252]",
            failures(*lines),
        )

    def test_pc_relative_load_without_an_address(self) -> None:
        lines = replaced(SOUND, "20000002:", "20000002:\tldr\tr3, [pc, r1]")
        self.assertIn(
            "condition 3: a PC-relative access without a known address: "
            "0x20000002: ldr r3, [pc, r1]",
            failures(*lines),
        )

    def test_adr_out_of_the_sample(self) -> None:
        lines = replaced(SOUND, "2000000e:", "2000000e:\tadr\tr2, 20000100 <__ramfunc_end+0x4c>")
        self.assertEqual(
            failures(*lines),
            [
                "condition 3: a PC-relative access out of the sample: "
                "0x2000000e: adr r2, 20000100 <__ramfunc_end+0x4c>"
            ],
        )

    def test_word_that_does_not_disassemble(self) -> None:
        lines = replaced(SOUND, "2000000e:", "2000000e:\t.inst.n\t0xdeff")
        self.assertEqual(
            failures(*lines),
            ["condition 3: a word that does not disassemble: 0x2000000e: .inst.n 0xdeff"],
        )

    def test_code_outside_the_sample(self) -> None:
        self.assertEqual(
            failures(*SOUND, "20000014:\tnop", size=0x14),
            ["condition 3: code outside the sample: 0x20000014: nop"],
        )

    def test_empty_disassembly(self) -> None:
        self.assertEqual(
            failures("20000000:\t.word\t0x00000000"),
            ["condition 5: the disassembly holds no instruction"],
        )

    def test_values_that_can_become_addresses(self) -> None:
        outside = "a peripheral address outside IO_QSPI, TIMER0 and the SIO"
        for value, reason in (
            ("0x10003ec4", "a flash address"),
            ("0x20001000", "an SRAM address outside the sample"),
            ("0x40020000", outside),
            ("0xd0020008", outside),
            ("0xe000ed00", outside),
        ):
            with self.subTest(value):
                lines = replaced(SOUND, "20000010:", f"20000010:\t.word\t{value}")
                self.assertIn(
                    f"condition 4: {value} is {reason} (0x20000010: .word {value})",
                    failures(*lines),
                )

    def test_values_that_are_no_addresses(self) -> None:
        # A small number, the sample itself, an alias of IO_QSPI and a value above every region.
        # The word itself passes; the load through it is checked on its own.
        for value in ("0x00000546", "0x20000004", "0x40033000", "0xfffffff0"):
            with self.subTest(value):
                lines = replaced(SOUND, "20000010:", f"20000010:\t.word\t{value}")
                found = [text for text in failures(*lines) if text.endswith(f".word {value})")]
                self.assertEqual(found, [])

    def test_movw_and_movt(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tmovw\tr2, #16384\t@ 0x4000",
            "20000006:\tmovt\tr2, #4096\t@ 0x1000",
            "2000000a:\tldr\tr1, [r2, #8]",
            "2000000c:\tpop\t{r4, pc}",
        )
        self.assertEqual(
            failures(*lines, size=0x10),
            [
                "condition 4: 0x10004000 is a flash address (0x20000006: movt r2, #4096)",
                "condition 4: 0x2000000a: ldr r1, [r2, #8] reads 0x10004008, a flash address",
            ],
        )

    def test_movt_alone(self) -> None:
        lines = replaced(SOUND, "20000006:", "20000006:\tmovt\tr2, #8192\t@ 0x2000")
        self.assertIn(
            "condition 4: 0x20000000 to 0x2000ffff is an SRAM address outside the sample "
            "(0x20000006: movt r2, #8192, a movt alone)",
            failures(*lines),
        )

    def test_mov_and_mvn(self) -> None:
        for line, value in (
            ("20000006:\tmov.w\tr2, #536875008\t@ 0x20001000", "0x20001000"),
            ("20000006:\tmvn.w\tr2, #3758096384\t@ 0xe0000000", "0x1fffffff"),
        ):
            with self.subTest(line):
                self.assertIn(
                    f"condition 4: {value} is ",
                    "\n".join(failures(*replaced(SOUND, "20000006:", line))),
                )


class AccessTest(unittest.TestCase):
    """Condition 4: the addresses of loads and stores."""

    def test_base_derived_by_addition(self) -> None:
        # An address that no constant shows: IO_QSPI plus 0x10000 is PADS_QSPI.
        lines = [
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tadd.w\tr3, r3, #65536\t@ 0x10000",
            "20000008:\tldr\tr0, [r3, #24]",
            "2000000a:\tnop",
            "2000000c:\tpop\t{r4, pc}",
            "2000000e:\tnop",
            "20000010:\t.word\t0x40030000",
        ]
        self.assertEqual(
            failures(*lines),
            [
                "condition 4: 0x20000008: ldr r0, [r3, #24] reads 0x40040018, a peripheral "
                "address outside IO_QSPI, TIMER0 and the SIO"
            ],
        )
        # IO_QSPI plus 0x80000 is TIMER0, which the sample may read.
        lines[2] = "20000004:\tadd.w\tr3, r3, #524288\t@ 0x80000"
        lines[3] = "20000008:\tldr\tr0, [r3, #40]\t@ 0x28"
        self.assertEqual(failures(*lines), [])

    def test_base_through_the_stack(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tstr\tr3, [sp, #4]",
            "20000006:\tmovs\tr3, #0",
            "20000008:\tldr\tr2, [sp, #4]",
            "2000000a:\tldr\tr0, [r2, #24]",
            "2000000c:\tpop\t{r4, pc}",
            "2000000e:\tnop",
            "20000010:\t.word\t0x40030000",
        )
        self.assertEqual(failures(*lines), [])
        # A store to the same slot replaces the base.
        stored = replaced(lines, "20000006:", "20000006:\tstr\tr3, [sp, #4]")
        self.assertEqual(failures(*stored), [])
        unknown = replaced(lines, "20000006:", "20000006:\tstr\tr1, [sp, #4]")
        self.assertEqual(failures(*unknown), [unfollowable("0x2000000a: ldr r0, [r2, #24]")])

    def test_registers_kept_by_push_and_pop(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr4, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tpush\t{r4}",
            "20000006:\tmovs\tr4, #0",
            "20000008:\tpop\t{r3}",
            "2000000a:\tldr\tr0, [r3, #40]\t@ 0x28",
            "2000000c:\tpop\t{r4, pc}",
            "2000000e:\tnop",
            "20000010:\t.word\t0x400b0000",
        )
        self.assertEqual(failures(*lines), [])

    def test_store_into_the_sample(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr2, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tstr\tr1, [r2, #8]",
            "20000006:\tpop\t{r4, pc}",
            "20000008:\tnop",
            "2000000a:\tnop",
            "2000000c:\tnop",
            "2000000e:\tnop",
            "20000010:\t.word\t0x20000000",
        )
        self.assertEqual(
            failures(*lines),
            ["condition 4: 0x20000004: str r1, [r2, #8] writes 0x20000008, the sample's own code"],
        )
        # A load from the sample reads code that travels with it.
        loaded = replaced(lines, "20000004:", "20000004:\tldr\tr1, [r2, #8]")
        self.assertEqual(failures(*loaded), [])

    def test_unknown_base(self) -> None:
        lines = replaced(SOUND, "2000000a:", "2000000a:\tldr\tr1, [r0, #8]")
        self.assertEqual(failures(*lines), [unfollowable("0x2000000a: ldr r1, [r0, #8]")])

    def test_index_into_the_stack(self) -> None:
        lines = replaced(SOUND, "2000000a:", "2000000a:\tldr\tr1, [sp, r0]")
        self.assertEqual(failures(*lines), [])

    def test_paths_that_disagree(self) -> None:
        # r3 holds TIMER0 on one path and IO_QSPI on the other: after they meet it is unknown.
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tcmp\tr0, #0",
            "20000004:\tite\teq",
            "20000006:\tmoveq.w\tr3, #1073938432\t@ 0x40030000",
            "2000000a:\tmovne.w\tr3, #1074462720\t@ 0x400b0000",
            "2000000e:\tldr\tr1, [r3, #24]",
            "20000010:\tpop\t{r4, pc}",
        )
        self.assertEqual(failures(*lines), [unfollowable("0x2000000e: ldr r1, [r3, #24]")])

    def test_paths_that_agree(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tmov.w\tr3, #1073938432\t@ 0x40030000",
            "20000006:\tcbz\tr0, 2000000c <rpi_pico_bootsel_sample+0xc>",
            "20000008:\tmov.w\tr3, #1073938432\t@ 0x40030000",
            "2000000c:\tldr\tr1, [r3, #24]",
            "2000000e:\tpop\t{r4, pc}",
        )
        self.assertEqual(failures(*lines, size=0x10), [])

    def test_loop(self) -> None:
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tmov.w\tr3, #1074462720\t@ 0x400b0000",
            "20000006:\tmovs\tr2, #0",
            "20000008:\tldr\tr1, [r3, #40]\t@ 0x28",
            "2000000a:\tadds\tr2, #1",
            "2000000c:\tcmp\tr2, #8",
            "2000000e:\tbne.n\t20000008 <rpi_pico_bootsel_sample+0x8>",
            "20000010:\tpop\t{r4, pc}",
        )
        self.assertEqual(failures(*lines), [])

    def test_unreached_instruction(self) -> None:
        lines = replaced(SOUND, "2000000e:", "2000000e:\tldr\tr1, [r2, #8]")
        self.assertEqual(failures(*lines), [unfollowable("0x2000000e: ldr r1, [r2, #8]")])

    def test_block_transfer_of_the_floating_point_unit(self) -> None:
        lines = replaced(SOUND, "2000000a:", "2000000a:\tvldmia\tr2, {s0-s1}")
        self.assertEqual(failures(*lines), [unfollowable("0x2000000a: vldmia r2, {s0-s1}")])

    def test_store_of_the_floating_point_unit_on_the_stack(self) -> None:
        # vstr overwrites the word that keeps the base, so the base read back is not known.
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tstr\tr3, [sp, #4]",
            "20000006:\tvstr\ts0, [sp, #4]",
            "2000000a:\tldr\tr2, [sp, #4]",
            "2000000c:\tldr\tr0, [r2, #24]",
            "2000000e:\tpop\t{r4, pc}",
            "20000010:\t.word\t0x40030000",
        )
        self.assertEqual(failures(*lines), [unfollowable("0x2000000c: ldr r0, [r2, #24]")])

    def test_single_register_of_the_floating_point_unit(self) -> None:
        # SS_STATUS and SS_CTRL of IO_QSPI, four bytes each.
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr3, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tvldr\ts0, [r3, #24]",
            "20000008:\tvstr\ts0, [r3, #28]",
            "2000000c:\tpop\t{r4, pc}",
            "2000000e:\tnop",
            "20000010:\t.word\t0x40030000",
        )
        self.assertEqual(failures(*lines), [])

    def test_double_register_of_the_floating_point_unit(self) -> None:
        # At the last word of TIMER0 a single register stays inside the block, and a double
        # register, which moves eight bytes, reaches past its end.
        lines = (
            "20000000:\tpush\t{r4, lr}",
            "20000002:\tldr\tr2, [pc, #12]\t@ (20000010 <rpi_pico_bootsel_sample+0x10>)",
            "20000004:\tvstr\ts0, [r2]",
            "20000008:\tpop\t{r4, pc}",
            "2000000a:\tnop",
            "2000000c:\tnop",
            "2000000e:\tnop",
            "20000010:\t.word\t0x400b3ffc",
        )
        self.assertEqual(failures(*lines), [])
        for mnemonic, verb in (("vstr", "writes"), ("vldr", "reads")):
            with self.subTest(mnemonic):
                double = replaced(lines, "20000004:", f"20000004:\t{mnemonic}\td0, [r2]")
                self.assertEqual(
                    failures(*double),
                    [
                        f"condition 4: 0x20000004: {mnemonic} d0, [r2] {verb} 0x400b3ffc, a "
                        "peripheral address outside IO_QSPI, TIMER0 and the SIO"
                    ],
                )


class CommandTest(unittest.TestCase):
    """The script on images whose tools are stand-ins that print the fixtures."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-bootsel-sample-")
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

    def image(self, name: str, fixture: Path | None = None, cache: str | None = None) -> str:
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
        elf.write_text(f"{fixture if fixture is not None else FIXTURES / name}\n", encoding="utf-8")
        return str(elf)

    def fixture_without_sample(self) -> Path:
        """Return a copy of the sound fixture whose image has no sample."""
        fixture = self.root / "fixture-without-sample"
        shutil.copytree(FIXTURES / "sound", fixture)
        nm = (fixture / "nm.txt").read_text(encoding="utf-8")
        (fixture / "nm.txt").write_text(
            "".join(line for line in nm.splitlines(keepends=True) if "bootsel" not in line),
            encoding="utf-8",
        )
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

    def test_sound_images(self) -> None:
        sound = self.image("sound")
        debug = self.image("sound_debug")
        self.assertRun(
            [sound, debug],
            0,
            f"PASS {sound}: rpi_pico_bootsel_sample at 0x20000000, size 0xb0, in .ramfunc at "
            f"0x20000000, size 0xb0, loaded from 0x10004670; 58 instructions; {POOL}; {ACCESSES}",
            f"PASS {debug}: rpi_pico_bootsel_sample at 0x20000000, size 0xcc, in .ramfunc at "
            f"0x20000000, size 0xcc, loaded from 0x10005834; 81 instructions; {POOL}; {ACCESSES}",
            "2 images checked",
        )

    def test_defective_images(self) -> None:
        sound = self.image("sound")
        busy_wait = self.image("busy_wait")
        const_table = self.image("const_table")
        pad_read = self.image("pad_read")
        result = self.run_script(sound, busy_wait, const_table, pad_read)
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        lines = result.stdout.splitlines()
        self.assertEqual(
            [line.split(":")[0] for line in lines if not line.startswith(" ")][:-1],
            [f"PASS {sound}", f"FAIL {busy_wait}", f"FAIL {const_table}", f"FAIL {pad_read}"],
        )
        self.assertIn(
            "  condition 3: a forbidden instruction: "
            "0x20000060: bl 200000a0 <__z_impl_k_busy_wait_veneer>",
            lines,
        )
        self.assertEqual(lines[-1], "3 of 4 images failed")

    def test_images_without_the_sample(self) -> None:
        fixture = self.fixture_without_sample()
        first = self.image("first", fixture)
        second = self.image("second", fixture)
        self.assertRun(
            [first, second],
            1,
            f"SKIP {first}: no rpi_pico_bootsel_sample",
            f"SKIP {second}: no rpi_pico_bootsel_sample",
            "no image checked: no image holds rpi_pico_bootsel_sample, 2 skipped",
        )

    def test_image_without_the_sample_beside_one_with_it(self) -> None:
        skipped = self.image("skipped", self.fixture_without_sample())
        sound = self.image("sound")
        result = self.run_script(skipped, sound)
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(
            result.stdout.splitlines()[0], f"SKIP {skipped}: no rpi_pico_bootsel_sample"
        )
        self.assertEqual(result.stdout.splitlines()[-1], "1 image checked, 1 skipped")

    def test_no_image(self) -> None:
        self.assertRun([], 1, "no image checked: no image holds rpi_pico_bootsel_sample")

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
        elf = self.image("sound", cache=f"CMAKE_NM:FILEPATH={self.tools / 'nm'}\n")
        cache = self.root / "sound" / "CMakeCache.txt"
        self.assertRun(
            [elf], 1, f"FAIL {elf}: {cache} names no CMAKE_OBJDUMP", "1 of 1 image failed"
        )

    def test_failing_tool(self) -> None:
        missing = self.root / "missing"
        elf = self.image("sound", missing)
        result = self.run_script(elf)
        self.assertEqual((result.returncode, result.stderr), (1, ""))
        self.assertTrue(
            result.stdout.startswith(
                f"FAIL {elf}: {self.tools / 'nm'} -S {elf} failed with status 1: "
            ),
            result.stdout,
        )

    def test_usage_error(self) -> None:
        result = self.run_script("--tools", "bin")
        self.assertEqual((result.returncode, result.stdout), (2, ""))
        self.assertIn("unrecognized arguments: --tools", result.stderr)


if __name__ == "__main__":
    unittest.main()
