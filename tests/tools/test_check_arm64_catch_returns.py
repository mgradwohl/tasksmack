#!/usr/bin/env python3
"""Tests for tools/check-arm64-catch-returns.py (#5047), on small hand-made ARM64 programs."""

from __future__ import annotations

import contextlib
import importlib.util
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "check-arm64-catch-returns.py"
spec = importlib.util.spec_from_file_location("check_arm64_catch_returns", SCRIPT)
assert spec is not None and spec.loader is not None
tool = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = tool
spec.loader.exec_module(tool)

TEXT = 0x1000
PDATA = 0x2000
NOP = 0xD503201F
RET = 0xD65F03C0
BL = 0x94000000 | 2
BLR_X8 = 0xD63F0100
BODY = 8  # instructions in the function the catch blocks belong to


def load_x0(offset: int) -> list[int]:
    """adrp x0 ; add x0, x0 for TEXT + @offset, in the same page."""
    return [0x90000000, 0x91000000 | (TEXT + offset & 0xFFF) << 10]


def program(catch: list[int], machine: int = 0xAA64) -> bytes:
    """A function of BODY instructions, then a catch block, each with its .pdata entry."""
    code = [NOP] * (BODY - 1) + [RET] + catch
    text = struct.pack(f"<{len(code)}I", *code).ljust(0x200, b"\0")
    pdata = struct.pack("<4I", TEXT, BODY << 2 | 1, TEXT + BODY * 4, len(catch) << 2 | 1).ljust(0x200, b"\0")
    data = bytearray(0x400)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    struct.pack_into("<IHH", data, 0x80, 0x4550, machine, 2)
    struct.pack_into("<H", data, 0x80 + 20, 240)
    optional = 0x80 + 24
    struct.pack_into("<H", data, optional, 0x20B)
    struct.pack_into("<Q", data, optional + 24, 0x140000000)
    struct.pack_into("<II", data, optional + 112 + 3 * 8, PDATA, 16)
    for index, (rva, raw, flags) in enumerate(((TEXT, 0x400, 0x60000020), (PDATA, 0x600, 0x40000040))):
        at = optional + 240 + index * 40
        struct.pack_into("<IIII", data, at + 8, 0x200, rva, 0x200, raw)
        struct.pack_into("<I", data, at + 36, flags)
    return bytes(data) + text + pdata


class ScanTests(unittest.TestCase):
    def scan(self, catch: list[int]) -> tool.Report:
        return tool.scan(tool.Program(program(catch)))

    def test_an_address_loaded_after_the_last_call_is_right(self) -> None:
        report = self.scan([BL, *load_x0(8), NOP, RET])
        self.assertEqual((report.returns, report.bad), (1, []))

    def test_an_address_loaded_before_a_call_is_reported(self) -> None:
        for call in (BL, BLR_X8):
            with self.subTest(call=hex(call)):
                report = self.scan([NOP, *load_x0(8), call, NOP, RET])
                base = 0x140000000 + TEXT + BODY * 4
                self.assertEqual(report.returns, 1)
                self.assertEqual(report.bad, [(base, base + 4, base + 12)])

    def test_a_call_behind_a_branch_is_found_and_one_jumped_over_is_not(self) -> None:
        jump_over = [*load_x0(8), 0x14000000 | 2, BL, RET]
        self.assertEqual(self.scan(jump_over).bad, [])
        for name, branch in (("cbz", 0xB4000000 | 2 << 5), ("b.eq", 0x54000000 | 2 << 5), ("tbz", 0x36000000 | 2 << 5)):
            with self.subTest(branch=name):
                self.assertEqual(len(self.scan([*load_x0(8), branch, RET, BL, RET]).bad), 1)

    def test_an_address_set_again_after_the_call_is_right(self) -> None:
        mov_x19_x0, mov_x0_x19 = 0xAA0003F3, 0xAA1303E0
        for name, catch in (
            ("loaded again", [*load_x0(8), BL, *load_x0(8), RET]),
            ("kept in x19", [*load_x0(8), mov_x19_x0, BL, mov_x0_x19, RET]),
            ("kept on the stack", [*load_x0(8), 0xF90007E0, BL, 0xF94007E0, RET]),  # str, ldr x0, [sp, #8]
            ("popped alone", [*load_x0(8), BL, 0xF84107E0, RET]),  # ldr x0, [sp], #16
            ("popped in a pair", [*load_x0(8), BL, 0xA8C10013, RET]),  # ldp x19, x0, [sp], #16
        ):
            with self.subTest(how=name):
                report = self.scan(catch)
                self.assertEqual(report.bad, [])
                self.assertGreaterEqual(report.returns, 1)

    def test_an_address_lost_again_after_it_is_set_is_reported(self) -> None:
        mov_x0_x19, ldp_x29_x30 = 0xAA1303E0, 0xA8C17BFD
        for name, catch in (
            ("a later call", [*load_x0(8), BL, mov_x0_x19, BL, RET]),
            ("only other registers restored", [*load_x0(8), BL, ldp_x29_x30, RET]),
            ("set again on one path only", [*load_x0(8), BL, 0xB4000000 | 2 << 5, mov_x0_x19, RET]),
        ):
            with self.subTest(how=name):
                self.assertEqual(len(self.scan(catch).bad), 1)

    def test_a_backward_branch_ends(self) -> None:
        self.assertEqual(self.scan([*load_x0(8), 0x14000000 | 0x3FFFFFF, RET]).returns, 0)

    def test_a_pointer_to_a_function_is_not_a_catch_return(self) -> None:
        report = self.scan([*load_x0(0), BL, RET])
        self.assertEqual((report.returns, report.bad), (0, []))


class MainTests(unittest.TestCase):
    def run_main(self, data: bytes) -> tuple[int, str, str]:
        out, err = io.StringIO(), io.StringIO()
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "Program.exe"
            path.write_bytes(data)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                code = tool.main([str(path)])
        return code, out.getvalue(), err.getvalue()

    def test_a_good_program_passes(self) -> None:
        code, out, _ = self.run_main(program([BL, *load_x0(8), RET]))
        self.assertEqual(code, 0)
        self.assertIn("1 catch returns checked, 0 miscompiled", out)

    def test_a_miscompiled_program_fails_and_names_the_place(self) -> None:
        code, out, _ = self.run_main(program([*load_x0(8), BL, RET]))
        self.assertEqual(code, 1)
        self.assertIn("0x140001020", out)

    def test_a_program_with_no_catch_return_proves_nothing(self) -> None:
        code, _, err = self.run_main(program([BL, RET]))
        self.assertEqual(code, 2)
        self.assertIn("nothing was checked", err)

    def test_other_files_are_refused(self) -> None:
        for name, data in (("x64", program([RET], machine=0x8664)), ("text", b"hello"), ("cut short", program([RET])[:0x90])):
            with self.subTest(file=name):
                self.assertEqual(self.run_main(data)[0], 2)


if __name__ == "__main__":
    unittest.main()
