#!/usr/bin/env python3
"""Tests for tools/fetch-previous-linux-release.sh (#4459): which release the Linux upgrade check starts from, and
that its .debs are verified before they're used.

gh and cosign are stubs (the script's GH and COSIGN): the gh stub prints the case's releases for `gh api` and copies
the case's asset files for `gh release download`, and the cosign stub exits with the case's status. Needs bash and
sha256sum; registered in CTest on Linux only, as release.yml runs the script there.
"""

import hashlib
import json
import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools" / "fetch-previous-linux-release.sh"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

# `gh api ... --jq <filter>` prints the releases as the filter would (tab-separated); `gh release download <tag>
# --dir <dir> --pattern <name>...` copies each named file from $STUB_ASSETS/<tag>/ and logs its arguments.
GH_STUB = r"""#!/usr/bin/env bash
set -eu
echo "$*" >> "$STUB_LOG"
if [[ "$1" == "api" ]]; then
  cat "$STUB_RELEASES"
  exit "${STUB_API_STATUS:-0}"
fi
if [[ "$1 $2" == "release download" ]]; then
  tag="$3"; shift 3
  dir=""
  names=()
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --dir) dir="$2"; shift 2 ;;
      --pattern) names+=("$2"); shift 2 ;;
      *) shift ;;
    esac
  done
  for name in "${names[@]}"; do cp "$STUB_ASSETS/$tag/$name" "$dir/$name"; done
  exit 0
fi
exit 3
"""

COSIGN_STUB = """#!/usr/bin/env bash
echo "cosign $*" >> "$STUB_LOG"
exit "${STUB_COSIGN_STATUS:-0}"
"""


