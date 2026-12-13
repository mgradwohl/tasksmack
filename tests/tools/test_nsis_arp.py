#!/usr/bin/env python3
"""Tests for the installer's lines that complete its Installed apps entry (#4455), in cmake/CPackProjectConfig.cmake.in.

CPack's template writes the entry's name, version, publisher and UninstallString. CPACK_NSIS_EXTRA_INSTALL_COMMANDS,
which it puts last in the install section, adds InstallLocation, QuietUninstallString and EstimatedSize. makensis isn't
on every machine, so the lines are read out of the file and run here by a small interpreter of the commands they use;
tools/windows-upgrade-check.ps1 checks the values a real installer wrote.
"""

import re
import shlex
import unittest
from pathlib import Path

CONFIG = Path(__file__).resolve().parents[2] / "cmake" / "CPackProjectConfig.cmake.in"
KEY = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\TaskSmack"
INSTDIR = r"D:\My Apps\TaskSmack"
SIZE_KB = "21345"


def install_lines() -> list[str]:
    """The lines of CPACK_NSIS_EXTRA_INSTALL_COMMANDS's bracket argument, without comments."""
    blocks = re.findall(
        r"CPACK_NSIS_EXTRA_INSTALL_COMMANDS \[=\[\n(.*?)\]=\]\)", CONFIG.read_text(encoding="utf-8"), re.DOTALL
    )
    if len(blocks) != 1:
        raise AssertionError(f"{len(blocks)} CPACK_NSIS_EXTRA_INSTALL_COMMANDS blocks in {CONFIG}, not one")
    return [line.strip() for line in blocks[0].splitlines() if line.strip() and not line.strip().startswith(";")]


def words(line: str) -> list[str]:
    """The line's words as makensis splits them: quoted with " or ', with no escapes."""
    lexer = shlex.shlex(line, posix=True)
    lexer.whitespace_split = True
    lexer.escape = ""
    lexer.commenters = ""
    return list(lexer)


class Run:
    """The lines' effect: the registry values written, and the registers and stack left."""

    def __init__(self) -> None:
        self.registers = {"$0": "zero", "$1": "one", "$2": "two"}
        self.stack: list[str] = []
        self.written: dict[str, tuple[str, str]] = {}
        for line in install_lines():
            self.step(words(line))

    def expand(self, word: str) -> str:
        for name, value in {**self.registers, "$INSTDIR": INSTDIR}.items():
            word = word.replace(name, value)
        return word

    def step(self, line: list[str]) -> None:
        command, *args = line
        if command == "Push":
            self.stack.append(self.expand(args[0]))
        elif command == "Pop":
            self.registers[args[0]] = self.stack.pop()
        elif command == "${GetSize}":
            if [self.expand(args[0]), args[1]] != [INSTDIR, "/S=0K"]:
                raise AssertionError(f"GetSize isn't asked for the install folder's KB: {args}")
            for register, value in zip(args[2:], (SIZE_KB, "40", "3"), strict=True):
                self.registers[register] = value
        elif command in ("WriteRegStr", "WriteRegDWORD"):
            root, key, name, value = args
            if (root, key) != ("SHCTX", KEY):
                raise AssertionError(f"{name} goes to {root}\\{key}, not the template's own key")
            self.written[name] = (command, self.expand(value))
        else:
            raise AssertionError(f"a command this test doesn't know: {line}")


class NsisArpEntryTest(unittest.TestCase):
    def test_the_entry_gets_the_folder_the_silent_command_and_the_size(self) -> None:
        self.assertEqual(
            Run().written,
            {
                "InstallLocation": ("WriteRegStr", INSTDIR),
                "QuietUninstallString": ("WriteRegStr", f'"{INSTDIR}\\Uninstall.exe" /S'),
                "EstimatedSize": ("WriteRegDWORD", SIZE_KB),
            },
        )

    def test_the_registers_and_stack_are_left_as_they_were(self) -> None:
        run = Run()
        self.assertEqual(run.registers, {"$0": "zero", "$1": "one", "$2": "two"})
        self.assertEqual(run.stack, [])

    def test_getsize_is_included(self) -> None:
        self.assertIn("!include FileFunc.nsh", CONFIG.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
