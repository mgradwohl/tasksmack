#!/usr/bin/env python3
"""Tests for .github/actions/setup-llvm/llvm-debs-backup.sh (#4982): the pinned LLVM release's .debs are kept as a
workflow artifact too, so an Actions cache evicted under quota pressure (#4972) doesn't leave a release unable to
install its LLVM. The script finds the newest unexpired backup a run on main uploaded and, after a cache miss,
restores its .debs; anything else (no backup, no permission, a pull request's upload, a bad archive) leaves the
job as it was without one.

A fake gh stands in for the API: it answers the artifact listing from FAKE_ARTIFACTS through the real jq with the
script's own filter, as gh --jq does, and the download from FAKE_ZIP."""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / ".github" / "actions" / "setup-llvm" / "llvm-debs-backup.sh"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash")
JQ = shutil.which("jq")
KEY = "Linux-llvm-debs-23.1.8-ubuntu24.04-X64-e88af2d06d55-v1"
NOW = 1_765_440_000  # 2025-12-11T08:00:00Z

FAKE_GH = """#!/usr/bin/env python3
import os, subprocess, sys
args = sys.argv[1:]
with open(os.environ["FAKE_LOG"], "a") as log:
    log.write(" ".join(args) + "\\n")
if os.environ.get("FAKE_FAIL") == "list":
    sys.exit("HTTP 403: Resource not accessible by integration")
if os.environ.get("FAKE_FAIL") == "notice":
    sys.stderr.write("A new release of gh is available: 2.90.0\\n")
path = args[1]
if "/zip" in path:
    if os.environ.get("FAKE_FAIL") == "download":
        sys.exit("HTTP 410: artifact expired")
    sys.stdout.buffer.write(open(os.environ["FAKE_ZIP"], "rb").read())
    sys.exit(0)
if path.endswith("/git/ref/heads/main"):
    if os.environ.get("FAKE_FAIL") == "ref":
        sys.exit("HTTP 404: Not Found")
    print(os.environ["FAKE_MAIN_SHA"])
    sys.exit(0)
if "/compare/" in path:
    if os.environ.get("FAKE_FAIL") == "compare":
        sys.exit("HTTP 503: Service Unavailable")
    base, head = path.split("/compare/", 1)[1].split("...")
    assert head == os.environ["FAKE_MAIN_SHA"], head
    print("ahead" if base in os.environ["FAKE_ON_MAIN"].split() else "diverged")
    sys.exit(0)
jq = args[args.index("--jq") + 1]
out = subprocess.run([os.environ["JQ"], "-r", jq], input=os.environ["FAKE_ARTIFACTS"], capture_output=True, text=True)
sys.stdout.write(out.stdout)
sys.exit(out.returncode)
"""


REPO_ID = 1111
MAIN_SHA = "a" * 40  # main's head
ON_MAIN = "b" * 40  # an older commit on main's history
OFF_MAIN = "c" * 40  # a commit main doesn't have: a tag named main, say (#5216)


def artifact(artifact_id, created, branch="main", expired=False, head_repo=REPO_ID, name=f"llvm-debs-backup-{KEY}",
             sha=ON_MAIN):
    return {
        "id": artifact_id,
        "name": name,
        "created_at": created,
        "expired": expired,
        "workflow_run": {"head_branch": branch, "repository_id": REPO_ID, "head_repository_id": head_repo,
                         "head_sha": sha},
    }


