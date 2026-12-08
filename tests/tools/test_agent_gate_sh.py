#!/usr/bin/env python3
"""Tests for the agent merge gate in tools/agent/ (#4134, #4512): pr-gate.sh, classify-failure.sh and
cancel-superseded.sh, driven through a fake gh.

The fake gh is a small script put in GH: for each call it finds the first scenario rule whose words all appear in
its arguments, prints that rule's next answer (the last one repeats) and exits with its code, and logs the call.
So a test states what GitHub answers, in order, and then checks what the gate did: whether it merged, reran or
stopped, and with which exit code. Nothing reaches GitHub. Needs bash; registered in tests/CMakeLists.txt as
AgentGateShScript, Linux only.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GATE = ROOT / "tools" / "agent" / "pr-gate.sh"
CLASSIFY = ROOT / "tools" / "agent" / "classify-failure.sh"
CANCEL = ROOT / "tools" / "agent" / "cancel-superseded.sh"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

FAKE_GH = textwrap.dedent(
    """\
    #!/usr/bin/env python3
    import json, os, sys
    args = sys.argv[1:]
    joined = " ".join(args)
    state_path = os.environ["FAKE_GH_STATE"]
    with open(os.environ["FAKE_GH_SCENARIO"], encoding="utf-8") as f:
        rules = json.load(f)
    with open(state_path, encoding="utf-8") as f:
        used = json.load(f)
    with open(os.environ["FAKE_GH_LOG"], "a", encoding="utf-8") as f:
        f.write(json.dumps(args) + "\\n")
    for index, rule in enumerate(rules):
        if all(word in joined for word in rule["match"]):
            n = used.get(str(index), 0)
            answer = rule["answers"][min(n, len(rule["answers"]) - 1)]
            used[str(index)] = n + 1
            with open(state_path, "w", encoding="utf-8") as f:
                json.dump(used, f)
            sys.stdout.write(answer.get("out", ""))
            sys.exit(answer.get("code", 0))
    sys.stderr.write("fake gh: no rule for: " + joined + "\\n")
    sys.exit(99)
    """
)

HEAD = "a" * 40
PR_VIEW_OPEN = "OPEN\tfalse\tfix/thing\t" + HEAD + "\tmain\t3\n"


def ok(out: str = "") -> dict:
    return {"out": out}


def checks(*rows: tuple[str, str]) -> dict:
    """gh pr checks' filtered reply: (bucket, name) rows, each with an Actions job link."""
    lines = [
        f"{bucket}\tCI\t{name}\thttps://github.com/o/r/actions/runs/{100 + i}/job/{900 + i}\n"
        for i, (bucket, name) in enumerate(rows)
    ]
    return {"out": "".join(lines), "code": 8 if any(b == "pending" for b, _ in rows) else 0}


