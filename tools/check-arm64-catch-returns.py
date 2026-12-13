#!/usr/bin/env python3
"""
tools/check-arm64-catch-returns.py -- Did clang miscompile a catch block in a Windows ARM64 program (#5047)?

Usage:
    python -I tools/check-arm64-catch-returns.py <program.exe>...

A catch block compiled for Windows ARM64 returns, in x0, the address its function goes on from:

    adrp x0, <target> ; add x0, x0, <target> ; <restore registers> ; ret

clang 23.1.5 and 23.1.7 can load that address before the block's last call when the catch holds a branch. The
call then gets the address as its first argument, and the function goes on at whatever the call left in x0. The
source is correct, so only the generated code shows it.

This finds every such pair in the program's code whose target lies inside a function (a pointer to a function
points at its start), follows x0 along each path from it to a `ret`, and reports the ones where a call comes after
and nothing sets x0 again before the `ret`. Give the fix for each as in src/App/PanelTabs.h: work out beforehand what the catch needs, so it holds no branch.

Exits 0 when there are none, 1 when there are, and 2 when a file isn't an ARM64 PE program or holds no catch
return at all, since then the check proves nothing. Standard library only.
"""

from __future__ import annotations

import argparse
import bisect
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

MACHINE_ARM64 = 0xAA64
PE32_PLUS = 0x20B
EXCEPTION_DIRECTORY = 3
SECTION_EXECUTE = 0x20000000
RET = 0xD65F03C0
MAX_STEPS = 4096  # instructions followed from one address: a catch block's end is a few dozen


class NotArm64Program(Exception):
    """The file isn't one this can check."""


@dataclass
class Section:
    rva: int
    data: bytes
    executable: bool


@dataclass
class Report:
    returns: int = 0
    """Catch returns found, the bad ones included."""
    bad: list[tuple[int, int, int]] = field(default_factory=list)
    """(function, address load, call), each a virtual address."""


def signed(value: int, bits: int) -> int:
    return value - (1 << bits) if value >> (bits - 1) else value


