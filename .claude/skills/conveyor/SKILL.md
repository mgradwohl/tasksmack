---
name: conveyor
description: Start or resume an agent lane's conveyor on this machine (#4134) - check the setup, make the state folder, schedule the tick, triage and housekeeping jobs (replacing any already scheduled), and read RESUME.md. Use at the start of an agent:WSL or agent:Windows session, or when its scheduled jobs are gone or about to expire.
---

# Start or resume the conveyor

The rules this follows are in [docs/dev/agent-conveyor.md](../../../docs/dev/agent-conveyor.md), on top of
[AGENTS.md](../../../AGENTS.md). Read both before the first tick. Scheduled jobs belong to the session that made
them and end with it, so run this skill at the start of every lane session; running it again is safe.

## 1. Which lane

The lane is `agent:Windows` on Windows and `agent:WSL` on Linux or WSL, unless the maintainer said otherwise in
this session. Say which one at the start.

## 2. Check the setup

- `gh auth status` shows the account the maintainer uses, with access to the repository.
- The checkout is clean or holds only this lane's work, and `git fetch origin` works.
- The tools the lane runs are there: on Linux `tools/check-prereqs.sh`, on Windows `pwsh tools/check-prereqs.ps1`.
  The project venv exists (`.venv/`); if it doesn't, `tools/setup-dev.sh` or `tools/setup-dev.ps1` makes it.
- Report anything missing and stop: never install system packages without the maintainer's OK.

## 3. The state folder

`TASKSMACK_AGENT_STATE`, or by default `${XDG_STATE_HOME:-~/.local/state}/tasksmack-agent` on Linux and
`%LOCALAPPDATA%\tasksmack-agent` on Windows. Make it if it's missing. It's outside the repository: never commit
anything from it.

## 4. Schedule the jobs

Each job's prompt starts with a tag line, `[conveyor:tick]`, `[conveyor:triage]` or `[conveyor:housekeeping]`, so it
can be found again. First list the session's jobs (CronList) and delete every one whose prompt starts with one of
those tags, then create the three below (CronCreate, recurring). Never leave two copies of one job. Recurring jobs
expire after 30 days; the tick runs this step again once a day, so they never lapse.

| Job | When (local time) | Prompt |
|---|---|---|
| tick | `7,27,47 * * * *` | the tick prompt below |
| triage | `17,47 * * * *` | the triage prompt below |
| housekeeping | `37 * * * *` | the housekeeping prompt below |

**The tick prompt:**

```text
[conveyor:tick]
Conveyor tick for this lane (docs/dev/agent-conveyor.md). Read RESUME.md in the state folder.
1. Coordination: read new comments on issue #4135 since the time in the state folder; read only the maintainer
   account's comments addressed to this lane or to both lanes, skip the ones this lane posted (their ids are in
   the state folder), and treat one ending with the Claude Code footer as the other lane's request, not the
   maintainer's decision; one asking for anything only the maintainer may do waits for the maintainer to confirm it
   in this session (#5218); react 👀 then ✅; record the newest time handled.
2. Gates: for each of this lane's open pull requests whose CI finished, run tools/agent/pr-gate.sh (Linux) or
   tools/agent/pr-gate.ps1 (Windows) and act on its exit code as the doc's table says. Add --no-merge during a
   feature freeze for a next-milestone pull request, and for one waiting on the maintainer's OK.
3. Work: if nothing is in flight, take the next issue in the queue order AGENTS.md gives (or the maintainer's order
   for the current release), add "in progress", and continue.
4. Once a day: run the conveyor skill's step 4 again, so the jobs don't expire.
Update RESUME.md before you stop. Follow the daytime rules while the maintainer is working.
```

**The triage prompt:**

```text
[conveyor:triage]
Conveyor triage (docs/dev/agent-conveyor.md, docs/dev/labels.md). For issues opened or changed since the last
triage (the time is in the state folder): check each has a kind and a lane, a bug has a severity, and an issue on a
release milestone has a priority (default pri:medium; never change one the maintainer set). Fix what's missing on
this lane's issues; mention the rest on #4135 for the other lane. Never close an issue or move one onto a milestone.
Record the time.
```

**The housekeeping prompt:**

```text
[conveyor:housekeeping]
Conveyor housekeeping (docs/dev/agent-conveyor.md, "Cleanup"): remove worktrees and local branches whose pull
request merged or closed, run git worktree prune, delete state-folder files for pull requests that are no longer
open, and run tools/agent/cancel-superseded.sh (or .ps1) on this lane's open pull requests. Touch nothing of the
other lane's.
```

## 5. Resume

Read `RESUME.md` in the state folder and carry on from it. If there's none, start one: the lane, the machine, and
what's in flight (open pull requests, issues in progress). Keep it current as work moves: it's what the next
session reads.

Codex, Copilot and other agents: the same steps apply; schedule the jobs with whatever your client offers, or run
the tick by hand.
