#!/usr/bin/env python3
"""Tests for the agent merge gate in tools/agent/ (#4134, #4512): pr-gate.sh, classify-failure.sh and
cancel-superseded.sh, driven through a fake gh.

The fake gh is a small script put in GH: for each call it finds the first scenario rule whose words all appear in
its arguments, prints that rule's next answer (the last one repeats) and exits with its code, and logs the call.
So a test states what GitHub answers, in order, and then checks what the gate did: whether it merged, reran or
stopped, and with which exit code. An answer given as JSON goes through the caller's own --jq filter with the real
jq, as gh does, so the filters are tested too. Nothing reaches GitHub. Needs bash and jq; registered in
tests/CMakeLists.txt as AgentGateShScript, Linux only.
"""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest import mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GATE = ROOT / "tools" / "agent" / "pr-gate.sh"
CLASSIFY = ROOT / "tools" / "agent" / "classify-failure.sh"
CANCEL = ROOT / "tools" / "agent" / "cancel-superseded.sh"
BASH = os.environ.get("TASKSMACK_TEST_BASH") or shutil.which("bash") or "bash"

FAKE_GH = textwrap.dedent(
    """\
    #!/usr/bin/env python3
    import json, os, subprocess, sys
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
            out = answer.get("out", "")
            if "json" in answer:
                # What GitHub returns, through the caller's own --jq filter, as gh does it.
                raw = json.dumps(answer["json"])
                if "--jq" in args:
                    filt = args[args.index("--jq") + 1]
                    out = subprocess.run(["jq", "-r", filt], input=raw, capture_output=True, text=True, check=True).stdout
                else:
                    out = raw + "\\n"
            sys.stdout.write(out)
            sys.stderr.write(answer.get("err", ""))
            sys.exit(answer.get("code", 0))
    sys.stderr.write("fake gh: no rule for: " + joined + "\\n")
    sys.exit(99)
    """
)

HEAD = "a" * 40
OTHER = "c" * 40
ME = "maintainer"
REQUIRED = ["build"]


def ok(out: str = "") -> dict:
    return {"out": out}


def js(value) -> dict:
    return {"json": value}


def pr(**changes) -> dict:
    """gh pr view's JSON for an open, ready pull request of ME's, with changes."""
    value = {
        "state": "OPEN", "isDraft": False, "headRefName": "fix/thing", "headRefOid": HEAD, "baseRefName": "main",
        "changedFiles": 3, "author": {"login": ME}, "mergeable": "MERGEABLE", "isCrossRepository": False,
    }
    value.update(changes)
    return js(value)


def check(bucket: str, name: str, i: int = 0, *, workflow: str = "CI", started: str = "2026-12-08T10:00:00Z", run: int | None = None) -> dict:
    return {
        "bucket": bucket, "name": name, "workflow": workflow, "startedAt": started,
        "link": f"https://github.com/o/r/actions/runs/{run if run is not None else 100 + i}/job/{900 + i}",
    }


def checks(*rows: tuple[str, str]) -> dict:
    """gh pr checks' JSON: (bucket, name) rows, each an Actions job in its own run."""
    answer = js([check(bucket, name, i) for i, (bucket, name) in enumerate(rows)])
    answer["code"] = 8 if any(b == "pending" for b, _ in rows) else 0
    return answer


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
        env = self.tool_env(rules)
        return subprocess.run([BASH, str(tool), *args], capture_output=True, text=True, env=env, input=stdin, timeout=60)

    def tool_env(self, rules: list[dict]) -> dict[str, str]:
        """The scenario written out, and the environment that has a tool run against it."""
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
        return env

    def calls(self) -> list[list[str]]:
        return [json.loads(line) for line in self.log.read_text(encoding="utf-8").splitlines() if line]

    def called(self, *words: str) -> bool:
        return any(all(word in " ".join(call) for word in words) for call in self.calls())


