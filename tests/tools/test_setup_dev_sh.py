#!/usr/bin/env python3
"""Tests for tools/setup-dev.sh's virtual environment guard (#2351).

A checkout shared between Windows and WSL can hold the Windows venv setup-dev.ps1 creates. Linux
setup must stop before `python -m venv` rewrites that venv's pyvenv.cfg (warn only under
--dry-run), and still create a missing venv or reuse a Linux one. The script is sourced, so nothing
is installed, and python3.15 is a shell function that records its arguments. Needs bash; registered
in CTest only where bash is available.
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SETUP_SH = REPO_ROOT / "tools" / "setup-dev.sh"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

WINDOWS_CFG = "home = C:\\Python314\nversion = 3.14.7\nexecutable = C:\\Python314\\python.exe\n"

# Stands in for python3.15: logs its arguments, and for `-m venv DIR` writes a Linux venv as the
# real one would, pyvenv.cfg included.
STUB = r"""
python3.15() {
    printf '%s\n' "$*" >>"$STUB_LOG"
    if [[ "$1" == "-m" && "$2" == "venv" ]]; then
        mkdir -p "$3/bin"
        : >"$3/bin/python"
        printf 'home = /usr/bin\n' >"$3/pyvenv.cfg"
    fi
}
"""


def run_create_venv(venv, log, *args):
    """Sources setup-dev.sh with *args, then runs create_venv on venv."""
    script = f'p=$1; shift; source "$p" "$@"; {STUB} create_venv "$VENV_DIR"'
    env = dict(os.environ, VENV_DIR=venv.as_posix(), STUB_LOG=log.as_posix())
    return subprocess.run(
        [BASH, "-c", script, "test", SETUP_SH.as_posix(), *args],
        capture_output=True,
        text=True,
        check=False,
        env=env,
    )


class SetupDevVenvTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.venv = self.root / ".venv"
        self.log = self.root / "python.log"

    def tearDown(self):
        self._tmp.cleanup()

    def make_windows_venv(self):
        (self.venv / "Scripts").mkdir(parents=True)
        (self.venv / "Scripts" / "python.exe").write_bytes(b"MZ")
        (self.venv / "pyvenv.cfg").write_text(WINDOWS_CFG, encoding="utf-8", newline="")

    def python_calls(self):
        return self.log.read_text(encoding="utf-8").splitlines() if self.log.exists() else []

    def test_windows_venv_stops_untouched(self):
        self.make_windows_venv()
        result = run_create_venv(self.venv, self.log)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("has no bin/python (a Windows venv from setup-dev.ps1?)", result.stderr)
        self.assertIn("Remove or rename it, then rerun this script.", result.stderr)
        self.assertEqual(self.python_calls(), [])
        self.assertEqual((self.venv / "pyvenv.cfg").read_text(encoding="utf-8", newline=""), WINDOWS_CFG)
        self.assertFalse((self.venv / "bin").exists())

    def test_windows_venv_dry_run_warns(self):
        self.make_windows_venv()
        result = run_create_venv(self.venv, self.log, "--dry-run")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("WARNING:", result.stderr)
        self.assertIn("a real run would stop here", result.stderr)
        self.assertIn("[dry-run] python3.15 -m venv", result.stdout)
        self.assertEqual(self.python_calls(), [])
        self.assertEqual((self.venv / "pyvenv.cfg").read_text(encoding="utf-8", newline=""), WINDOWS_CFG)

    def test_missing_venv_is_created(self):
        result = run_create_venv(self.venv, self.log)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.python_calls(), [f"-m venv {self.venv.as_posix()}"])
        self.assertTrue((self.venv / "bin" / "python").exists())
        self.assertNotIn("Using existing", result.stdout)

    def test_linux_venv_is_reused(self):
        (self.venv / "bin").mkdir(parents=True)
        (self.venv / "bin" / "python").write_bytes(b"")
        result = run_create_venv(self.venv, self.log)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Using existing virtual environment", result.stdout)
        self.assertEqual(self.python_calls(), [f"-m venv {self.venv.as_posix()}"])

    def test_mixed_venv_is_treated_as_linux(self):
        # Both interpreters: a Linux venv over a Windows one; setup-dev.sh keeps using bin/python
        self.make_windows_venv()
        (self.venv / "bin").mkdir()
        (self.venv / "bin" / "python").write_bytes(b"")
        result = run_create_venv(self.venv, self.log)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Using existing virtual environment", result.stdout)


class SetupDevAlternativesTests(unittest.TestCase):
    """#4704: the unversioned LLVM names are registered at the version's own priority and put back to automatic."""

    def register(self, before=""):
        script = f'p=$1; shift; source "$p" "$@"; {before} register_alternative clang'
        result = subprocess.run(
            [BASH, "-c", script, "test", SETUP_SH.as_posix(), "--dry-run"],
            capture_output=True, text=True, check=False, timeout=60,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_the_priority_is_the_version_times_ten_and_the_group_goes_back_to_auto(self):
        out = self.register()
        self.assertIn("[dry-run] sudo update-alternatives --install /usr/bin/clang clang /usr/bin/clang-23 230", out)
        self.assertIn("[dry-run] sudo update-alternatives --auto clang", out)
        self.assertNotIn(" 100\n", out, "never the fixed 100 a distribution's 220 outranked")

    def test_another_llvm_version_gets_its_own_priority(self):
        out = self.register("LLVM_VERSION=24;")  # the next pinned LLVM: its own priority, no edit to the number
        self.assertIn("/usr/bin/clang-24 240", out)


@unittest.skipUnless(shutil.which("apt-get") and shutil.which("dpkg"), "needs apt, which reads the source files")
class SetupDevAptSourceTests(unittest.TestCase):
    """#5370: apt refuses two files for one repository with different keys, so another file's entry is reused."""

    SUITE = "llvm-toolchain-resolute-23"
    LINE = f"deb [signed-by=/etc/apt/keyrings/x.gpg] https://apt.llvm.org/resolute/ {SUITE} main\n"

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.apt = Path(self._tmp.name)
        self.dir = self.apt / "sources.list.d"
        self.dir.mkdir()
        # No downloaded indexes, as on a new machine: what this one has must not decide the result
        (self.apt / "lists" / "partial").mkdir(parents=True)
        self.config = self.apt / "test.conf"
        self.config.write_text(f'Dir::State::lists "{(self.apt / "lists").as_posix()}";\n', encoding="utf-8")

    def tearDown(self):
        self._tmp.cleanup()

    def reuse(self, **files):
        for name, text in files.items():
            (self.dir / name.replace("__", ".")).write_text(text, encoding="utf-8", newline="")
        script = (
            'source "$1"; sudo() { "$@"; }; APT_DIR="$2"; '
            f"if reuse_apt_source apt.llvm.org {self.SUITE} llvm.list; then echo REUSED; else echo ADD; fi"
        )
        # No arguments of its own for the sourced script: they would be read as options
        script = 'f=$1; d=$2; set --; ' + script.replace('"$1"', '"$f"').replace('"$2"', '"$d"')
        result = subprocess.run(
            [BASH, "-c", script, "test", SETUP_SH.as_posix(), self.apt.as_posix()],
            capture_output=True, text=True, check=False, timeout=60,
            env=dict(os.environ, APT_CONFIG=self.config.as_posix()),
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout.splitlines()[-1]

    def test_a_duplicate_from_an_earlier_run_is_dropped_and_the_other_kept(self):
        self.assertEqual(self.reuse(**{"llvm-23__list": self.LINE, "llvm__list": self.LINE}), "REUSED")
        self.assertTrue((self.dir / "llvm-23.list").exists())
        self.assertFalse((self.dir / "llvm.list").exists())

    def test_only_its_own_file_is_refreshed(self):
        self.assertEqual(self.reuse(llvm__list=self.LINE), "ADD")
        self.assertTrue((self.dir / "llvm.list").exists())

    def test_no_sources(self):
        self.assertEqual(self.reuse(), "ADD")

    def test_another_suite_or_a_commented_line_does_not_count(self):
        other = self.LINE.replace("-23 ", "-22 ")
        self.assertEqual(self.reuse(a__list=other, b__list="# " + self.LINE), "ADD")

    def test_a_deb822_file_counts_unless_disabled(self):
        text = f"Types: deb\nURIs: https://apt.llvm.org/resolute/\nSuites: {self.SUITE}\nComponents: main\n"
        self.assertEqual(self.reuse(x__sources="Enabled: no\n" + text), "ADD")
        self.assertEqual(self.reuse(x__sources=text), "REUSED")

    def test_the_main_sources_list_counts(self):
        (self.apt / "sources.list").write_text(self.LINE, encoding="utf-8", newline="")
        self.assertEqual(self.reuse(llvm__list=self.LINE), "REUSED")
        self.assertFalse((self.dir / "llvm.list").exists())

    def test_an_entry_without_this_architecture_does_not_count(self):
        native = subprocess.run(["dpkg", "--print-architecture"], capture_output=True, text=True, check=True).stdout.strip()
        other = "arm64" if native != "arm64" else "amd64"
        text = f"Types: deb\nURIs: https://apt.llvm.org/resolute/\nSuites: {self.SUITE}\nComponents: main\n"

        def line(option):
            return self.LINE.replace("deb [", f"deb [{option} ", 1)

        for name, entry, expected in (
            ("a__list", line(f"arch={other}"), "ADD"),
            ("a__list", line(f"arch-={native}"), "ADD"),
            ("a__list", line(f"arch={other},{native}"), "REUSED"),
            ("b__sources", text + f"Architectures: {other}\n", "ADD"),
            ("b__sources", text + f"Architectures-Remove: {native}\n", "ADD"),
            ("b__sources", text + f"Architectures: {other}\n {native}\n", "REUSED"),
        ):
            with self.subTest(entry=entry):
                self.assertEqual(self.reuse(**{"a__list": "", "b__sources": "", "llvm__list": self.LINE, name: entry}), expected)
                self.assertEqual((self.dir / "llvm.list").exists(), expected == "ADD")

    def test_other_files_that_conflict_do_not_stop_the_lookup(self):
        other_key = self.LINE.replace("x.gpg", "y.gpg")
        self.assertEqual(self.reuse(a__list=self.LINE, b__list=other_key), "REUSED")

    def test_a_source_packages_only_entry_does_not_count(self):
        text = f"Types: deb-src\nURIs: https://apt.llvm.org/resolute/\nSuites: {self.SUITE}\nComponents: main\n"
        only_source = {"a__list": self.LINE.replace("deb ", "deb-src ", 1), "b__sources": text}
        self.assertEqual(self.reuse(llvm__list=self.LINE, **only_source), "ADD")
        self.assertTrue((self.dir / "llvm.list").exists())
        self.assertEqual(self.reuse(b__sources=text.replace("deb-src", "deb-src deb")), "REUSED")


if __name__ == "__main__":
    unittest.main()
