#!/usr/bin/env python3
"""Tests for tools/check-linux-guide-deps.sh (#4450): the user guide's apt line for the .tar.gz against the .deb's
Depends.

Each case runs the script on a small guide and a Depends field like dpkg-deb's, and one runs it on the real
docs/guide/user-guide.md against v0.11.1's published Depends. Needs bash; registered in CTest on Linux only, as
release.yml runs the script there.
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools" / "check-linux-guide-deps.sh"
GUIDE = REPO_ROOT / "docs" / "guide" / "user-guide.md"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

# v0.11.1's .deb, as `dpkg-deb -f TaskSmack-0.11.1-Linux.deb Depends` prints it.
V0111_DEPENDS = (
    "libx11-6, libxext6, libgl1, libegl1, libbpf1 (>= 1:0.6.0), libc6 (>= 2.38), libcurl4t64 (>= 7.16.2), "
    "libgcc-s1 (>= 3.0), libglx0, libopengl0, libsystemd0 (>= 240)"
)


class CheckLinuxGuideDepsTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.guide = Path(self._tmp.name) / "user-guide.md"

    def tearDown(self):
        self._tmp.cleanup()

    def write_guide(self, packages: str):
        self.guide.write_text(
            "Some text. On Ubuntu or Debian: `sudo apt install " + packages + "`. On Fedora: `sudo dnf install x`.\n",
            encoding="utf-8",
        )

    def run_script(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run([BASH, str(SCRIPT), *args], capture_output=True, text=True, check=False)

    def test_the_real_guide_matches_v0111s_depends(self):
        result = self.run_script(str(GUIDE), V0111_DEPENDS)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_list_prints_the_guides_packages(self):
        self.write_guide("libfoo1 libbar2")
        result = self.run_script("--list", str(self.guide))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.split(), ["libfoo1", "libbar2"])

    def test_versions_alternatives_and_t64_are_ignored(self):
        self.write_guide("libfoo1 libcurl4 libbar2")
        depends = "libfoo1 (>= 1.0), libcurl4t64 (>= 7.16.2), libbar2 | libbar3, libc6 (>= 2.38), libgcc-s1 (>= 3.0)"
        result = self.run_script(str(self.guide), depends)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_dependency_the_guide_leaves_out_fails(self):
        self.write_guide("libfoo1")
        result = self.run_script(str(self.guide), "libfoo1, libnew9 (>= 2), libc6 (>= 2.38)")
        self.assertEqual(result.returncode, 1)
        self.assertIn("which the guide doesn't list: libnew9", result.stderr)

    def test_a_package_the_deb_no_longer_needs_fails(self):
        self.write_guide("libfoo1 libold1")
        result = self.run_script(str(self.guide), "libfoo1, libc6 (>= 2.38)")
        self.assertEqual(result.returncode, 1)
        self.assertIn("which the .deb doesn't depend on: libold1", result.stderr)

    def test_libc6_in_the_guide_is_extra(self):
        # libc6 and libgcc-s1 are left out of the Depends, so a guide listing one differs.
        self.write_guide("libfoo1 libc6")
        self.assertEqual(self.run_script(str(self.guide), "libfoo1, libc6 (>= 2.38)").returncode, 1)

    def test_a_guide_without_the_line_is_a_usage_error(self):
        self.guide.write_text("No apt line here.\n", encoding="utf-8")
        result = self.run_script(str(self.guide), "libfoo1")
        self.assertEqual(result.returncode, 2)
        self.assertIn("has no 'On Ubuntu or Debian", result.stderr)

    def test_a_depends_of_only_libc_is_a_usage_error(self):
        self.write_guide("libfoo1")
        self.assertEqual(self.run_script(str(self.guide), "libc6 (>= 2.38), libgcc-s1").returncode, 2)

    def test_wrong_arguments_are_a_usage_error(self):
        self.assertEqual(self.run_script().returncode, 2)
        self.assertEqual(self.run_script(str(self.guide)).returncode, 2)


if __name__ == "__main__":
    unittest.main()
