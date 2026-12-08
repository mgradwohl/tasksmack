#!/usr/bin/env python3
"""Tests for tools/check-guidance-sync.py: the review checklist copies match, CLAUDE.md imports AGENTS.md, and
AGENTS.md links the agent lanes' working rules (#2246, #4134). Each test builds a small tree and runs the script
on it with --root. Registered in tests/CMakeLists.txt as CheckGuidanceSyncScript.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "check-guidance-sync.py"
SKILL_BODY = "# Review\n\n- a rule\n"


class CheckGuidanceSyncTests(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.root = Path(self.scratch.name)
        self.write(".github/skills/code-review/SKILL.md", "---\nname: code-review\n---\n" + SKILL_BODY)
        self.write(".claude/skills/tasksmack-review/SKILL.md", "---\nname: tasksmack-review\n---\n" + SKILL_BODY)
        self.write("CLAUDE.md", "# CLAUDE.md\n\n@AGENTS.md\n")
        self.write("AGENTS.md", "# AGENTS.md\n\nSee [docs/dev/agent-conveyor.md](docs/dev/agent-conveyor.md).\n")
        self.write("docs/dev/agent-conveyor.md", "# The agent conveyor\n")

    def tearDown(self):
        self.scratch.cleanup()

    def write(self, relative: str, text: str) -> None:
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def check(self) -> subprocess.CompletedProcess:
        return subprocess.run([sys.executable, "-I", str(SCRIPT), "--root", str(self.root)], capture_output=True, text=True)

    def test_a_tree_in_sync_passes(self):
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_the_repository_passes(self):
        result = subprocess.run([sys.executable, "-I", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_skill_copy_that_differs_fails(self):
        self.write(".claude/skills/tasksmack-review/SKILL.md", "---\nname: x\n---\n# Review\n\n- another rule\n")
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("body differs", result.stderr)

    def test_claude_md_must_import_agents_md(self):
        self.write("CLAUDE.md", "# CLAUDE.md\n")
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("@AGENTS.md", result.stderr)

    def test_agents_md_must_link_the_conveyor_doc(self):
        self.write("AGENTS.md", "# AGENTS.md\n\nNo link here.\n")
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("no link to docs/dev/agent-conveyor.md", result.stderr)

    def test_the_conveyor_doc_must_exist(self):
        (self.root / "docs/dev/agent-conveyor.md").unlink()
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("agent-conveyor.md: missing", result.stderr)


if __name__ == "__main__":
    unittest.main()