def executable(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8", newline="\n")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return path


class FetchPreviousLinuxReleaseTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.gh = executable(self.tmp / "gh", GH_STUB)
        self.cosign = executable(self.tmp / "cosign", COSIGN_STUB)
        self.assets = self.tmp / "assets"
        self.releases = self.tmp / "releases.tsv"
        self.log = self.tmp / "calls.log"
        self.out = self.tmp / "out"
        self.github_output = self.tmp / "github-output.txt"
        self.release_rows: list[str] = []

    def tearDown(self):
        self._tmp.cleanup()

    def add_release(self, tag: str, assets: list[str], draft=False, prerelease=False, sums=True, tamper=None):
        """A release with the named assets, each a small file; SHA256SUMS lists the .debs unless sums is False."""
        self.release_rows.append("\t".join([tag, json.dumps(draft), json.dumps(prerelease), " ".join(assets)]))
        folder = self.assets / tag
        folder.mkdir(parents=True, exist_ok=True)
        lines = []
        for name in assets:
            if name in ("SHA256SUMS", "SHA256SUMS.bundle"):
                continue
            data = f"{tag} {name}".encode()
            (folder / name).write_bytes(data)
            lines.append(f"{hashlib.sha256(data).hexdigest()}  {name}")
        if sums:
            (folder / "SHA256SUMS").write_text("\n".join(lines) + "\n", encoding="utf-8")
            (folder / "SHA256SUMS.bundle").write_text("{}", encoding="utf-8")
        if tamper:
            tamper(folder)

    def run_script(self, version: str, cosign_status=0, api_status=0) -> subprocess.CompletedProcess:
        self.releases.write_text("\n".join(self.release_rows) + "\n", encoding="utf-8")
        env = {
            **os.environ,
            "GH": str(self.gh),
            "COSIGN": str(self.cosign),
            "GITHUB_REPOSITORY": "owner/repo",
            "GITHUB_OUTPUT": str(self.github_output),
            "STUB_RELEASES": str(self.releases),
            "STUB_ASSETS": str(self.assets),
            "STUB_LOG": str(self.log),
            "STUB_COSIGN_STATUS": str(cosign_status),
            "STUB_API_STATUS": str(api_status),
        }
        env.pop("GITHUB_STEP_SUMMARY", None)
        return subprocess.run([BASH, str(SCRIPT), version, str(self.out)], capture_output=True, text=True,
                              check=False, env=env)

    def outputs(self) -> dict[str, str]:
        if not self.github_output.exists():
            return {}
        return dict(line.split("=", 1) for line in self.github_output.read_text(encoding="utf-8").splitlines())

    @staticmethod
    def full(version: str) -> list[str]:
        return [f"TaskSmack-{version}-Linux.deb", f"TaskSmack-{version}-linux-aarch64.deb", "SHA256SUMS",
                "SHA256SUMS.bundle", f"TaskSmack-{version}-win64.exe"]

    def test_the_highest_published_release_below_the_build_is_used(self):
        self.add_release("v0.10.0", self.full("0.10.0"))
        self.add_release("v0.11.1", self.full("0.11.1"))
        self.add_release("v0.11.0", self.full("0.11.0"))
        self.add_release("v0.12.0", self.full("0.12.0"))  # the build itself: never a downgrade or a reinstall
        self.add_release("v0.11.2", self.full("0.11.2"), draft=True)
        self.add_release("v0.11.3", self.full("0.11.3"), prerelease=True)
        self.add_release("v0.11.04", self.full("0.11.04"))  # not a strict vX.Y.Z
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.outputs(), {"found": "true", "tag": "v0.11.1", "version": "0.11.1",
                                          "x64": "TaskSmack-0.11.1-Linux.deb",
                                          "arm64": "TaskSmack-0.11.1-linux-aarch64.deb"})
        self.assertTrue((self.out / "TaskSmack-0.11.1-linux-aarch64.deb").exists())
        self.assertIn("found=true\ntag=v0.11.1\n", (self.out / "previous-release.txt").read_text(encoding="utf-8"))
        calls = self.log.read_text(encoding="utf-8")
        self.assertNotIn("win64.exe", calls.split("release download", 1)[1])
        self.assertIn(r"--certificate-identity-regexp ^https://github\.com/owner/repo/\.github/workflows/"
                      r"release\.yml@refs/tags/v0\.11\.1$", calls)

    def test_a_patch_build_upgrades_from_its_own_line(self):
        # A 0.10.2 build on release/0.10 starts from v0.10.1 even once v0.11.0 is out.
        self.add_release("v0.11.0", self.full("0.11.0"))
        self.add_release("v0.10.1", self.full("0.10.1"))
        self.add_release("v0.9.10", self.full("0.9.10"))
        self.assertEqual(self.run_script("0.10.2").returncode, 0)
        self.assertEqual(self.outputs()["tag"], "v0.10.1")

    def test_versions_compare_as_numbers(self):
        self.add_release("v0.9.0", self.full("0.9.0"))
        self.add_release("v0.10.0", self.full("0.10.0"))
        self.assertEqual(self.run_script("0.11.0").returncode, 0)
        self.assertEqual(self.outputs()["tag"], "v0.10.0")

    def test_one_architecture_missing_is_left_empty(self):
        self.add_release("v0.8.0", ["TaskSmack-0.8.0-Linux.deb", "SHA256SUMS", "SHA256SUMS.bundle"])
        self.assertEqual(self.run_script("0.9.0").returncode, 0)
        self.assertEqual(self.outputs()["x64"], "TaskSmack-0.8.0-Linux.deb")
        self.assertEqual(self.outputs()["arm64"], "")

    def test_no_earlier_release_skips(self):
        self.add_release("v1.0.0", self.full("1.0.0"))
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(self.outputs(), {"found": "false"})
        self.assertIn("::notice::", result.stdout)

    def test_a_release_without_a_deb_skips(self):
        self.add_release("v0.11.1", ["TaskSmack-0.11.1-win64.exe", "SHA256SUMS", "SHA256SUMS.bundle"])
        self.assertEqual(self.run_script("0.12.0").returncode, 0)
        self.assertEqual(self.outputs(), {"found": "false"})

    def test_a_release_without_sums_fails(self):
        self.add_release("v0.11.1", ["TaskSmack-0.11.1-Linux.deb"], sums=False)
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no SHA256SUMS", result.stdout)

    def test_a_bad_signature_fails(self):
        self.add_release("v0.11.1", self.full("0.11.1"))
        result = self.run_script("0.12.0", cosign_status=1)
        self.assertEqual(result.returncode, 1)
        self.assertIn("doesn't verify", result.stdout)
        self.assertNotIn("found=true", self.github_output.read_text(encoding="utf-8") if self.github_output.exists() else "")

    def test_a_deb_that_doesnt_match_its_sum_fails(self):
        def tamper(folder: Path):
            (folder / "TaskSmack-0.11.1-linux-aarch64.deb").write_bytes(b"something else")
        self.add_release("v0.11.1", self.full("0.11.1"), tamper=tamper)
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("TaskSmack-0.11.1-linux-aarch64.deb has SHA-256", result.stdout)

    def test_a_deb_missing_from_sums_fails(self):
        def tamper(folder: Path):
            sums = folder / "SHA256SUMS"
            kept = [line for line in sums.read_text(encoding="utf-8").splitlines() if "Linux.deb" not in line]
            sums.write_text("\n".join(kept) + "\n", encoding="utf-8")
        self.add_release("v0.11.1", self.full("0.11.1"), tamper=tamper)
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("SHA256SUMS has no line for TaskSmack-0.11.1-Linux.deb", result.stdout)

    def test_a_listing_failure_fails(self):
        self.add_release("v0.11.1", self.full("0.11.1"))
        result = self.run_script("0.12.0", api_status=1)
        self.assertEqual(result.returncode, 1)
        self.assertIn("couldn't list", result.stdout)

    def test_bad_arguments_are_refused(self):
        self.assertEqual(self.run_script("v0.12.0").returncode, 1)
        self.assertEqual(self.run_script("0.12").returncode, 1)
        self.out.mkdir()
        (self.out / "leftover").write_text("x", encoding="utf-8")
        result = self.run_script("0.12.0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("isn't empty", result.stdout)
        result = subprocess.run([BASH, str(SCRIPT), "0.12.0"], capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