class Program:
    def __init__(self, data: bytes) -> None:
        try:
            self._parse(data)
        except struct.error as error:
            raise NotArm64Program(f"its headers are damaged ({error})") from error

    def _parse(self, data: bytes) -> None:
        if data[:2] != b"MZ":
            raise NotArm64Program("it isn't a Windows program")
        nt = struct.unpack_from("<I", data, 0x3C)[0]
        signature, machine, count = struct.unpack_from("<IHH", data, nt)
        optional_size = struct.unpack_from("<H", data, nt + 20)[0]
        optional = nt + 24
        if signature != 0x4550 or machine != MACHINE_ARM64 or struct.unpack_from("<H", data, optional)[0] != PE32_PLUS:
            raise NotArm64Program("it isn't an ARM64 program")
        self.base = struct.unpack_from("<Q", data, optional + 24)[0]
        self.sections: list[Section] = []
        for index in range(count):
            at = optional + optional_size + index * 40
            virtual_size, rva, raw_size, raw = struct.unpack_from("<IIII", data, at + 8)
            flags = struct.unpack_from("<I", data, at + 36)[0]
            size = min(virtual_size, raw_size)
            self.sections.append(Section(rva, data[raw : raw + size], bool(flags & SECTION_EXECUTE)))
        table, table_size = struct.unpack_from("<II", data, optional + 112 + EXCEPTION_DIRECTORY * 8)
        # .pdata: each function's start, and its length packed in the second word or in the .xdata it points to.
        self.functions: list[tuple[int, int]] = []
        for index in range(table_size // 8):
            start, unwind = self.words(table + index * 8, 2)
            length = (unwind >> 2) & 0x7FF if unwind & 3 else self.words(unwind, 1)[0] & 0x3FFFF
            self.functions.append((start, length * 4))
        self.functions.sort()
        self.starts = [start for start, _ in self.functions]

    def words(self, rva: int, count: int) -> tuple[int, ...]:
        for section in self.sections:
            if section.rva <= rva < section.rva + len(section.data):
                return struct.unpack_from(f"<{count}I", section.data, rva - section.rva)
        raise NotArm64Program("its exception table is damaged")

    def function_at(self, rva: int) -> tuple[int, int] | None:
        index = bisect.bisect_right(self.starts, rva) - 1
        if index < 0:
            return None
        start, length = self.functions[index]
        return (start, length) if rva < start + length else None

    def inside_a_function(self, rva: int) -> bool:
        """Past a function's first instruction, where no pointer to a function points."""
        function = self.function_at(rva)
        return function is not None and rva != function[0]


def sets_x0(word: int) -> bool:
    """Whether @word puts an address back in x0: one computed (adrp), copied (mov) or loaded (ldr, ldp)."""
    if word & 0x9F00001F == 0x90000000 or word & 0xFFE0FFFF == 0xAA0003E0:
        return True
    if word & 0xFFC0001F == 0xF9400000 or word & 0xFFE00C1F == 0xF8400400:  # ldr x0, [xn, #imm] ; ldr x0, [xn], #imm
        return True
    # ldp, at an offset or after either kind of write-back, with x0 as either register
    return word & 0xFE400000 == 0xA8400000 and (word & 0x1F == 0 or (word >> 10) & 0x1F == 0)


def follow(code: tuple[int, ...], start: int) -> tuple[int | None, bool]:
    """Follow x0, set just before instruction @start, along each path to a `ret`.

    Gives the call that loses it on a path where nothing sets x0 again before the `ret`, or None, and whether any path
    reaches a `ret` at all.
    """
    lost: int | None = None
    returns = False
    seen: set[tuple[int, int | None]] = set()
    pending: list[tuple[int, int | None]] = [(start, None)]
    while pending and len(seen) < MAX_STEPS:
        at, call = state = pending.pop()
        if state in seen or not 0 <= at < len(code):
            continue
        seen.add(state)
        word = code[at]
        if word == RET:
            returns = True
            if call is not None:
                lost = call if lost is None else min(lost, call)
            continue
        if word & 0xFC000000 == 0x94000000 or word & 0xFFFFFC1F == 0xD63F0000:  # bl, blr
            call = at if call is None else call
        elif sets_x0(word):
            call = None
        elif word & 0xFC000000 == 0x14000000:  # b
            pending.append((at + signed(word & 0x3FFFFFF, 26), call))
            continue
        elif word & 0xFF000000 == 0x54000000 or word & 0x7E000000 == 0x34000000:  # b.cond, cbz/cbnz
            pending.append((at + signed((word >> 5) & 0x7FFFF, 19), call))
        elif word & 0x7E000000 == 0x36000000:  # tbz/tbnz
            pending.append((at + signed((word >> 5) & 0x3FFF, 14), call))
        pending.append((at + 1, call))
    return lost, returns


def scan(program: Program) -> Report:
    report = Report()
    for section in program.sections:
        if not section.executable:
            continue
        code = struct.unpack_from(f"<{len(section.data) // 4}I", section.data)
        for index in range(len(code) - 1):
            adrp, add = code[index], code[index + 1]
            if adrp & 0x9F00001F != 0x90000000 or add & 0xFFC003FF != 0x91000000:  # adrp x0 ; add x0, x0, #imm
                continue
            rva = section.rva + index * 4
            pages = signed(((adrp >> 5) & 0x7FFFF) << 2 | ((adrp >> 29) & 3), 21)
            # The page is of the virtual address, and the base is 64 KiB aligned, so the RVA's is the same one.
            target = (((rva >> 12) + pages) << 12) + ((add >> 10) & 0xFFF)
            if not program.inside_a_function(target):
                continue
            call, returns = follow(code, index + 2)
            if call is not None:
                function = program.function_at(rva)
                start = function[0] if function is not None else rva
                report.bad.append((program.base + start, program.base + rva, program.base + section.rva + call * 4))
            if returns:
                report.returns += 1
    return report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Find catch blocks clang miscompiled in Windows ARM64 programs (#5047).")
    parser.add_argument("programs", nargs="+", type=Path)
    args = parser.parse_args(argv)
    result = 0
    for path in args.programs:
        try:
            report = scan(Program(path.read_bytes()))
        except (OSError, NotArm64Program) as error:
            print(f"error: {path.name}: {error}", file=sys.stderr)
            return 2
        if report.returns == 0:
            print(f"error: {path.name}: no catch block's return found, so nothing was checked", file=sys.stderr)
            return 2
        print(f"{path.name}: {report.returns} catch returns checked, {len(report.bad)} miscompiled")
        for function, load, call in report.bad:
            print(f"  function 0x{function:X}: the address loaded at 0x{load:X} is lost in the call at 0x{call:X} (#5047)")
            result = 1
    return result


if __name__ == "__main__":
    sys.exit(main())
