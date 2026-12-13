#!/usr/bin/env python3
"""Tests for the uninstaller's "Also remove my TaskSmack settings and themes" (#4115), cmake/CPackProjectConfig.cmake.in.

The uninstaller asks TaskSmack.exe to remove the settings (--remove-settings, tested by
tests/Platform/test_WindowsSettingsRemoval.cpp) when the box on its confirm page is ticked, or on a silent uninstall
with /REMOVESETTINGS, and never on an upgrade or a move. The uninstall mark (#3276) is written unless they went. Both
blocks' lines are read out of the file and run here, in their order, by a small interpreter of the commands they use.
"""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_nsis_ifeo_uninstall as ifeo  # noqa: E402
import test_nsis_upgrade as upgrade  # noqa: E402

BEGIN = "; TaskSmack's settings, when asked (#4115): BEGIN"
INSTDIR = r"C:\Program Files\TaskSmack"
EXE = INSTDIR + r"\TaskSmack.exe"
KEY = r"Software\TaskSmack"
SILENT = r'"C:\Temp\Un_A.exe" /S'


def lines() -> list[str]:
    """From the settings block's BEGIN to the uninstall mark's END, without CMake's own lines between the two."""
    text = [line.strip() for line in upgrade.CONFIG.read_text(encoding="utf-8").splitlines()]
    begin = text.index(BEGIN)
    end = text.index("; TaskSmack's settings, when asked (#4115): END")
    mark = [line.strip() for line in upgrade.mark_lines()]
    if text.index(upgrade.MARK_BEGIN) < end:
        raise AssertionError("the settings go first: the mark depends on what became of them")
    return text[begin : end + 1] + mark


class Uninstaller:
    """Runs the lines as NSIS would, and records what they did."""

    def __init__(
        self,
        cmdline: str = SILENT,
        ticked: bool = False,
        trusted: bool = True,
        answer: tuple[str, str] = ("0", ""),
    ) -> None:
        self.registers = {"$0": "zero", "$1": "one", "$2": "two"}
        self.vars = {
            **self.registers,
            "$CMDLINE": cmdline,
            "$INSTDIR": INSTDIR,
            "$TaskSmackRemoveSettings": "1" if ticked else "",
            "$TaskSmackSettingsRemoved": "",
        }
        self.silent = "/S" in cmdline.split()
        self.trusted = trusted
        self.answer = answer
        self.stack: list[str] = []
        self.checked: list[tuple[str, str]] = []
        self.ran: list[str] = []
        self.mark = False
        self.messages: list[str] = []
        self.run()

    def value(self, word: str) -> str:
        for name in sorted(self.vars, key=len, reverse=True):
            word = word.replace(name, self.vars[name])
        return word

    def run(self) -> None:
        program = [words for words in map(ifeo.tokens, lines()) if words]
        labels = {words[0][:-1]: i for i, words in enumerate(program) if len(words) == 1 and words[0].endswith(":")}

        def target(word: str, at: int) -> int:
            if word in ("", "0"):
                return at + 1
            return at + int(word) if word.startswith("+") else labels[word]

        at = 0
        steps = 0
        while at < len(program):
            steps += 1
            if steps > 10000:
                raise AssertionError("the lines don't end")
            op, *args = program[at]
            following = at + 1
            if op.endswith(":") and not args:
                pass
            elif op == "Push":
                self.stack.append(self.value(args[0]))
            elif op == "Pop":
                self.vars[args[0]] = self.stack.pop()
            elif op == "StrCpy" and len(args) == 2:
                self.vars[args[0]] = self.value(args[1])
            elif op == "StrCpy":
                self.vars[args[0]] = self.value(args[1])[int(self.value(args[3])) :][: int(args[2])]
            elif op == "StrCmp":
                same = self.value(args[0]).lower() == self.value(args[1]).lower()
                following = target(args[2] if same else (args[3] if len(args) > 3 else ""), at)
            elif op == "IfSilent":
                following = target(args[0] if self.silent else args[1], at)
            elif op == "IntOp":
                self.vars[args[0]] = str(int(self.value(args[1])) + int(args[3]))
            elif op == "Goto":
                following = labels[args[0]]
            elif op == "Call" and args == ["un.TaskSmackTrustCheck"]:
                mode, path = self.stack.pop(), self.stack.pop()
                self.checked.append((mode, path))
                self.stack.append("1" if self.trusted else "0")
            elif op == "nsExec::ExecToStack":
                self.ran.append(self.value(args[-1]))
                self.stack += [self.answer[1], self.answer[0]]
            # No registry delete is known: TaskSmack.exe does it, through handles a registry link can't redirect.
            elif op == "WriteRegDWORD" and args == ["HKCU", KEY, "Uninstalled", "1"]:
                self.mark = True
            elif op == "DetailPrint":
                pass
            elif op == "MessageBox" and args[-2:] == ["/SD", "IDOK"]:
                self.messages.append(self.value(args[1]))
            else:
                raise AssertionError(f"the interpreter doesn't know {op} {args}")
            at = following
        if self.stack or any(self.vars[name] != was for name, was in self.registers.items()):
            raise AssertionError("the registers and the stack aren't put back")