class FakeGhCase(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.dir = Path(self.scratch.name)
        self.gh = self.dir / "gh"
        self.gh.write_text(FAKE_GH, encoding="utf-8")
        self.gh.chmod(0o755)
        self.log = self.dir / "calls.log"
        self.state = self.dir / "agent-state"

    def tearDown(self):
        self.scratch.cleanup()

    def run_tool(self, tool: Path, rules: list[dict], *args: str, stdin: str | None = None) -> subprocess.CompletedProcess:
        (self.dir / "scenario.json").write_text(json.dumps(rules), encoding="utf-8")
        (self.dir / "used.json").write_text("{}", encoding="utf-8")
        self.log.write_text("", encoding="utf-8")
        env = dict(os.environ)
        env.update(
            GH=str(self.gh),
            FAKE_GH_SCENARIO=str(self.dir / "scenario.json"),
            FAKE_GH_STATE=str(self.dir / "used.json"),
            FAKE_GH_LOG=str(self.log),
            TASKSMACK_AGENT_STATE=str(self.state),
            TASKSMACK_AGENT_RETRY_SLEEP="0",
        )
        return subprocess.run([BASH, str(tool), *args], capture_output=True, text=True, env=env, input=stdin, timeout=60)

    def calls(self) -> list[list[str]]:
        return [json.loads(line) for line in self.log.read_text(encoding="utf-8").splitlines() if line]

    def called(self, *words: str) -> bool:
        return any(all(word in " ".join(call) for word in words) for call in self.calls())


class PrGateTests(FakeGhCase):
    def gate(self, rules: list[dict], *args: str) -> subprocess.CompletedProcess:
        return self.run_tool(GATE, rules, "--repo", "o/r", "--interval", "0", "--timeout", "1", *args)

    def rules(self, check_answers: list[dict], *, threads: str = "0", mergeable: str = "MERGEABLE", log: str = "") -> list[dict]:
        return [
            {"match": ["pr view", "headRefOid", "--jq .headRefOid"], "answers": [ok(HEAD + "\n")]},
            {"match": ["pr view", "mergeable"], "answers": [ok(mergeable + "\n")]},
            {"match": ["pr view"], "answers": [ok(PR_VIEW_OPEN)]},
            {"match": ["pr checks"], "answers": check_answers},
            {"match": ["run view"], "answers": [ok(log)]},
            {"match": ["run rerun"], "answers": [ok()]},
            {"match": ["api graphql"], "answers": [ok(threads + "\n")]},
            {"match": ["pr merge"], "answers": [ok()]},
        ]

    def test_green_with_no_threads_queues_the_merge(self):
        result = self.gate(self.rules([checks(("pass", "build"), ("skipping", "docs"))]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("pr merge", "4900", "--auto", "--squash"))
        self.assertFalse(any("--admin" in call for call in self.calls()))

    def test_no_merge_only_reports(self):
        result = self.gate(self.rules([checks(("pass", "build"))]), "--no-merge", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ready", result.stdout)
        self.assertFalse(self.called("pr merge"))

    def test_it_waits_for_pending_checks(self):
        answers = [checks(("pending", "build")), checks(("pending", "build")), checks(("pass", "build"))]
        result = self.gate(self.rules(answers), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sum("checks" in call for call in self.calls()), 3)
        self.assertTrue(self.called("pr merge"))

    def test_no_checks_yet_is_pending_not_green(self):
        result = self.run_tool(GATE, self.rules([{"out": "", "code": 1}]), "--repo", "o/r", "--interval", "0", "--timeout", "0", "4900")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_a_real_failure_stops_without_a_rerun(self):
        log = "build\tTest\t2026-12-08T10:00:00Z [  FAILED  ] SensorHomesTest.Places\n"
        result = self.gate(self.rules([checks(("pass", "lint"), ("fail", "build"))], log=log), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("SensorHomesTest", result.stderr)
        self.assertFalse(self.called("run rerun"))
        self.assertFalse(self.called("pr merge"))

    def test_an_infrastructure_failure_is_rerun_then_merged(self):
        log = "arm64\tSetup\t2026-12-08T10:00:00Z ##[error]The runner has received a shutdown signal.\n"
        answers = [checks(("fail", "arm64")), checks(("pending", "arm64")), checks(("pass", "arm64"))]
        result = self.gate(self.rules(answers, log=log), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run rerun", "100", "--failed"))
        self.assertTrue(self.called("pr merge"))

    def test_reruns_stop_at_the_limit(self):
        log = "x\ty\t2026-12-08T10:00:00Z Could not resolve host: github.com\n"
        result = self.gate(self.rules([checks(("fail", "build"))], log=log), "--max-reruns", "2", "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("after 2 reruns", result.stderr)
        self.assertEqual(sum("rerun" in call for call in self.calls()), 2)
        self.assertFalse(self.called("pr merge"))

    def test_one_real_failure_among_flakes_reruns_nothing(self):
        def failing(i: int) -> str:
            return f"https://github.com/o/r/actions/runs/{100 + i}/job/{900 + i}"
        rows = {"out": f"fail\tCI\tarm64\t{failing(0)}\nfail\tCI\tbuild\t{failing(1)}\n", "code": 1}
        rules = self.rules([rows])
        rules[4] = {"match": ["run view"], "answers": [ok("x\tSetup\tt No space left on device\n"), ok("x\tBuild\tt src/a.cpp:1:2: error: boom\n")]}
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 1)
        self.assertFalse(self.called("run rerun"))

    def test_unresolved_threads_block_the_merge(self):
        result = self.gate(self.rules([checks(("pass", "build"))], threads="2"), "4900")
        self.assertEqual(result.returncode, 4)
        self.assertIn("2 unresolved", result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_a_conflict_blocks_the_merge(self):
        result = self.gate(self.rules([checks(("pass", "build"))], mergeable="CONFLICTING"), "4900")
        self.assertEqual(result.returncode, 5)
        self.assertFalse(self.called("pr merge"))

    def test_it_refuses_what_it_must_not_gate(self):
        cases = {
            "CLOSED\tfalse\tfix/x\t" + HEAD + "\tmain\t3\n": "not open",
            "OPEN\ttrue\tfix/x\t" + HEAD + "\tmain\t3\n": "draft",
            "OPEN\tfalse\tmain\t" + HEAD + "\trelease/0.11\t3\n": "never gate main",
            "OPEN\tfalse\trelease/0.11\t" + HEAD + "\tmain\t3\n": "never gate main",
            "OPEN\tfalse\tfix/x\t" + HEAD + "\tmain\t0\n": "empty branch",
        }
        for view, message in cases.items():
            with self.subTest(message=message, view=view):
                rules = self.rules([checks(("pass", "build"))])
                rules[2] = {"match": ["pr view"], "answers": [ok(view)]}
                result = self.gate(rules, "4900")
                self.assertEqual(result.returncode, 2)
                self.assertIn(message, result.stderr)
                self.assertFalse(self.called("pr checks"))
                self.assertFalse(self.called("pr merge"))

    def test_one_gate_per_pull_request(self):
        self.state.mkdir(parents=True)
        sleeper = subprocess.Popen(["sleep", "30"])
        try:
            (self.state / "gate-4900.pid").write_text(f"{sleeper.pid}\n", encoding="utf-8")
            result = self.gate(self.rules([checks(("pass", "build"))]), "4900")
            self.assertEqual(result.returncode, 3)
            self.assertIn("already running", result.stderr)
            self.assertFalse(self.called("pr merge"))
        finally:
            sleeper.kill()
            sleeper.wait()

    def test_a_stale_pid_file_is_taken_over_and_removed(self):
        self.state.mkdir(parents=True)
        dead = subprocess.Popen(["true"])
        dead.wait()
        (self.state / "gate-4900.pid").write_text(f"{dead.pid}\n", encoding="utf-8")
        result = self.gate(self.rules([checks(("pass", "build"))]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((self.state / "gate-4900.pid").exists())

    def test_an_api_failure_is_retried_and_never_merges(self):
        rules = self.rules([checks(("pass", "build"))])
        rules[2] = {"match": ["pr view"], "answers": [{"code": 1}, {"code": 1}, ok(PR_VIEW_OPEN)]}
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        rules[6] = {"match": ["api graphql"], "answers": [{"code": 1}]}
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 7)
        self.assertFalse(self.called("pr merge"))

    def test_it_times_out_while_checks_are_pending(self):
        result = self.run_tool(GATE, self.rules([checks(("pending", "build"))]), "--repo", "o/r", "--interval", "0", "--timeout", "0", "4900")
        self.assertEqual(result.returncode, 6)
        self.assertIn("timed out", result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_usage_errors(self):
        for args in ([], ["abc"], ["1", "2"], ["--bogus", "1"], ["--max-reruns", "x", "1"]):
            with self.subTest(args=args):
                result = self.run_tool(GATE, [], "--repo", "o/r", *args)
                self.assertEqual(result.returncode, 2)

    def test_the_whole_script_is_read_before_it_runs(self):
        # Editing a running gate must not change what it does: the body is one function, called on the last lines.
        lines = [line for line in GATE.read_text(encoding="utf-8").splitlines() if line.strip()]
        self.assertEqual(lines[-2:], ['main "$@"', "exit"])


class ClassifyFailureTests(FakeGhCase):
    def classify(self, text: str) -> subprocess.CompletedProcess:
        return self.run_tool(CLASSIFY, [], stdin=text)

    def test_infrastructure(self):
        for line in (
            "##[error]The runner has received a shutdown signal.",
            "The hosted runner lost communication with the server.",
            "##[error]The operation was canceled.",
            "curl: (6) Could not resolve host: github.com",
            "E: Failed to fetch http://archive.ubuntu.com/... 503 Service Unavailable",
            "Error: cache hit, but C:\\llvm-cache\\LLVM does not exist",
            "write /home/runner/x: No space left on device",
            "gh: API rate limit exceeded for installation",
        ):
            with self.subTest(line=line):
                result = self.classify(f"job\tstep\t2026-12-08T10:00:00.0Z {line}\n")
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertTrue(result.stdout.startswith("infrastructure: "))

    def test_real(self):
        for line in (
            "[  FAILED  ] LinuxSensorsTest.LinksChipsToTheirComponents",
            "src/Domain/SensorHomes.cpp:12:3: error: no member named 'x'",
            "FAILED: src/CMakeFiles/TaskSmackApp.dir/a.cpp.o",
            "95% tests passed, 3 tests failed out of 60",
            "FAIL: test_it_waits (test_agent_gate_sh.PrGateTests.test_it_waits)",
            "something nobody has seen before",
        ):
            with self.subTest(line=line):
                result = self.classify(f"job\tstep\t2026-12-08T10:00:00.0Z {line}\n")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertTrue(result.stdout.startswith("real: "))

    def test_a_real_failure_wins_over_a_flake(self):
        text = "a\tb\tt Could not resolve host: x\na\tb\tt [  FAILED  ] Foo.Bar\n"
        result = self.classify(text)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Foo.Bar", result.stdout)

    def test_a_log_file_argument(self):
        path = self.dir / "job.log"
        path.write_text("The operation was canceled.\n", encoding="utf-8")
        self.assertEqual(self.run_tool(CLASSIFY, [], str(path)).returncode, 0)
        self.assertEqual(self.run_tool(CLASSIFY, [], str(self.dir / "missing.log")).returncode, 2)


class CancelSupersededTests(FakeGhCase):
    def rules(self) -> list[dict]:
        old = "b" * 40
        runs = f"11\t{HEAD}\tCI\n12\t{old}\tCI\n13\t{old}\tCodeQL\n"
        return [
            {"match": ["pr view"], "answers": [ok(f"fix/thing\t{HEAD}\n")]},
            {"match": ["run list", "--branch fix/thing"], "answers": [ok(runs)]},
            {"match": ["run cancel"], "answers": [ok()]},
        ]

    def test_only_the_old_commits_runs_are_cancelled(self):
        result = self.run_tool(CANCEL, self.rules(), "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run cancel", "12"))
        self.assertTrue(self.called("run cancel", "13"))
        self.assertFalse(self.called("run cancel", "11"))
        self.assertIn("2 superseded run(s)", result.stdout)

    def test_dry_run_cancels_nothing(self):
        result = self.run_tool(CANCEL, self.rules(), "--dry-run", "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("run cancel"))
        self.assertIn("would cancel CI run 12", result.stdout)


if __name__ == "__main__":
    if not shutil.which(BASH) and not Path(BASH).exists():
        print("bash not found; skipping", file=sys.stderr)
        sys.exit(0)
    unittest.main()