@unittest.skipUnless(BASH and JQ, "needs bash and jq")
class BackupTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        self.gh = self.tmp / "gh"
        self.gh.write_text(FAKE_GH)
        self.gh.chmod(0o755)
        self.cache = self.tmp / "llvm-debs"
        self.zip = self.tmp / "backup.zip"
        self.write_zip({"clang-23_1.deb": b"clang", "lld-23_1.deb": b"lld"})

    def write_zip(self, entries):
        with zipfile.ZipFile(self.zip, "w") as z:
            for name, data in entries.items():
                z.writestr(name, data)

    def run_script(self, artifacts, cache_hit="false", fail=""):
        output = self.tmp / "output"
        output.write_text("")
        log = self.tmp / "gh.log"
        log.write_text("")
        env = {
            **os.environ,
            "REPO": "owner/repo",
            "KEY": KEY,
            "CACHE_DIR": str(self.cache),
            "CACHE_HIT": cache_hit,
            "GITHUB_OUTPUT": str(output),
            "RUNNER_TEMP": str(self.tmp),
            "GH": str(self.gh),
            "NOW_EPOCH": str(NOW),
            "JQ": JQ,
            "FAKE_ARTIFACTS": json.dumps({"artifacts": artifacts}),
            "FAKE_ZIP": str(self.zip),
            "FAKE_LOG": str(log),
            "FAKE_FAIL": fail,
            "FAKE_MAIN_SHA": MAIN_SHA,
            "FAKE_ON_MAIN": ON_MAIN,
        }
        result = subprocess.run([BASH, str(SCRIPT)], env=env, capture_output=True, text=True)
        outputs = dict(line.split("=", 1) for line in output.read_text().splitlines())
        return result, outputs, log.read_text()

    def debs(self):
        return sorted(p.name for p in self.cache.glob("*.deb")) if self.cache.exists() else []

    def test_a_miss_restores_the_newest_backup_from_main(self):
        result, out, log = self.run_script([
            artifact(11, "2025-11-01T08:00:00Z"),
            artifact(12, "2025-12-01T08:00:00Z"),
            artifact(13, "2025-12-10T08:00:00Z", branch="ci/some-pr"),  # a pull request's run: never trusted
            artifact(14, "2025-12-09T08:00:00Z", expired=True),
            # A fork's pull request from the fork's own main also reports head_branch main: never trusted.
            artifact(15, "2025-12-10T09:00:00Z", head_repo=2222),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "true", "backup-age-days": "10"})
        self.assertIn("actions/artifacts/12/zip", log)
        self.assertEqual(self.debs(), ["clang-23_1.deb", "lld-23_1.deb"])
        self.assertEqual((self.cache / "clang-23_1.deb").read_bytes(), b"clang")

    def test_a_hit_only_reports_the_backups_age(self):
        result, out, log = self.run_script([artifact(12, "2025-11-11T08:00:00Z")], cache_hit="true")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "30"})
        self.assertNotIn("/zip", log)
        self.assertEqual(self.debs(), [])

    def test_no_backup_is_none(self):
        for artifacts in ([], [artifact(13, "2025-12-10T08:00:00Z", branch="feature")]):
            with self.subTest(artifacts=artifacts):
                result, out, _ = self.run_script(artifacts)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(out, {"restored": "false", "backup-age-days": "none"})

    def test_a_job_that_cant_read_artifacts_goes_on_without_one(self):
        result, out, _ = self.run_script([artifact(12, "2025-12-01T08:00:00Z")], fail="list")
        self.assertEqual(result.returncode, 0, result.stderr)
        # unknown, not none: the cache warm must not take a failed lookup for "no backup" and upload another.
        self.assertEqual(out, {"restored": "false", "backup-age-days": "unknown"})
        self.assertIn("actions: read", result.stdout)

    def test_gh_writing_to_stderr_doesnt_spoil_the_answer(self):
        result, out, log = self.run_script([artifact(12, "2025-12-01T08:00:00Z")], fail="notice")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "true", "backup-age-days": "10"})
        self.assertIn("actions/artifacts/12/zip", log)

    def test_a_newer_backup_from_a_tag_named_main_is_passed_over(self):
        # #5216: a run of a tag named main reports head_branch main too; its commit isn't on main's history.
        result, out, log = self.run_script([
            artifact(12, "2025-12-01T08:00:00Z"),
            artifact(16, "2025-12-10T09:00:00Z", sha=OFF_MAIN),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "true", "backup-age-days": "10"})
        self.assertIn("actions/artifacts/12/zip", log)
        self.assertNotIn("actions/artifacts/16/zip", log)
        self.assertIn("isn't on main's history", result.stdout)

    def test_only_a_backup_off_mains_history_is_none(self):
        result, out, log = self.run_script([artifact(16, "2025-12-10T09:00:00Z", sha=OFF_MAIN)])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "none"})
        self.assertNotIn("/zip", log)
        self.assertEqual(self.debs(), [])

    def test_a_backup_of_mains_head_is_trusted_without_a_compare(self):
        result, out, log = self.run_script([artifact(12, "2025-12-01T08:00:00Z", sha=MAIN_SHA)])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "true", "backup-age-days": "10"})
        self.assertNotIn("/compare/", log)

    def test_a_backup_with_no_commit_is_passed_over(self):
        result, out, _ = self.run_script([artifact(12, "2025-12-01T08:00:00Z", sha=None)])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "none"})

    def test_a_failed_main_lookup_is_unknown(self):
        result, out, log = self.run_script([artifact(12, "2025-12-01T08:00:00Z")], fail="ref")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "unknown"})
        self.assertNotIn("/zip", log)

    def test_a_failed_compare_with_nothing_trusted_is_unknown(self):
        # Copilot on #5244: a compare that fails doesn't show the commit is off main, so it's unknown, not none.
        result, out, log = self.run_script([artifact(12, "2025-12-01T08:00:00Z")], fail="compare")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "unknown"})
        self.assertNotIn("/zip", log)

    def test_a_failed_compare_still_lets_mains_head_be_trusted(self):
        result, out, _ = self.run_script([artifact(16, "2025-12-10T09:00:00Z"), artifact(12, "2025-12-01T08:00:00Z", sha=MAIN_SHA)],
                                         fail="compare")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "true", "backup-age-days": "10"})

    def test_only_a_fork_backup_is_none(self):
        result, out, _ = self.run_script([artifact(15, "2025-12-10T09:00:00Z", head_repo=2222)])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "none"})
        self.assertEqual(self.debs(), [])

    def test_an_unreadable_date_is_unknown(self):
        result, out, _ = self.run_script([artifact(12, "not a date")])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "unknown"})

    def test_a_failed_download_goes_on_without_one(self):
        result, out, _ = self.run_script([artifact(12, "2025-12-01T08:00:00Z")], fail="download")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(out, {"restored": "false", "backup-age-days": "10"})
        self.assertEqual(self.debs(), [])

    def test_an_archive_with_anything_but_top_level_debs_is_refused(self):
        for entries in ({"clang-23_1.deb": b"x", "../evil.deb": b"x"}, {"clang-23_1.deb": b"x", "notes.txt": b"x"}, {}):
            with self.subTest(entries=list(entries)):
                self.write_zip(entries)
                result, out, _ = self.run_script([artifact(12, "2025-12-01T08:00:00Z")])
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(out["restored"], "false")
                self.assertEqual(self.debs(), [])
                self.assertFalse((self.tmp / "evil.deb").exists())


if __name__ == "__main__":
    sys.exit(unittest.main())