class RemoveSettingsTest(unittest.TestCase):
    def assert_removed(self, run: Uninstaller) -> None:
        self.assertEqual(run.checked, [("Uninstaller", EXE)], "checked before it runs elevated")
        self.assertEqual(run.ran, [f'"{EXE}" --remove-settings'])
        self.assertFalse(run.mark)
        self.assertEqual(run.messages, [])

    def assert_kept(self, run: Uninstaller, mark: bool) -> None:
        self.assertEqual((run.checked, run.ran), ([], []))
        self.assertEqual(run.mark, mark)

    def test_the_settings_stay_unless_asked(self) -> None:
        self.assert_kept(Uninstaller(), mark=True)
        self.assert_kept(Uninstaller(r'"C:\Temp\Un_A.exe"'), mark=True)

    def test_the_box_removes_them(self) -> None:
        self.assert_removed(Uninstaller(r'"C:\Temp\Un_A.exe"', ticked=True))

    def test_the_switch_removes_them_on_a_silent_uninstall_only(self) -> None:
        self.assert_removed(Uninstaller(SILENT + " /REMOVESETTINGS"))
        self.assert_kept(Uninstaller(r'"C:\Temp\Un_A.exe" /REMOVESETTINGS'), mark=True)

    def test_only_the_whole_switch_counts(self) -> None:
        self.assert_removed(Uninstaller(r'"C:\Temp\Un_A.exe" /REMOVESETTINGS /S'))
        self.assert_removed(Uninstaller(SILENT + r" /REMOVESETTINGS _?=C:\Program Files\TaskSmack"))
        for other in ("/REMOVESETTINGS_BACKUP", "/REMOVESETTINGS=0", "/X/REMOVESETTINGS", "/REMOVESETTING", "REMOVESETTINGS"):
            with self.subTest(other=other):
                self.assert_kept(Uninstaller(f"{SILENT} {other}"), mark=True)

    def test_an_upgrade_or_a_move_never_removes_them(self) -> None:
        for flag in ("/TASKSMACK_UPGRADE", "/TASKSMACK_MOVE"):
            for cmdline in (f"{SILENT} {flag} /REMOVESETTINGS", f"{SILENT} /REMOVESETTINGS {flag}"):
                with self.subTest(cmdline=cmdline):
                    self.assert_kept(Uninstaller(cmdline), mark=False)

    def test_an_exe_others_can_change_is_never_run(self) -> None:
        run = Uninstaller(ticked=True, trusted=False)
        self.assertEqual(run.ran, [])
        self.assertTrue(run.mark, "the settings are still there, so a later install must forget the two")
        self.assertIn("can change it", run.messages[0])

    def test_a_refusal_is_shown_and_the_uninstall_goes_on(self) -> None:
        for answer, shown in ((("1", "TaskSmack is running"), "TaskSmack is running"), (("timeout", ""), "timeout")):
            with self.subTest(answer=answer):
                run = Uninstaller(ticked=True, answer=answer)
                self.assertTrue(run.mark)
                self.assertIn(shown, run.messages[0])


if __name__ == "__main__":
    unittest.main()
