#!/usr/bin/env python3
"""Tests for tools/release-smoke-check.sh's version check (#4456).

Each case runs the whole script on a stub TaskSmack: a bash script that does what the real binary does for the
smoke check (writes the screenshot TASKSMACK_SCREENSHOT names, saves config.toml in TASKSMACK_CONFIG_DIR, keeping
v0.8.0's settings, and logs the asset lines) and logs the version line the case gives it. So the version check is
tested as release.yml runs it, without a display or a build. Needs bash; registered in CTest on Linux only, as the
script is.
"""

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SMOKE_CHECK = REPO_ROOT / "tools" / "release-smoke-check.sh"
FIXTURE = REPO_ROOT / "tests" / "App" / "fixtures" / "config-v0.8.0.toml"
EXPECTED = FIXTURE.with_name("config-v0.8.0.expected.txt")
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

# What the real binary logs and saves, with the version line from STUB_VERSION_LINE.
STUB = r"""#!/usr/bin/env bash
set -eu
echo "[2026-12-08 10:00:00.000] [info] $STUB_VERSION_LINE"
echo "[2026-12-08 10:00:00.001] [info] Assets directory found: /opt/tasksmack/assets"
echo "[2026-12-08 10:00:00.002] [info] Loaded theme: dracula"
printf 'png' > "${TASKSMACK_SCREENSHOT%%;*}"
config="$TASKSMACK_CONFIG_DIR/config.toml"
mkdir -p "$TASKSMACK_CONFIG_DIR"
if [[ -f "$config" ]]; then
  # Saved in today's format, with the settings v0.8.0's file changed, as the expected list gives them.
  {
    echo "config_version = 7"
    grep -v '^#' "$STUB_EXPECTED" | awk 'NF { if ($1 != s) { print "[" $1 "]"; s = $1 } print $2 " = " $3 }'
  } > "$config"
else
  printf "[theme]\nid = 'dark'\n" > "$config"
fi
"""


class ReleaseSmokeCheckVersionTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.stub = self.tmp / "TaskSmack"
        self.stub.write_text(STUB, encoding="utf-8", newline="\n")
        self.stub.chmod(self.stub.stat().st_mode | stat.S_IXUSR)

    def tearDown(self):
        self._tmp.cleanup()

    def smoke_check(self, version_line: str, version: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [BASH, str(SMOKE_CHECK), "stub", str(self.stub), str(self.tmp / "run"), str(FIXTURE), version],
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "STUB_VERSION_LINE": version_line, "STUB_EXPECTED": str(EXPECTED)},
            timeout=120,
        )

    def test_the_release_version_passes(self):
        result = self.smoke_check("TaskSmack v1.2.3 (Release build)", "1.2.3")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("TaskSmack v1.2.3 (Release build)", result.stdout)

    def test_a_dev_suffix_fails(self):
        result = self.smoke_check("TaskSmack v1.2.3-dev (Release build)", "1.2.3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("it says 'TaskSmack v1.2.3-dev (Release build)'", result.stderr)

    def test_another_version_fails(self):
        # 11.2.3 contains "1.2.3": the match is the whole version, not a substring of it.
        for logged in ("TaskSmack v11.2.3 (Release build)", "TaskSmack v1.2.34 (Release build)",
                       "TaskSmack v1x2x3 (Release build)"):
            with self.subTest(logged=logged):
                self.assertEqual(self.smoke_check(logged, "1.2.3").returncode, 1)

    def test_a_debug_build_fails(self):
        result = self.smoke_check("TaskSmack v1.2.3 (Debug build)", "1.2.3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("(Debug build)", result.stderr)

    def test_no_version_line_fails(self):
        result = self.smoke_check("Starting up", "1.2.3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("nothing of the kind", result.stderr)

    def test_the_version_argument_must_be_x_y_z(self):
        for version in ("v1.2.3", "1.2", "1.2.3-dev", ""):
            with self.subTest(version=version):
                result = self.smoke_check("TaskSmack v1.2.3 (Release build)", version)
                self.assertEqual(result.returncode, 2, result.stderr)

    def test_four_arguments_are_refused(self):
        result = subprocess.run(
            [BASH, str(SMOKE_CHECK), "stub", str(self.stub), str(self.tmp / "run"), str(FIXTURE)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("<version>", result.stderr)


if __name__ == "__main__":
    unittest.main()