class PrGateTests(FakeGhCase):
    def gate(self, rules: list[dict], *args: str, timeout: str = "1") -> subprocess.CompletedProcess:
        return self.run_tool(GATE, rules, "--repo", "o/r", "--interval", "0", "--timeout", timeout, *args)

    def rules(self, check_answers: list[dict], *, threads: str = "0", view: dict | None = None, log: str = "",
              holders: list | None = None, merged: str = "MERGED") -> list[dict]:
        rules = [
            {"match": ["pr view", "--json state", "--jq .state"], "answers": [ok(merged + "\n")]},
            {"match": ["pr view"], "answers": [view or pr()]},
            {"match": ["api user"], "answers": [ok(ME + "\n")]},
            {"match": ["rules/branches/main"], "answers": [js([{"type": "required_status_checks", "parameters": {
                "required_status_checks": [{"context": c} for c in REQUIRED]}}, {"type": "deletion"}])]},
            {"match": ["pr checks"], "answers": check_answers},
            {"match": ["run view"], "answers": [ok(log)]},
            {"match": ["run rerun"], "answers": [ok()]},
            {"match": ["api graphql"], "answers": [ok(threads + "\n")]},
            {"match": ["pr list", "merging"], "answers": [js([{"number": n} for n in (holders or [])])]},
            {"match": ["pr edit"], "answers": [ok()]},
            {"match": ["pr merge"], "answers": [ok()]},
        ]
        return rules

    def set_rule(self, rules: list[dict], words: list[str], answers: list[dict]) -> list[dict]:
        for rule in rules:
            if rule["match"] == words:
                rule["answers"] = answers
                return rules
        raise KeyError(words)

    def test_green_with_no_threads_queues_the_merge_for_the_checked_head(self):
        result = self.gate(self.rules([checks(("pass", "build"), ("skipping", "docs"))]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("pr merge", "4900", "--auto", "--squash", "--match-head-commit " + HEAD))
        self.assertFalse(any("--admin" in call for call in self.calls()))

    def test_it_holds_the_merging_lock_until_the_merge(self):
        result = self.gate(self.rules([checks(("pass", "build"))]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = [" ".join(call) for call in self.calls()]
        add = next(i for i, c in enumerate(calls) if "--add-label merging" in c)
        merge = next(i for i, c in enumerate(calls) if "pr merge" in c)
        remove = next(i for i, c in enumerate(calls) if "--remove-label merging" in c)
        self.assertLess(add, merge)
        self.assertLess(merge, remove)
        self.assertIn("merged", result.stdout)

    def test_it_waits_for_another_pull_requests_merging_lock(self):
        rules = self.rules([checks(("pass", "build"))])
        self.set_rule(rules, ["pr list", "merging"], [js([{"number": 4901}]), js([{"number": 4900}, {"number": 4901}]), js([])])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("waiting for #4901", result.stdout)
        self.assertEqual(sum("pr list" in " ".join(call) for call in self.calls()), 3)

    def test_a_new_holder_of_the_merging_lock_gets_the_whole_wait(self):
        # #5237: the wait was timed from the first holder, so a second one that took the lock later got only what
        # was left of it. Each poll is a second apart and the wait is 4: #4901 holds it for about 2, then #4902.
        rules = self.rules([checks(("pass", "build"))])
        holders = [js([{"number": 4901}])] * 3 + [js([{"number": 4902}]), js([])]
        self.set_rule(rules, ["pr list", "merging"], holders)
        with mock.patch.dict(os.environ, {"TASKSMACK_GATE_LOCK_SECONDS": "4"}):
            result = self.run_tool(GATE, rules, "--repo", "o/r", "--interval", "1", "--timeout", "1", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("waiting for #4902", result.stdout)
        self.assertNotIn("going ahead", result.stdout)
        self.assertEqual(sum("pr list" in " ".join(call) for call in self.calls()), 5)

    def test_a_holder_that_keeps_the_merging_lock_is_gone_ahead_of(self):
        rules = self.rules([checks(("pass", "build"))])
        self.set_rule(rules, ["pr list", "merging"], [js([{"number": 4901}])])
        with mock.patch.dict(os.environ, {"TASKSMACK_GATE_LOCK_SECONDS": "0"}):
            result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("#4901 has held the merging lock", result.stdout)
        self.assertTrue(self.called("pr merge"))

    def test_a_script_rewritten_while_the_gate_runs_is_not_read_again(self):
        # #5262: bash reads a script as it goes. The gate's body is one function, but after main returned bash read
        # the next line from the old offset, so a gate whose script was edited in place under it (a branch switch,
        # an edit) printed "unexpected EOF" after merging. Exit is on main's line now.
        copy = self.dir / "pr-gate.sh"
        data = GATE.read_bytes()
        copy.write_bytes(data)
        rules = self.rules([checks(("pending", "build")), checks(("pass", "build"))])
        proc = subprocess.Popen([BASH, str(copy), "--repo", "o/r", "--interval", "1", "--timeout", "1", "4900"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=self.tool_env(rules))
        time.sleep(0.5)  # it's waiting out the pending check now
        with open(copy, "r+b") as f:  # in place, same inode, as an editor or a checkout over it may do
            f.write(b"#" * (len(data) - 200) + b"\n" + b'echo "unterminated\n' * 40)
        out, err = proc.communicate(timeout=60)
        self.assertEqual(proc.returncode, 0, err)
        self.assertNotIn("unexpected EOF", err)
        self.assertNotIn("syntax error", err)
        self.assertTrue(self.called("pr merge"))

    def test_no_merge_only_reports(self):
        result = self.gate(self.rules([checks(("pass", "build"))]), "--no-merge", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ready", result.stdout)
        self.assertFalse(self.called("pr merge"))
        self.assertFalse(self.called("pr edit"))

    def test_it_waits_for_pending_checks(self):
        answers = [checks(("pending", "build")), checks(("pending", "build")), checks(("pass", "build"))]
        result = self.gate(self.rules(answers), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("pr merge"))

    def test_green_must_be_seen_twice(self):
        # The second poll finds a workflow that registered late, and it's still running.
        answers = [checks(("pass", "build")), checks(("pass", "build"), ("pending", "arm64")), checks(("pass", "build"), ("pass", "arm64"))]
        result = self.gate(self.rules(answers), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sum("pr checks" in " ".join(call) for call in self.calls()), 4)

    def test_a_required_check_not_reported_yet_is_waited_for(self):
        result = self.gate(self.rules([checks(("pass", "lint"))]), "4900", timeout="0")
        self.assertEqual(result.returncode, 6)
        self.assertIn("not reported yet: build", result.stdout)
        self.assertFalse(self.called("pr merge"))

    def test_only_the_newest_run_of_each_check_counts(self):
        older = check("fail", "build", 0, started="2026-12-08T09:00:00Z")
        newer = check("pass", "build", 1, started="2026-12-08T10:00:00Z")
        cancelled = check("cancel", "lint", 2, started="2026-12-08T09:30:00Z")
        relint = check("pass", "lint", 3, started="2026-12-08T09:45:00Z")
        result = self.gate(self.rules([js([newer, cancelled, older, relint])]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("run view"))

    def test_an_empty_workflow_field_keeps_the_link(self):
        row = check("fail", "osv-scanner", 0, workflow="")
        row["link"] = "https://github.com/o/r/security/code-scanning"
        result = self.gate(self.rules([js([row, check("pass", "build", 1)])]), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("osv-scanner: not an Actions job (https://github.com/o/r/security/code-scanning)", result.stderr)

    def test_no_checks_yet_is_pending_not_green(self):
        answer = {"out": "", "err": "no checks reported on the 'fix/thing' branch\n", "code": 1}
        result = self.gate(self.rules([answer]), "4900", timeout="0")
        self.assertEqual(result.returncode, 6, result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_a_checks_read_github_keeps_failing_is_unreachable_not_pending(self):
        # #4954 review: an HTTP error with no output isn't "no checks yet"; four in a row stop the gate with 7.
        answer = {"out": "", "err": "HTTP 502: Bad Gateway (https://api.github.com/graphql)\n", "code": 1}
        result = self.gate(self.rules([answer]), "4900")
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertIn("HTTP 502", result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_a_gh_without_pr_checks_json_stops_at_once_and_says_so(self):
        # #5248: Ubuntu's gh 2.46 has no pr checks --json; asking again can't help, and the usage text it prints
        # ends in a blank line, which left the old message empty.
        answer = {"out": "", "err": "unknown flag: --json\n\nUsage:  gh pr checks [<number>] [flags]\n\n", "code": 1}
        rules = self.rules([answer])
        rules.insert(0, {"match": ["--version"], "answers": [ok("gh version 2.46.0 (2025-12-13 Ubuntu 2.46.0-4)\n")]})
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("gh version 2.46.0", result.stderr)
        self.assertIn("pr checks --json", result.stderr)
        self.assertEqual(sum("pr checks" in " ".join(call) for call in self.calls()), 1)
        self.assertFalse(self.called("pr merge"))

    def test_an_unanswered_checks_read_keeps_the_first_line_that_says_something(self):
        answer = {"out": "", "err": "\nHTTP 502: Bad Gateway\nsome detail\n\n", "code": 1}
        result = self.gate(self.rules([answer]), "4900")
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertIn("-- HTTP 502: Bad Gateway", result.stderr)

    def test_one_failed_checks_read_is_retried(self):
        failed = {"out": "", "err": "HTTP 502: Bad Gateway\n", "code": 1}
        result = self.gate(self.rules([failed, checks(("pass", "build"))]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("pr merge"))

    def test_a_real_failure_stops_without_a_rerun(self):
        log = "build\tTest\t2026-12-08T10:00:00Z [  FAILED  ] SensorHomesTest.Places\n"
        result = self.gate(self.rules([checks(("pass", "lint"), ("fail", "build"))], log=log), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("SensorHomesTest", result.stderr)
        self.assertFalse(self.called("run rerun"))
        self.assertFalse(self.called("pr merge"))

    def test_a_log_that_cant_be_read_is_a_failure_not_a_rerun(self):
        rules = self.rules([checks(("fail", "build"))])
        self.set_rule(rules, ["run view"], [{"code": 1, "err": "failed to get run log: log not found\n"}])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("couldn't be read", result.stderr)
        self.assertFalse(self.called("run rerun"))

    def test_an_infrastructure_failure_is_rerun_then_merged(self):
        log = "arm64\tSetup\t2026-12-08T10:00:00Z ##[error]The runner has received a shutdown signal.\n"
        answers = [checks(("fail", "build")), checks(("pending", "build")), checks(("pass", "build"))]
        result = self.gate(self.rules(answers, log=log), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run rerun", "100", "--failed"))
        self.assertTrue(self.called("pr merge"))

    def test_an_empty_failed_log_reads_the_whole_job(self):
        # A job cancelled at its timeout: --log-failed is empty, and the whole log says why.
        rules = self.rules([checks(("fail", "build")), checks(("pass", "build"))])
        rules[0:0] = [
            {"match": ["run view", "--log-failed"], "answers": [ok("")]},
            {"match": ["run view", "--log"], "answers": [ok("docs\tInstall\tt ##[error]The operation was canceled.\n")]},
        ]
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run rerun", "100", "--failed"))

    def test_a_big_failed_log_is_read_in_linear_time(self):
        # #5237: ${log//[[:space:]]/} is quadratic in a UTF-8 locale: a 128 KB log took 43 s, 256 KB over 3 min.
        big = "build\tTest\tline ok \u00e9\n" * (256 * 1024 // 24) + "build\tTest\t##[error]a real failure\n"
        rules = self.rules([checks(("fail", "build"))])
        rules[0:0] = [{"match": ["run view", "--log-failed"], "answers": [ok(big)]}]
        started = time.monotonic()
        with mock.patch.dict(os.environ, {"LC_ALL": "C.UTF-8"}):
            result = self.gate(rules, "4900")
        self.assertLess(time.monotonic() - started, 15, "the empty-log test went quadratic again")
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertFalse(any("--log" in call for call in self.calls()), "a log with text in it was read as empty")

    def test_the_aggregate_job_follows_the_flake_in_its_run(self):
        flake = check("fail", "build", 0, run=100)
        aggregate = check("fail", "CI Success", 1, run=100)
        rules = self.rules([js([flake, aggregate]), checks(("pass", "build"))])
        rules[0:0] = [
            {"match": ["run view", "--job 900"], "answers": [ok("b\tSetup\tt ##[error]The runner has received a shutdown signal.\n")]},
            {"match": ["run view", "--job 901"], "answers": [ok("s\tCheck\tt ❌ Linux debug build did not succeed: failure\n")]},
        ]
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run rerun", "100", "--failed"))
        self.assertIn("follows from another failed job", result.stdout)

    def test_an_aggregate_failing_alone_is_real(self):
        log = "s\tCheck\tt ❌ Documentation hygiene did not succeed: failure\n"
        result = self.gate(self.rules([checks(("pass", "build"), ("fail", "CI Success"))], log=log), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no other job in its run failed", result.stderr)
        self.assertFalse(self.called("run rerun"))

    def test_reruns_stop_at_the_limit(self):
        log = "x\ty\t2026-12-08T10:00:00Z Could not resolve host: github.com\n"
        result = self.gate(self.rules([checks(("fail", "build"))], log=log), "--max-reruns", "2", "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("after 2 reruns", result.stderr)
        self.assertEqual(sum("rerun" in call for call in self.calls()), 2)
        self.assertFalse(self.called("pr merge"))

    def test_one_real_failure_among_flakes_reruns_nothing(self):
        rules = self.rules([checks(("fail", "arm64"), ("fail", "build"))])
        self.set_rule(rules, ["run view"], [ok("x\tSetup\tt No space left on device\n"), ok("x\tBuild\tt src/a.cpp:1:2: error: boom\n")])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 1)
        self.assertFalse(self.called("run rerun"))

    def test_unresolved_threads_block_the_merge_on_any_page(self):
        result = self.gate(self.rules([checks(("pass", "build"))], threads="0\n2"), "4900")
        self.assertEqual(result.returncode, 4)
        self.assertIn("2 unresolved", result.stderr)
        self.assertTrue(self.called("api graphql", "--paginate", "endCursor"))
        self.assertFalse(self.called("pr merge"))

    def test_a_conflict_blocks_the_merge(self):
        result = self.gate(self.rules([checks(("pass", "build"))], view=pr(mergeable="CONFLICTING")), "4900")
        self.assertEqual(result.returncode, 5)
        self.assertFalse(self.called("pr merge"))

    def test_an_unknown_mergeable_state_is_waited_for(self):
        rules = self.rules([checks(("pass", "build"))])
        # pr view answers, in order: the refusal checks, two polls' head reads, then the merge-time read.
        self.set_rule(rules, ["pr view"], [pr(), pr(), pr(), pr(mergeable="UNKNOWN"), pr(), pr()])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("hasn't worked out", result.stdout)
        result = self.gate(self.rules([checks(("pass", "build"))], view=pr(mergeable="UNKNOWN")), "4900", timeout="0")
        self.assertEqual(result.returncode, 6)
        self.assertFalse(self.called("pr merge"))

    def test_a_pull_request_auto_merge_lands_while_the_gate_waits_ends_it(self):
        # GitHub works out mergeable for an open pull request only, so a merged one reads UNKNOWN for good (#5035).
        for bucket in ("pending", "pass"):
            with self.subTest(bucket):
                rules = self.rules([checks((bucket, "build"))])
                self.set_rule(rules, ["pr view"], [pr(), pr(), pr(state="MERGED", mergeable="UNKNOWN")])
                result = self.gate(rules, "4900")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("merged", result.stdout)
                self.assertFalse(self.called("pr merge"))

    def test_a_pull_request_closed_while_the_gate_waits_stops_it(self):
        rules = self.rules([checks(("pending", "build"))])
        self.set_rule(rules, ["pr view"], [pr(), pr(), pr(state="CLOSED")])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 2, result.stdout)
        self.assertIn("closed before it merged", result.stderr)

    def test_a_push_after_the_checks_passed_is_gated_again(self):
        rules = self.rules([checks(("pass", "build"))])
        moved = [pr(), pr(), pr(), pr(headRefOid=OTHER)]
        self.set_rule(rules, ["pr view"], moved)
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("head moved to cccccccc", result.stdout)
        self.assertTrue(self.called("pr merge", "--match-head-commit " + OTHER))
        self.assertFalse(self.called("pr merge", "--match-head-commit " + HEAD))

    def test_it_refuses_what_it_must_not_gate(self):
        cases = {
            "not open": pr(state="CLOSED"),
            "draft": pr(isDraft=True),
            "never gate main": pr(headRefName="main", baseRefName="release/0.11"),
            "never gate main ": pr(headRefName="release/0.11"),
            "empty branch": pr(changedFiles=0),
            "opened by renovate[bot]": pr(author={"login": "renovate[bot]"}),
        }
        for message, view in cases.items():
            with self.subTest(message=message):
                result = self.gate(self.rules([checks(("pass", "build"))], view=view), "4900")
                self.assertEqual(result.returncode, 2)
                self.assertIn(message.strip(), result.stderr)
                self.assertFalse(self.called("pr checks"))
                self.assertFalse(self.called("pr merge"))

    def test_any_author_gates_someone_elses_pull_request(self):
        rules = self.rules([checks(("pass", "build"))], view=pr(author={"login": "renovate[bot]"}))
        result = self.gate(rules, "--any-author", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("api user"))
        self.assertTrue(self.called("pr merge"))

    def pidfile(self) -> Path:
        return self.state / "gate-o_r-4900.pid"

    def test_one_gate_per_pull_request(self):
        self.state.mkdir(parents=True)
        # A live process that is a gate: bash running a script named pr-gate.
        holder = self.dir / "pr-gate-holder.sh"
        holder.write_text("sleep 30\n", encoding="utf-8")
        sleeper = subprocess.Popen([BASH, str(holder)])
        try:
            self.pidfile().write_text(f"{sleeper.pid}\n", encoding="utf-8")
            result = self.gate(self.rules([checks(("pass", "build"))]), "4900")
            self.assertEqual(result.returncode, 3)
            self.assertIn("already running", result.stderr)
            self.assertFalse(self.called("pr merge"))
            self.assertEqual(self.pidfile().read_text(encoding="utf-8").strip(), str(sleeper.pid))
        finally:
            sleeper.kill()
            sleeper.wait()

    def test_a_pid_file_held_by_something_else_is_taken_over(self):
        self.state.mkdir(parents=True)
        dead = subprocess.Popen(["true"])
        dead.wait()
        sleeper = subprocess.Popen(["sleep", "30"])
        try:
            for pid in (dead.pid, sleeper.pid):
                with self.subTest(pid=pid):
                    self.pidfile().write_text(f"{pid}\n", encoding="utf-8")
                    result = self.gate(self.rules([checks(("pass", "build"))]), "4900")
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertFalse(self.pidfile().exists())
        finally:
            sleeper.kill()
            sleeper.wait()

    def test_an_api_failure_is_retried_and_never_merges(self):
        rules = self.rules([checks(("pass", "build"))])
        self.set_rule(rules, ["pr view"], [{"code": 1, "err": "HTTP 502\n"}, {"code": 1}, pr()])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        rules = self.rules([checks(("pass", "build"))])
        self.set_rule(rules, ["api graphql"], [{"code": 1, "err": "connection reset\n"}])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 7)
        self.assertIn("connection reset", result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_an_answer_that_cant_change_stops_at_once(self):
        rules = self.rules([checks(("pass", "build"))])
        self.set_rule(rules, ["pr view"], [{"code": 1, "err": "GraphQL: Could not resolve to a PullRequest with the number of 4900.\n"}])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 2)
        self.assertIn("Could not resolve", result.stderr)
        self.assertEqual(sum("pr view" in " ".join(call) for call in self.calls()), 1)

    def test_it_times_out_while_checks_are_pending(self):
        result = self.gate(self.rules([checks(("pending", "build"))]), "4900", timeout="0")
        self.assertEqual(result.returncode, 6)
        self.assertIn("timed out", result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_usage_errors(self):
        for args in ([], ["abc"], ["1", "2"], ["--bogus", "1"], ["--max-reruns", "x", "1"]):
            with self.subTest(args=args):
                result = self.run_tool(GATE, [], "--repo", "o/r", *args)
                self.assertEqual(result.returncode, 2)

    # #4962: the benchmark rule (D4) for a pull request labelled `performance`.
    FORMAT = [("src/UI/Format.h", "b1")]

    def perf_rules(self, runs: list[list[dict]], *, jobs: dict[int, dict[str, str]] | None = None, relation: str = "ahead",
                   own_now: list[tuple[str, str]] | None = None, own_then: list[tuple[str, str]] | None = None,
                   labels: tuple[str, ...] = ("performance",)) -> list[dict]:
        """A performance scenario: `runs` are the successive answers of `run list`; `jobs` maps a run id to its
        benchmark jobs' conclusions (default: benchmark-regression passed); own_now and own_then are the pull
        request's own (file, blob) changes at HEAD and at OTHER."""
        rules = self.rules([checks(("pass", "build"))])
        ids = {run["databaseId"] for answer in runs for run in answer}
        verdicts = {i: {"benchmark-regression": "success"} for i in ids}
        verdicts.update(jobs or {})
        def diff(files):
            return js({"files": [{"filename": f, "sha": b} for f, b in files]})
        rules[0:0] = [
            {"match": ["pr view", "--json labels"], "answers": [js({"labels": [{"name": n} for n in labels]})]},
            {"match": ["run list", "heavy-checks.yml"], "answers": [js(r) for r in runs]},
            *({"match": [f"run view {i}", "--json jobs"],
               "answers": [js({"jobs": [{"name": n, "conclusion": c} for n, c in v.items()] + [{"name": "coverage", "conclusion": "failure"}]})]}
              for i, v in verdicts.items()),
            {"match": ["workflow run", "heavy-checks.yml"], "answers": [ok()]},
            {"match": ["api", f"compare/{OTHER}...{HEAD}"], "answers": [js({"status": relation})]},
            {"match": ["api", f"compare/main...{HEAD}"], "answers": [diff(own_now if own_now is not None else self.FORMAT)]},
            {"match": ["api", f"compare/main...{OTHER}"], "answers": [diff(own_then if own_then is not None else self.FORMAT)]},
        ]
        return rules

    @staticmethod
    def heavy(sha: str, run_id: int, status: str = "completed", when: str = "2026-12-08T10:00:00Z") -> dict:
        return {"databaseId": run_id, "headSha": sha, "status": status, "createdAt": when, "url": f"https://x/runs/{run_id}"}

    def dispatches(self) -> int:
        return sum(call[:2] == ["workflow", "run"] for call in self.calls())

    def test_a_pull_request_without_the_label_needs_no_heavy_checks_run(self):
        result = self.gate(self.perf_rules([[]], labels=("bug",)), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("run list"))
        self.assertTrue(self.called("pr merge"))

    def test_benchmarks_that_passed_on_the_head_merge_whatever_else_the_run_failed(self):
        # The run's coverage job failed (as on main while #4956 was open): only the benchmarks count.
        result = self.gate(self.perf_rules([[self.heavy(HEAD, 501)]]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("benchmarks passed on this head", result.stdout)
        self.assertEqual(self.dispatches(), 0)
        self.assertTrue(self.called("pr merge"))

    def test_benchmarks_that_failed_on_the_head_are_a_real_failure(self):
        for jobs in ({"benchmark-regression": "failure"},
                     {"benchmark-regression": "success", "benchmark-second-runner": "failure"},
                     {"benchmark-regression": "cancelled"}):
            with self.subTest(jobs=jobs):
                result = self.gate(self.perf_rules([[self.heavy(HEAD, 501)]], jobs={501: jobs}), "4900")
                self.assertEqual(result.returncode, 1)
                self.assertIn("benchmarks failed on head", result.stderr)
                self.assertFalse(self.called("pr merge"))

    def test_a_run_that_skipped_the_benchmarks_doesnt_count(self):
        # #4964 review: a coverage- or windows-asan-scope run succeeds without benchmarking anything.
        for jobs in ({"benchmark-regression": "skipped"}, {}):
            with self.subTest(jobs=jobs):
                shutil.rmtree(self.state, ignore_errors=True)
                runs = [[self.heavy(HEAD, 501)], [self.heavy(HEAD, 502, when="2026-12-08T11:00:00Z"), self.heavy(HEAD, 501)]]
                result = self.gate(self.perf_rules(runs, jobs={501: jobs}), "4900")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(self.dispatches(), 1)
                self.assertTrue(self.called("pr merge"))

    def test_a_run_in_progress_is_waited_for(self):
        runs = [[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(HEAD, 501)]]
        result = self.gate(self.perf_rules(runs), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("running on this head", result.stdout)
        self.assertTrue(self.called("pr merge"))

    def label_calls(self) -> list[str]:
        """The label changes and the merge, in order."""
        return [" ".join(call[5:]) if call[:2] == ["pr", "edit"] else "merge" for call in self.calls()
                if call[:2] in (["pr", "edit"], ["pr", "merge"])]

    MERGING = ["--add-label merging", "merge", "--remove-label merging"]

    def test_it_says_its_holding_the_pull_request_once_until_the_wait_ends(self):
        running = [self.heavy(HEAD, 501, status="in_progress")]
        rules = self.perf_rules([running, running, [self.heavy(HEAD, 501)]])
        # The label starts checks of its own, which is no reason to take it off again.
        self.set_rule(rules, ["pr checks"], [checks(("pass", "build"))] * 2
                      + [checks(("pass", "build"), ("pending", "revert-guard")), checks(("pass", "build"))])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.label_calls(), ["--add-label held by gate", "--remove-label held by gate", *self.MERGING])

    def test_the_hold_ends_with_the_gate_whatever_the_outcome(self):
        runs = [[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(HEAD, 501)]]
        result = self.gate(self.perf_rules(runs, jobs={501: {"benchmark-regression": "failure"}}), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.label_calls(), ["--add-label held by gate", "--remove-label held by gate"])

    def test_benchmarks_already_running_when_it_starts_are_a_hold_once_theyre_all_thats_left(self):
        rules = self.perf_rules([[self.heavy(HEAD, 501)]])
        benchmarks = ("pending", "benchmark-regression")
        self.set_rule(rules, ["pr checks"], [checks(("pending", "build"), benchmarks), checks(("pass", "build"), benchmarks),
                                             checks(("pass", "build"), ("pass", "benchmark-regression"))])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.label_calls(), ["--add-label held by gate", "--remove-label held by gate", *self.MERGING])
        calls = [" ".join(call) for call in self.calls()]
        on = next(i for i, c in enumerate(calls) if "--add-label held by gate" in c)
        self.assertEqual(sum("pr checks" in c for c in calls[:on]), 2, "not while CI's own checks run")

    @unittest.skipIf(os.name == "nt", "Windows has no SIGTERM to send a Git Bash script")
    def test_a_gate_stopped_by_a_signal_takes_its_hold_off(self):
        running = self.heavy(HEAD, 501, status="in_progress")
        rules = self.perf_rules([[running]] * 200)
        gate = subprocess.Popen([BASH, str(GATE), "--repo", "o/r", "--interval", "1", "--timeout", "5", "4900"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=self.tool_env(rules))
        try:
            deadline = time.monotonic() + 30
            while not self.called("--add-label held by gate") and time.monotonic() < deadline:
                time.sleep(0.1)
            self.assertTrue(self.called("--add-label held by gate"))
            gate.send_signal(signal.SIGTERM)
            gate.communicate(timeout=30)
        finally:
            if gate.poll() is None:
                gate.kill()
                gate.communicate()
        self.assertEqual(gate.returncode, 143)
        self.assertTrue(self.called("--remove-label held by gate"))
        self.assertFalse(self.called("pr merge"))

    def test_a_push_during_the_wait_ends_the_hold(self):
        rules = self.perf_rules([[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(OTHER, 502)]])
        # The gate's first look, then one per poll and one more when green: the head moves after the hold.
        self.set_rule(rules, ["pr view"], [pr()] * 4 + [pr(headRefOid=OTHER)])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("the head moved to", result.stdout)
        self.assertEqual(self.label_calls(), ["--add-label held by gate", "--remove-label held by gate", *self.MERGING])

    def test_a_hold_that_wont_come_off_is_tried_again_at_the_end(self):
        rules = self.perf_rules([[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(HEAD, 501)]])
        rules.insert(0, {"match": ["--remove-label held by gate"], "answers": [{"code": 1, "err": "HTTP 502\n"}, ok()]})
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("couldn't take 'held by gate' off", result.stdout)
        self.assertEqual(self.label_calls(), ["--add-label held by gate", "--remove-label held by gate", *self.MERGING,
                                              "--remove-label held by gate"])

    def test_the_hold_ends_before_the_wait_for_anothers_merging_lock(self):
        rules = self.perf_rules([[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(HEAD, 501)]])
        self.set_rule(rules, ["pr list", "merging"], [js([{"number": 4901}]), js([])])
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = [" ".join(call) for call in self.calls()]
        off = next(i for i, c in enumerate(calls) if "--remove-label held by gate" in c)
        self.assertLess(off, next(i for i, c in enumerate(calls) if "pr list" in c))

    def test_a_hold_a_killed_gate_left_is_taken_off(self):
        view = pr(labels=[{"name": "bug"}, {"name": "held by gate"}])
        result = self.gate(self.rules([checks(("pass", "build"))], view=view), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.label_calls(), ["--remove-label held by gate", *self.MERGING])

    def test_a_hold_label_github_refuses_doesnt_stop_the_gate(self):
        rules = self.perf_rules([[self.heavy(HEAD, 501, status="in_progress")], [self.heavy(HEAD, 501)]])
        rules.insert(0, {"match": ["pr edit", "held by gate"], "answers": [{"code": 1, "err": "'held by gate' not found\n"}]})
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("couldn't add 'held by gate'", result.stdout)
        self.assertTrue(self.called("pr merge"))

    def test_no_run_dispatches_one_benchmark_run_on_the_branch_and_waits(self):
        runs = [[], [], [self.heavy(HEAD, 501, status="queued")], [self.heavy(HEAD, 501)]]
        result = self.gate(self.perf_rules(runs), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.dispatches(), 1)
        self.assertTrue(self.called("workflow run", "heavy-checks.yml", "--ref fix/thing", "-f scope=benchmark"))
        self.assertIn(HEAD, (self.state / "heavy-o_r-4900").read_text(encoding="utf-8"))
        self.assertTrue(self.called("pr merge"))

    def test_a_head_already_dispatched_for_isnt_dispatched_again(self):
        # A second gate (the next tick's) finds the first one's record.
        self.state.mkdir(parents=True)
        (self.state / "heavy-o_r-4900").write_text(HEAD + "\n", encoding="utf-8")
        result = self.gate(self.perf_rules([[], [self.heavy(HEAD, 501)]]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("waiting for the Heavy Checks run dispatched on this head", result.stdout)
        self.assertEqual(self.dispatches(), 0)
        self.assertTrue(self.called("pr merge"))

    def test_a_dispatched_run_that_finished_without_benchmarks_is_dispatched_again(self):
        # #5237: the record latched, so a dispatched run that ended without a verdict (push-scope failed, or
        # concurrency cancelled it) left every gate on the head waiting for one that would never start.
        skipped = {"benchmark-regression": "skipped"}
        runs = [[], [self.heavy(HEAD, 501)], [self.heavy(HEAD, 502, when="2026-12-08T11:00:00Z"), self.heavy(HEAD, 501)]]
        result = self.gate(self.perf_rules(runs, jobs={501: skipped}), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.dispatches(), 2)
        self.assertIn("finished without benchmarking; dispatched another", result.stdout)
        self.assertEqual((self.state / "heavy-o_r-4900").read_text(encoding="utf-8"), f"{HEAD} 0\n{HEAD} 501\n")
        self.assertTrue(self.called("pr merge"))

    def test_a_run_that_finished_after_a_full_listing_still_counts(self):
        # #5262 review: the listing is capped, so once it's full a newly finished run pushes an old one off and a
        # count stays the same. The newest id still grows.
        self.state.mkdir(parents=True)
        (self.state / "heavy-o_r-4900").write_text(f"{HEAD} 501\n", encoding="utf-8")
        skipped = {"benchmark-regression": "skipped"}
        runs = [[self.heavy(HEAD, 502)], [self.heavy(HEAD, 503, when="2026-12-08T11:00:00Z"), self.heavy(HEAD, 502)]]
        result = self.gate(self.perf_rules(runs, jobs={502: skipped}), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.dispatches(), 1)
        self.assertTrue(self.called("pr merge"))

    def test_a_crlf_record_is_read_as_its_id(self):
        # agent:Windows on #5264: an older pr-gate.ps1 wrote the record with CRLF line ends.
        self.state.mkdir(parents=True)
        (self.state / "heavy-o_r-4900").write_bytes(f"{HEAD} 502\r\n".encode())
        result = self.gate(self.perf_rules([[self.heavy(HEAD, 502)], [self.heavy(HEAD, 503, when="2026-12-08T11:00:00Z")]],
                                           jobs={502: {"benchmark-regression": "skipped"}}), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("waiting for the Heavy Checks run dispatched on this head", result.stdout)
        self.assertEqual(self.dispatches(), 0)

    def test_a_head_heavy_checks_never_benchmarks_stops_after_three_dispatches(self):
        self.state.mkdir(parents=True)
        (self.state / "heavy-o_r-4900").write_text(f"{HEAD} 0\n{HEAD} 501\n{HEAD} 502\n", encoding="utf-8")
        skipped = {"benchmark-regression": "skipped"}
        runs = [[self.heavy(HEAD, 503), self.heavy(HEAD, 502), self.heavy(HEAD, 501)]]
        result = self.gate(self.perf_rules(runs, jobs={i: skipped for i in (501, 502, 503)}), "4900")
        self.assertEqual(result.returncode, 1)
        self.assertIn("never benchmarked it", result.stderr)
        self.assertEqual(self.dispatches(), 0)
        self.assertFalse(self.called("pr merge"))

    def test_a_pass_on_an_earlier_head_carries_over_when_the_pull_requests_changes_are_the_same(self):
        result = self.gate(self.perf_rules([[self.heavy(OTHER, 501)]]), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("carries over", result.stdout)
        self.assertEqual(self.dispatches(), 0)
        self.assertTrue(self.called("pr merge"))

    def test_an_earlier_pass_doesnt_carry_over_a_change_to_the_pull_request(self):
        cases = {
            "a file edited again": [("src/UI/Format.h", "b2")],
            "a file added": self.FORMAT + [("src/UI/Format.cpp", "b9")],
            # #4964 review: the earlier head changed two files; a revert of one leaves the other, and no file of
            # the pull request's appears among those that changed in between. Still not the same changes.
            "one of two changes reverted": self.FORMAT,
        }
        for name, own_now in cases.items():
            with self.subTest(name):
                shutil.rmtree(self.state, ignore_errors=True)
                own_then = self.FORMAT + [("src/UI/Theme.h", "b5")] if name == "one of two changes reverted" else self.FORMAT
                runs = [[self.heavy(OTHER, 501)], [self.heavy(HEAD, 502), self.heavy(OTHER, 501)]]
                result = self.gate(self.perf_rules(runs, own_now=own_now, own_then=own_then), "4900")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertNotIn("carries over", result.stdout)
                self.assertEqual(self.dispatches(), 1)

    def test_an_earlier_pass_doesnt_carry_over_to_a_head_that_isnt_its_descendant(self):
        runs = [[self.heavy(OTHER, 501)], [self.heavy(HEAD, 502)]]
        result = self.gate(self.perf_rules(runs, relation="diverged"), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("carries over", result.stdout)
        self.assertEqual(self.dispatches(), 1)

    def test_a_diff_at_the_compare_limit_doesnt_carry_over(self):
        many = [(f"f{i}", "b") for i in range(300)]
        runs = [[self.heavy(OTHER, 501)], [self.heavy(HEAD, 502)]]
        result = self.gate(self.perf_rules(runs, own_now=many, own_then=many), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("carries over", result.stdout)
        self.assertEqual(self.dispatches(), 1)

    def test_an_earlier_run_whose_benchmarks_failed_doesnt_carry_over(self):
        runs = [[self.heavy(OTHER, 501)], [self.heavy(HEAD, 502), self.heavy(OTHER, 501)]]
        result = self.gate(self.perf_rules(runs, jobs={501: {"benchmark-regression": "failure"}}), "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("api", "/compare/"))
        self.assertEqual(self.dispatches(), 1)

    def test_a_label_github_wont_answer_stops_the_gate_rather_than_merging(self):
        rules = self.perf_rules([[]])
        rules[0]["answers"] = [{"code": 1, "err": "HTTP 502: Bad Gateway\n"}]
        result = self.gate(rules, "4900")
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertFalse(self.called("pr merge"))

    def test_no_merge_still_applies_the_rule(self):
        result = self.gate(self.perf_rules([[], [self.heavy(HEAD, 501)]]), "--no-merge", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        out = result.stdout
        self.assertLess(out.index("dispatched a run"), out.index("ready (--no-merge"))
        self.assertFalse(self.called("pr merge"))

    def test_the_whole_script_is_read_before_it_runs(self):
        # Editing a running gate must not change what it does: the body is one function, called on the last line
        # with the exit on that line too, so nothing is read after main returns (#5262).
        for tool in (GATE, CANCEL):
            with self.subTest(tool=tool.name):
                lines = [line for line in tool.read_text(encoding="utf-8").splitlines() if line.strip()]
                self.assertEqual(lines[-1], 'main "$@"; exit')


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
            "##[error]Failed to CreateArtifact: Unable to make request: ECONNRESET",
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
            "0% tests passed, 10 tests failed out of 10",
            "FAIL: test_it_waits (test_agent_gate_sh.PrGateTests.test_it_waits)",
            "##[error]The action 'Build fuzzers' has timed out after 15 minutes.",  # rerunning can cost an hour's API calls
            "##[error]The action 'Run fuzzers' has timed out after 30 minutes.",  # can be a parser's own hang
            # Real whatever the runner or the API limit said as well (#5077)
            "##[error]The action 'Build fuzzers' has timed out after 15 minutes.\n##[error]The operation was canceled.",
            "API rate limit exceeded for installation\n##[error]The action 'Build fuzzers' has timed out after 15 minutes.",
            "something nobody has seen before",
        ):
            with self.subTest(line=line):
                result = self.classify(f"job\tstep\t2026-12-08T10:00:00.0Z {line}\n")
                self.assertEqual(result.returncode, 1, result.stdout)
                self.assertTrue(result.stdout.startswith("real: "))

    def test_a_clean_ctest_summary_doesnt_hide_a_flake(self):
        text = "a\tb\tt 100% tests passed, 0 tests failed out of 900\na\tb\tt No space left on device\n"
        self.assertEqual(self.classify(text).returncode, 0)

    def test_an_aggregate_jobs_log_is_derived(self):
        # Both of ci.yml's wordings
        for said in ("did not succeed", "did not succeed or have an intentional skip"):
            for outcome in ("failure", "cancelled"):
                with self.subTest(said=said, outcome=outcome):
                    result = self.classify(f"s\tCheck\tt ❌ ASan+UBSan {said}: {outcome}\n")
                    self.assertEqual(result.returncode, 3, result.stdout)
                    self.assertTrue(result.stdout.startswith("derived: "))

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
    def rules(self, view: dict | None = None) -> list[dict]:
        old = "b" * 40
        def run(i, sha, status, name, repo="o/r"):
            return {"id": i, "head_sha": sha, "status": status, "name": name, "head_repository": {"full_name": repo}}
        runs = [
            run(11, HEAD, "in_progress", "CI"),
            run(12, old, "queued", "CI"),
            run(13, old, "in_progress", ""),
            run(14, old, "completed", "CI"),
            # A fork's pull request on a branch of the same name (#5237): not this pull request's CI.
            run(15, old, "in_progress", "CI", repo="someone/r"),
        ]
        return [
            {"match": ["pr view"], "answers": [view or pr()]},
            {"match": ["api", "repos/o/r/actions/runs", "branch=fix/thing"], "answers": [js({"workflow_runs": runs})]},
            {"match": ["run cancel"], "answers": [ok()]},
            {"match": ["run view"], "answers": [ok("in_progress\n")]},
        ]

    def test_only_the_old_commits_runs_are_cancelled(self):
        result = self.run_tool(CANCEL, self.rules(), "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run cancel", "12"))
        self.assertTrue(self.called("run cancel", "13"))
        self.assertFalse(self.called("run cancel", "11"))
        self.assertFalse(self.called("run cancel", "14"))
        self.assertFalse(self.called("run cancel", "15"), "a fork's run on a same-named branch was cancelled")
        self.assertIn("2 superseded run(s)", result.stdout)

    def test_dry_run_cancels_nothing(self):
        result = self.run_tool(CANCEL, self.rules(), "--dry-run", "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("run cancel"))
        self.assertIn("would cancel CI run 12", result.stdout)

    def test_a_push_during_the_listing_keeps_its_runs(self):
        rules = self.rules()
        # The head moved to the "old" commit of the list between the two reads: its runs are the new head's.
        rules[0] = {"match": ["pr view"], "answers": [pr(), pr(headRefOid="b" * 40)]}
        result = self.run_tool(CANCEL, rules, "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.called("run cancel", "12"))
        self.assertFalse(self.called("run cancel", "13"))

    def test_a_cancel_that_fails_is_reported(self):
        rules = self.rules()
        rules[2] = {"match": ["run cancel"], "answers": [{"code": 1}]}
        result = self.run_tool(CANCEL, rules, "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 7)
        self.assertIn("couldn't cancel", result.stderr)
        rules[3] = {"match": ["run view"], "answers": [ok("completed\n")]}
        result = self.run_tool(CANCEL, rules, "--repo", "o/r", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("finished before it could be cancelled", result.stdout)

    def test_it_refuses_a_fork_or_a_protected_head(self):
        for view, message in ((pr(isCrossRepository=True, headRefName="main"), "fork"),
                              (pr(headRefName="main"), "never cancel"),
                              (pr(headRefName="release/0.11"), "never cancel")):
            with self.subTest(message=message):
                result = self.run_tool(CANCEL, self.rules(view), "--repo", "o/r", "4900")
                self.assertEqual(result.returncode, 2)
                self.assertIn(message, result.stderr)
                self.assertFalse(self.called("actions/runs"))

    def test_the_repository_name_matches_whatever_its_case(self):
        # #5262 review: GitHub names ignore case; --repo O/R must still find o/r's runs.
        rules = self.rules()
        rules[1]["match"] = ["api", "repos/O/R/actions/runs", "branch=fix/thing"]
        result = self.run_tool(CANCEL, rules, "--repo", "O/R", "4900")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.called("run cancel", "12"))
        self.assertFalse(self.called("run cancel", "15"))

    def test_it_refuses_a_repository_name_it_cant_put_in_a_filter(self):
        result = self.run_tool(CANCEL, self.rules(), "--repo", 'o/r") | halt_error', "4900")
        self.assertEqual(result.returncode, 2)
        self.assertIn("not a repository name", result.stderr)
        self.assertFalse(self.called("actions/runs"))


if __name__ == "__main__":
    if not shutil.which(BASH) and not Path(BASH).exists():
        print("bash not found; skipping", file=sys.stderr)
        sys.exit(0)
    if not shutil.which("jq"):
        print("jq not found; skipping", file=sys.stderr)
        sys.exit(0)
    unittest.main()
