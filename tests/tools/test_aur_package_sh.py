#!/usr/bin/env python3
"""Tests for tools/aur-package.sh, which points the AUR package at a release (#3488)."""

import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "aur-package.sh"
PACKAGE = ROOT / "packaging" / "aur"
X64 = "a" * 64
ARM64 = "b" * 64
BASH = os.environ.get("TASKSMACK_TEST_BASH", "bash")


class AurPackageTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.dir = Path(scratch.name)
        for name in ("PKGBUILD", ".SRCINFO"):
            shutil.copy(PACKAGE / name, self.dir / name)
        self.sums = self.dir / "SHA256SUMS"
        self.write_sums("9.8.7")

    def write_sums(self, version: str, extra: str = ""):
        self.sums.write_text(
            f"{'c' * 64}  TaskSmack-{version}-Linux.tar.gz\n"
            f"{X64}  TaskSmack-{version}-Linux.deb\n"
            f"{ARM64}  TaskSmack-{version}-linux-aarch64.deb\n{extra}",
            encoding="utf-8",
        )

    def run_script(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run([BASH, str(SCRIPT), *args], capture_output=True, text=True, timeout=60)

    def read(self, name: str) -> str:
        return (self.dir / name).read_text(encoding="utf-8")

    def test_a_new_version_changes_both_files(self):
        for name, line in (("PKGBUILD", "pkgrel=4"), (".SRCINFO", "\tpkgrel = 4")):
            path = self.dir / name
            path.write_text(re.sub(r"(?m)^\t?pkgrel ?= ?\d+$", line, path.read_text(encoding="utf-8")), encoding="utf-8")
        result = self.run_script("9.8.7", str(self.sums), str(self.dir))
        self.assertEqual(result.returncode, 0, result.stderr)
        for line in ("pkgver=9.8.7", "pkgrel=1", f"sha256sums_x86_64=('{X64}')", f"sha256sums_aarch64=('{ARM64}')"):
            self.assertIn(line, self.read("PKGBUILD").splitlines())
        url = "https://github.com/mgradwohl/tasksmack/releases/download/v9.8.7"
        for line in (
            "\tpkgver = 9.8.7",
            "\tpkgrel = 1",
            "\tprovides = tasksmack=9.8.7",
            f"\tsource_x86_64 = {url}/TaskSmack-9.8.7-Linux.deb",
            f"\tsource_aarch64 = {url}/TaskSmack-9.8.7-linux-aarch64.deb",
            f"\tsha256sums_x86_64 = {X64}",
            f"\tsha256sums_aarch64 = {ARM64}",
        ):
            self.assertIn(line, self.read(".SRCINFO").splitlines())

    def test_the_same_version_keeps_its_pkgrel(self):
        version = re.search(r"(?m)^pkgver=(.+)$", self.read("PKGBUILD")).group(1)
        self.write_sums(version)
        path = self.dir / "PKGBUILD"
        path.write_text(re.sub(r"(?m)^pkgrel=.*$", "pkgrel=3", path.read_text(encoding="utf-8")), encoding="utf-8")
        self.assertEqual(self.run_script(version, str(self.sums), str(self.dir)).returncode, 0)
        self.assertIn("pkgrel=3", self.read("PKGBUILD").splitlines())

    def test_a_missing_or_repeated_checksum_changes_nothing(self):
        before = self.read("PKGBUILD"), self.read(".SRCINFO")
        self.sums.write_text(f"{X64}  TaskSmack-9.8.7-Linux.deb\n", encoding="utf-8")
        self.assertEqual(self.run_script("9.8.7", str(self.sums), str(self.dir)).returncode, 1)
        self.write_sums("9.8.7", extra=f"{'d' * 64}  TaskSmack-9.8.7-Linux.deb\n")
        result = self.run_script("9.8.7", str(self.sums), str(self.dir))
        self.assertEqual(result.returncode, 1)
        self.assertIn("TaskSmack-9.8.7-Linux.deb", result.stderr)
        self.assertEqual((self.read("PKGBUILD"), self.read(".SRCINFO")), before)

    def test_a_bad_version_or_no_arguments_is_a_usage_error(self):
        for args in ((), ("v9.8.7", str(self.sums)), ("9.8", str(self.sums)), ("9.8.7/../x", str(self.sums))):
            with self.subTest(args=args):
                self.assertEqual(self.run_script(*args, *([str(self.dir)] if args else [])).returncode, 2)

    def test_the_committed_files_agree(self):
        build, info = self.read("PKGBUILD"), self.read(".SRCINFO")
        for field in ("pkgver", "pkgrel"):
            value = re.search(rf"(?m)^{field}=(.+)$", build).group(1)
            self.assertIn(f"\t{field} = {value}", info.splitlines())
        for arch in ("x86_64", "aarch64"):
            value = re.search(rf"(?m)^sha256sums_{arch}=\('([0-9a-f]{{64}})'\)$", build).group(1)
            self.assertIn(f"\tsha256sums_{arch} = {value}", info.splitlines())


if __name__ == "__main__":
    unittest.main()
