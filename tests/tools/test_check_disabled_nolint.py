#!/usr/bin/env python3
"""Tests for tools/check-disabled-nolint.py (#4372): a NOLINT naming a check .clang-tidy disables.

Each test writes a small .clang-tidy and source file to a scratch directory and runs the script on
them, as pre-commit does. Registered in tests/CMakeLists.txt as CheckDisabledNolintScript.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "check-disabled-nolint.py"

CLANG_TIDY = textwrap.dedent(
    """\
    ---
    Checks: >
      bugprone-*,
      cppcoreguidelines-*,
      -cppcoreguidelines-pro-type-vararg,
      -cppcoreguidelines-pro-type-reinterpret-cast,
      -readability-magic-numbers,
      -modernize-*,
    WarningsAsErrors: '*'
    """
)


class CheckDisabledNolintTests(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.root = Path(self.scratch.name)
        (self.root / ".clang-tidy").write_text(CLANG_TIDY, encoding="utf-8")

    def tearDown(self):
        self.scratch.cleanup()

    def run_script(self, text: str, *, fix: bool = False) -> tuple[subprocess.CompletedProcess, str]:
        source = self.root / "file.cpp"
        source.write_bytes(text.encode("utf-8"))
        args = [sys.executable, "-I", str(SCRIPT), "--clang-tidy", str(self.root / ".clang-tidy")]
        if fix:
            args.append("--fix")
        result = subprocess.run([*args, str(source)], capture_output=True, text=True, encoding="utf-8")
        return result, source.read_bytes().decode("utf-8")

    def test_a_dead_name_fails_with_its_line(self):
        result, _ = self.run_script("int a;\n// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) - open() is variadic\nopen();\n")
        self.assertEqual(result.returncode, 1)
        self.assertIn("file.cpp:2: names disabled cppcoreguidelines-pro-type-vararg", result.stdout)

    def test_live_names_pass(self):
        text = "// NOLINTNEXTLINE(cppcoreguidelines-owning-memory, bugprone-exception-escape) - reason\nint a;\n"
        result, after = self.run_script(text, fix=True)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(after, text)

    def test_a_glob_disable_is_not_read_as_a_name(self):
        # "-modernize-*" turns a family off, but only exact names are matched: no false positives.
        result, _ = self.run_script("int f(); // NOLINT(modernize-use-trailing-return-type)\n")
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_fix_keeps_the_reason_as_a_plain_comment(self):
        cases = {
            "    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) - POSIX open() is variadic\n": "    // POSIX open() is variadic\n",
            "// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): sockaddr API\n": "// sockaddr API\n",
            "// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) -- dlsym returns void*\n": "// dlsym returns void*\n",
            "// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) — openat() is variadic\n": "// openat() is variadic\n",
            "auto* p = cast(x); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast) - bytes as chars\n": "auto* p = cast(x); // bytes as chars\n",
        }
        for before, expected in cases.items():
            with self.subTest(before=before):
                result, after = self.run_script(before, fix=True)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertEqual(after, expected)

    def test_fix_drops_a_marker_with_no_reason(self):
        text = "int a;\n    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)\nauto* p = cast(x); // NOLINT(readability-magic-numbers)\n"
        result, after = self.run_script(text, fix=True)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(after, "int a;\nauto* p = cast(x);\n")

    def test_fix_keeps_the_live_names(self):
        cases = {
            "// NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast, performance-no-int-to-ptr) - context\n": "// NOLINTNEXTLINE(performance-no-int-to-ptr) - context\n",
            "// NOLINTBEGIN(concurrency-mt-unsafe,cppcoreguidelines-pro-type-vararg)\n": "// NOLINTBEGIN(concurrency-mt-unsafe)\n",
        }
        for before, expected in cases.items():
            with self.subTest(before=before):
                _, after = self.run_script(before, fix=True)
                self.assertEqual(after, expected)

    def test_fix_rewrites_a_begin_and_its_end_alike(self):
        text = textwrap.dedent(
            """\
            // NOLINTBEGIN(readability-magic-numbers) - table constants
            int a = 3;
            // NOLINTEND(readability-magic-numbers)
            // NOLINTBEGIN(concurrency-mt-unsafe, cppcoreguidelines-pro-type-vararg) - startup only
            f();
            // NOLINTEND(concurrency-mt-unsafe, cppcoreguidelines-pro-type-vararg)
            """
        )
        _, after = self.run_script(text, fix=True)
        self.assertEqual(
            after,
            textwrap.dedent(
                """\
                // table constants
                int a = 3;
                // NOLINTBEGIN(concurrency-mt-unsafe) - startup only
                f();
                // NOLINTEND(concurrency-mt-unsafe)
                """
            ),
        )

    def test_a_marker_mid_comment_is_reported_not_rewritten(self):
        text = "int a; // see open(): NOLINT(cppcoreguidelines-pro-type-vararg)\n"
        result, after = self.run_script(text, fix=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("file.cpp:1: NOLINT not at the start of a // comment", result.stdout)
        self.assertEqual(after, text)

    def test_a_marker_inside_a_string_literal_is_data(self):
        for text in (
            'const char* s = "// NOLINT(cppcoreguidelines-pro-type-vararg)";\n',
            'auto s = R"(// NOLINT(cppcoreguidelines-pro-type-vararg))";\n',
            'auto s = R"x(a "quoted" // NOLINT(cppcoreguidelines-pro-type-vararg))x";\n',
        ):
            with self.subTest(text=text):
                _, after = self.run_script(text, fix=True)
                self.assertEqual(after, text)
                result, _ = self.run_script(text)
                self.assertEqual(result.returncode, 0, result.stdout)

    def test_a_comment_after_a_string_with_slashes_is_rewritten(self):
        text = 'auto url = "http://example.com"; // NOLINT(cppcoreguidelines-pro-type-vararg) - why\n'
        _, after = self.run_script(text, fix=True)
        self.assertEqual(after, 'auto url = "http://example.com"; // why\n')

    def test_crlf_lines_keep_their_ending(self):
        _, after = self.run_script("a;\r\n// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg) - why\r\nb;\r\n", fix=True)
        self.assertEqual(after, "a;\r\n// why\r\nb;\r\n")

    def test_the_repository_has_none(self):
        # The cleanup #4372 made, kept: every C++ source in the repo passes.
        repo = SCRIPT.parent.parent
        sources = [p for d in ("src", "tests", "benchmarks") for p in (repo / d).rglob("*") if p.suffix in {".cpp", ".h", ".hpp"}]
        # In batches: Windows caps a command line at 32,767 characters, and the repo has over a thousand sources.
        for start in range(0, len(sources), 200):
            batch = [str(p) for p in sources[start : start + 200]]
            result = subprocess.run([sys.executable, "-I", str(SCRIPT), *batch], capture_output=True, text=True, encoding="utf-8")
            self.assertEqual(result.returncode, 0, result.stdout[:2000])


if __name__ == "__main__":
    unittest.main()
