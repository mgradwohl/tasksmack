#!/usr/bin/env bash
# tools/agent/pr-gate.sh -- Wait for a pull request's CI, rerun infrastructure flakes, and queue it to merge only
# when every check passed and every review thread is resolved (#4134, #4512). The merge gate of
# docs/dev/agent-conveyor.md, for agents and for contributors who want to gate their own pull request.
#
# Usage:
#   tools/agent/pr-gate.sh [options] <PR number>
#
# Options:
#   --no-merge        Report whether it's ready; don't enable auto-merge.
#   --any-author      Gate a pull request someone else opened (a bot's, the other lane's). Only with the
#                     maintainer's go-ahead: AGENTS.md's merge authority covers your own pull requests.
#   --max-reruns N    Rerun a head's failed jobs at most N times, and only failures tools/agent/classify-failure.sh
#                     calls infrastructure (default 3). A real failure is never rerun.
#   --timeout MIN     Give up after MIN minutes of waiting (default 120).
#   --interval SEC    Seconds between polls (default 60).
#   --repo OWNER/NAME The repository (default: the one gh resolves for this checkout).
#   -h, --help        Show this help.
#
# What "ready" means, in order:
#   1. The pull request is open, not a draft, changes at least one file, isn't from main or a release branch, and
#      was opened by the account gh is signed in as (unless --any-author).
#   2. Every check on its current head finished, reading only the newest run of each check name, and each passed
#      or was skipped; every check the base branch's ruleset requires is among them; and two polls in a row saw
#      that, so a workflow that registers late isn't missed. A failure the classifier calls infrastructure (a
#      runner lost, a download that failed, a cache restored to the wrong drive) is rerun, up to --max-reruns
#      times per head; any other failure stops the gate. Every check counts, not only the required ones.
#   3. No review thread is unresolved, GitHub has worked out that the pull request merges cleanly, and no other
#      open pull request holds the `merging` lock (docs/dev/labels.md; waited for up to 10 minutes).
#   4. A pull request labelled `performance` has passed Heavy Checks' benchmarks (benchmark-regression, and the
#      second runner when it ran) on its head (#4962, the maintainer's rule D4); a run whose scope skipped them
#      doesn't count. A pass on an earlier head carries over when that head is an ancestor of this one and the pull
#      request's own changes (every file and blob from its merge base) are the same at both: only main came in.
#      With neither, the gate dispatches a run (heavy-checks.yml, scope benchmark) on the branch, once per head
#      (recorded in the state folder), and waits for it; benchmarks that fail are a real failure.
# While it waits for that run, and only then, the pull request carries `held by gate`, so the release dashboard can
# say why one that looks ready is still open (#4545). A label GitHub won't change is ignored.
# Then it puts `merging` on the pull request, runs `gh pr merge --auto --squash --match-head-commit <the head it
# checked>`, waits up to 10 minutes for the merge, and takes `merging` off again. A push after the checks passed
# makes GitHub refuse the merge. It never uses --admin, never pushes, and never updates the branch.
#
# What it can't know: whether the feature freeze holds the pull request back, or whether a change still waits
# for the maintainer's OK (a workflow change, AGENTS.md). Gate such a pull request with --no-merge.
#
# A GitHub API call that fails is retried, and an answer that can't change (not found, refused) stops the gate;
# it never merges on a failed read.
#
# One gate per pull request: a PID file in the state folder (TASKSMACK_AGENT_STATE, default
# $XDG_STATE_HOME/tasksmack-agent or ~/.local/state/tasksmack-agent), created atomically, refuses a second one
# while the first runs. The rerun counts are kept there too. GH overrides the gh executable (tests use a stub).
#
# Exit codes: 0 ready (and queued to merge, unless --no-merge) or already merged while it waited, 1 a real check
# failure (or failed Heavy Checks benchmarks on a performance pull request), 2 usage error or a pull
# request the gate refuses, 3 a gate is already running for it, 4 unresolved review threads, 5 a merge conflict,
# 6 timed out waiting, 7 GitHub couldn't be reached.
#
# The body is one function called at the end, so bash has read the whole file before any of it runs: editing
# the script while a gate runs can't change what that gate does.

set -euo pipefail

# Fields in gh's replies are joined with the unit separator, not a tab: a tab is IFS whitespace to `read`, so an
# empty field between two tabs would vanish and shift the rest.
readonly SEP=$'\x1f'
readonly LOCK_MINUTES=10
# How long one holder of the merging lock is waited for; tests shorten it (TASKSMACK_GATE_LOCK_SECONDS).
readonly LOCK_WAIT_SECONDS="${TASKSMACK_GATE_LOCK_SECONDS:-$((LOCK_MINUTES * 60))}"
readonly HEAVY_DISPATCHES=3 # Heavy Checks runs the gate dispatches on one head that may finish without benchmarking (#5237)
readonly CHECKS_TRIES=4 # polls in a row gh pr checks may fail to answer before the gate stops with exit 7
readonly HEAVY_WORKFLOW="heavy-checks.yml"
readonly HELD_LABEL="held by gate"
readonly COMPARE_FILE_LIMIT=300 # GitHub's compare API lists at most this many files: at the limit, nothing carries over

usage() {
    sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed -E 's/^# ?//'
}

die() {
    local code="$1"
    shift
    echo "pr-gate: $*" >&2
    exit "$code"
}

log() { echo "pr-gate #${PR}: $*"; }

# Puts `held by gate` on the pull request, once, and takes it off again. The label only informs, so one try and no
# failure stops the gate. It stays on until the wait is over or the head moves: changing it starts the
# label-triggered checks, and a gate that took it off for those would switch it on and off.
hold() {
    [[ -z "${HOLD_TRIED:-}" ]] || return 0
    HOLD_TRIED=1
    # Held before GitHub is asked: a signal that comes during the call is handled once it returns, and the cleanup
    # must then take off what it may have put on. Taking off a label that isn't there is harmless.
    HELD=1
    "${GH}" pr edit "${PR}" --repo "${REPO}" --add-label "${HELD_LABEL}" >/dev/null 2>&1 || log "couldn't add '${HELD_LABEL}'; going on"
}
release_hold() {
    HOLD_TRIED=""
    [[ -n "${HELD:-}" ]] || return 0
    if "${GH}" pr edit "${PR}" --repo "${REPO}" --remove-label "${HELD_LABEL}" >/dev/null 2>&1; then
        HELD=""
    else
        log "couldn't take '${HELD_LABEL}' off" # still HELD, so the exit tries again
    fi
}

# On any exit: take `merging` and `held by gate` off if this gate put them on, and remove the PID file
# while it's still this gate's.
# shellcheck disable=SC2329 # run by the EXIT trap
cleanup() {
    if [[ -n "${LOCKED:-}" ]]; then
        "${GH}" pr edit "${PR}" --repo "${REPO}" --remove-label merging >/dev/null 2>&1 || true
    fi
    release_hold
    [[ -n "${PIDFILE:-}" && "$(cat "${PIDFILE}" 2>/dev/null)" == "$$" ]] && rm -f "${PIDFILE}"
    [[ -n "${ERRFILE:-}" ]] && rm -f "${ERRFILE}"
    return 0
}

# gh, retried. Prints its output and returns 0, or returns 1 after the last attempt, or stops the gate with exit 2
# on an answer that can't change (not found, a request GitHub refuses). gh's error is kept in LAST_ERROR.
gh_try() {
    local attempt output
    LAST_ERROR=""
    for attempt in 1 2 3 4; do
        if output="$("${GH}" "$@" 2>"${ERRFILE}")"; then
            printf '%s' "${output}"
            return 0
        fi
        LAST_ERROR="$(grep -v '^[[:space:]]*$' "${ERRFILE}" | tail -n 1 || true)"
        if grep -qiE 'HTTP 4(0[0-2]|04|22)|Could not resolve to a|not found|no pull requests? found|is not mergeable|Head branch was modified|unknown (flag|command)' "${ERRFILE}"; then
            die 2 "GitHub refused: gh $* -- ${LAST_ERROR:-no message}"
        fi
        [[ "${attempt}" -lt 4 ]] && sleep "$((RETRY_SLEEP * attempt))"
    done
    return 1
}

# gh, retried; a read that still fails stops the gate with exit 7.
gh_retry() {
    gh_try "$@" || die 7 "GitHub didn't answer: gh $* -- ${LAST_ERROR:-no message}"
}

# Takes the PID file, atomically. Exit 3 if a live gate holds it; a stale one (its process gone, or not a gate)
# is taken over.
take_pidfile() {
    local pidfile="$1" attempt other
    for attempt in 1 2; do
        if (set -o noclobber; echo "$$" >"${pidfile}") 2>/dev/null; then
            PIDFILE="${pidfile}"
            return 0
        fi
        other="$(cat "${pidfile}" 2>/dev/null || true)"
        if [[ "${other}" =~ ^[0-9]+$ ]] && kill -0 "${other}" 2>/dev/null &&
            ps -o args= -p "${other}" 2>/dev/null | grep -q 'pr-gate'; then
            die 3 "a gate is already running for #${PR} (PID ${other}, ${pidfile})"
        fi
        [[ "${attempt}" -eq 1 ]] && rm -f "${pidfile}"
    done
    die 3 "another gate took ${pidfile} first"
}

# The benchmark rule for a `performance` pull request (#4962): sets HEAVY to "pass" or "wait", or stops the gate
# with exit 1 on failed benchmarks. Reads PR, REPO, BASE, HEAD_REF, HEAD_SHA and HEAVY_RECORD.
heavy_checks() {
    HEAVY="pass"
    local labelled
    labelled="$(gh_retry pr view "${PR}" --repo "${REPO}" --json labels --jq '[(.labels // [])[].name] | index("performance") != null')"
    [[ "${labelled}" == "true" ]] || return 0

    # Heavy Checks runs on the branch, newest first: "id<SEP>sha<SEP>status<SEP>url" per line.
    local runs
    runs="$(gh_retry run list --repo "${REPO}" --workflow "${HEAVY_WORKFLOW}" --branch "${HEAD_REF}" --limit 50 \
        --json databaseId,headSha,status,createdAt,url \
        --jq 'sort_by(.createdAt) | reverse | .[] | [.databaseId, .headSha, .status, .url] | map(tostring) | join("\u001f")')"

    # A finished run is judged by its benchmark jobs, not its conclusion: a run whose scope skipped them (coverage,
    # windows-asan) says nothing, and a coverage failure says nothing about speed (#4964 review).
    local id sha status url verdict
    while IFS="${SEP}" read -r id sha status url; do
        [[ "${sha}" == "${HEAD_SHA}" ]] || continue
        if [[ "${status}" != "completed" ]]; then
            log "Heavy Checks is running on this head (${url}); waiting"
            HEAVY="wait"
            return 0
        fi
        verdict="$(benchmark_verdict "${id}")"
        case "${verdict}" in
            pass) log "Heavy Checks' benchmarks passed on this head (${url})"; return 0 ;;
            fail) die 1 "Heavy Checks' benchmarks failed on head ${HEAD_SHA:0:8}, a performance pull request's benchmark gate (${url})" ;;
            *) ;; # this run didn't benchmark: an older one on the head may have
        esac
    done <<<"${runs}"

    # None on this head: a pass on an earlier one carries over when that head is an ancestor of this one and the pull
    # request's own changes are the same at both, file for file and blob for blob: only main came in since.
    local own_now="" tried=" "
    while IFS="${SEP}" read -r id sha status url; do
        [[ -n "${sha}" && "${sha}" != "${HEAD_SHA}" && "${status}" == "completed" && "${tried}" != *" ${sha} "* ]] || continue
        tried+="${sha} "
        verdict="$(benchmark_verdict "${id}")"
        [[ "${verdict}" == "pass" ]] || continue
        local relation own_then
        # Not gh_retry: an old head GitHub no longer has (a force-push) answers 404, which only means it can't carry
        # over. Any failure here just dispatches a fresh run.
        relation="$("${GH}" api "repos/${REPO}/compare/${sha}...${HEAD_SHA}" --jq .status 2>/dev/null)" || continue
        [[ "${relation}" == "ahead" ]] || continue
        if [[ -z "${own_now}" ]]; then
            own_now="$(own_changes "${HEAD_SHA}")" || break
        fi
        own_then="$(own_changes "${sha}")" || continue
        if [[ "${own_then}" == "${own_now}" ]]; then
            log "Heavy Checks' benchmarks passed on ${sha:0:8}, and this pull request's own changes are the same since (${url}); it carries over"
            return 0
        fi
    done <<<"${runs}"

    # Nothing to go on: dispatch one and wait for it. Every run on this head has finished without benchmarking (one
    # still going returned above), so the record keeps the newest of those runs' ids at each dispatch: "sha id" per
    # line. A newer one finished since means that run ended without a verdict (push-scope failed, or concurrency
    # cancelled it), and it's dispatched again, up to HEAVY_DISPATCHES times, rather than waited for until the
    # timeout (#5237). Ids, not a count: GitHub's run ids only grow, and a count stops growing once the listing is
    # full (#5262 review).
    HEAVY="wait"
    local newest=0 dispatched=0 last_id=0 rec_sha rec_id
    while IFS="${SEP}" read -r id sha status url; do
        [[ "${sha}" == "${HEAD_SHA}" && "${id}" =~ ^[0-9]+$ ]] || continue
        ((id <= newest)) || newest="${id}"
    done <<<"${runs}"
    if [[ -f "${HEAVY_RECORD}" ]]; then
        # A line from before #5237 has no id: read as 0, so any finished run on the head counts as newer.
        while read -r rec_sha rec_id; do
            [[ "${rec_sha}" == "${HEAD_SHA}" ]] || continue
            dispatched=$((dispatched + 1))
            rec_id="${rec_id%$'\r'}" # a record an older pr-gate.ps1 wrote has CRLF line ends
            [[ "${rec_id}" =~ ^[0-9]+$ ]] && last_id="${rec_id}" || last_id=0
        done <"${HEAVY_RECORD}"
    fi
    if ((dispatched > 0)) && ((newest <= last_id)); then
        log "waiting for the Heavy Checks run dispatched on this head to start"
        return 0
    fi
    if ((dispatched >= HEAVY_DISPATCHES)); then
        die 1 "Heavy Checks ran ${dispatched} time(s) on head ${HEAD_SHA:0:8} and never benchmarked it; look at its runs (scope benchmark) on ${HEAD_REF}"
    fi
    gh_retry workflow run "${HEAVY_WORKFLOW}" --repo "${REPO}" --ref "${HEAD_REF}" -f scope=benchmark >/dev/null
    echo "${HEAD_SHA} ${newest}" >>"${HEAVY_RECORD}"
    if ((dispatched > 0)); then
        log "performance: the Heavy Checks run dispatched on this head finished without benchmarking; dispatched another (${HEAD_REF}), waiting"
    else
        log "performance: no Heavy Checks benchmarks on this head; dispatched a run (scope benchmark) on ${HEAD_REF}, waiting"
    fi
}

# pass, fail or none for Heavy Checks run $1's benchmarks: its benchmark-regression job, and the second runner when
# that ran. "none" when the run's scope skipped them.
benchmark_verdict() {
    # shellcheck disable=SC2016 # $j, $first and $second are jq variables
    gh_retry run view "$1" --repo "${REPO}" --json jobs --jq '
        (.jobs | map({(.name): (.conclusion // "")}) | add // {}) as $j
        | ($j["benchmark-regression"] // "skipped") as $first
        | ($j["benchmark-second-runner"] // "skipped") as $second
        | if ($first == "skipped" or $first == "") then "none"
          elif $first != "success" then "fail"
          elif ($second == "success" or $second == "skipped" or $second == "") then "pass"
          else "fail" end'
}

# The pull request's own changes at head $1, from its merge base with BASE: "file<TAB>blob" per line, sorted. Fails
# on no answer, and at the compare API's file limit, where the list would be cut short.
own_changes() {
    local listed count
    listed="$("${GH}" api "repos/${REPO}/compare/${BASE}...$1" --jq '(.files | length), (.files[] | "\(.filename)\t\(.sha // "")")' 2>/dev/null)" ||
        return 1
    count="$(head -n1 <<<"${listed}")"
    [[ "${count}" =~ ^[0-9]+$ && "${count}" -gt 0 && "${count}" -lt "${COMPARE_FILE_LIMIT}" ]] || return 1
    tail -n +2 <<<"${listed}" | LC_ALL=C sort
}

main() {
    PR=""
    local merge=true any_author=false max_reruns=3 timeout_min=120 repo=""
    INTERVAL=60
    RETRY_SLEEP="${TASKSMACK_AGENT_RETRY_SLEEP:-10}"
    GH="${GH:-gh}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --no-merge) merge=false; shift ;;
            --any-author) any_author=true; shift ;;
            --max-reruns) max_reruns="${2:?--max-reruns needs a number}"; shift 2 ;;
            --timeout) timeout_min="${2:?--timeout needs minutes}"; shift 2 ;;
            --interval) INTERVAL="${2:?--interval needs seconds}"; shift 2 ;;
            --repo) repo="${2:?--repo needs OWNER/NAME}"; shift 2 ;;
            -h | --help) usage; exit 0 ;;
            -*) usage >&2; die 2 "unknown option $1" ;;
            *) [[ -z "${PR}" ]] || die 2 "one pull request at a time"; PR="$1"; shift ;;
        esac
    done
    [[ "${PR}" =~ ^[0-9]+$ ]] || { usage >&2; die 2 "give a pull request number"; }
    for value in "${max_reruns}" "${timeout_min}" "${INTERVAL}"; do
        [[ "${value}" =~ ^[0-9]+$ ]] || die 2 "not a whole number: ${value}"
    done
    ERRFILE="$(mktemp)"
    trap cleanup EXIT
    # Stopped by a signal, the gate exits through the EXIT trap too, so the labels it put on come off, and its exit
    # code says which signal (128 + its number).
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    if [[ -z "${repo}" ]]; then
        repo="$(gh_retry repo view --json nameWithOwner --jq .nameWithOwner)"
    fi
    [[ "${repo}" =~ ^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$ ]] || die 2 "not OWNER/NAME: ${repo}"
    REPO="${repo}"
    local script_dir
    script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

    # One gate per pull request of a repository.
    local state="${TASKSMACK_AGENT_STATE:-${XDG_STATE_HOME:-${HOME}/.local/state}/tasksmack-agent}"
    mkdir -p "${state}"
    local key="${repo//\//_}-${PR}"
    take_pidfile "${state}/gate-${key}.pid"

    # 1. What the gate refuses outright.
    local info state_pr draft head_ref head_sha base changed author held
    info="$(gh_retry pr view "${PR}" --repo "${repo}" --json state,isDraft,headRefName,headRefOid,baseRefName,changedFiles,author,labels \
        --jq '[.state, .isDraft, .headRefName, .headRefOid, .baseRefName, .changedFiles, .author.login, any(.labels[]?; .name == "held by gate")] | map(tostring) | join("\u001f")')"
    IFS="${SEP}" read -r state_pr draft head_ref head_sha base changed author held <<<"${info}"
    [[ "${state_pr}" == "OPEN" ]] || die 2 "#${PR} is ${state_pr}, not open"
    [[ "${draft}" == "false" ]] || die 2 "#${PR} is a draft"
    [[ "${head_ref}" != "main" && "${head_ref}" != release/* ]] || die 2 "#${PR}'s head is ${head_ref}: never gate main or a release branch itself"
    [[ "${changed}" =~ ^[0-9]+$ && "${changed}" -gt 0 ]] || die 2 "#${PR} changes no files (an empty branch)"
    if ! "${any_author}"; then
        local me
        me="$(gh_retry api user --jq .login)"
        [[ "${author}" == "${me}" ]] || die 2 "#${PR} was opened by ${author}, not ${me}: merging it needs the maintainer's go-ahead (--any-author)"
    fi
    # Left on by a gate that was killed. This one puts it back if it has to wait too.
    if [[ "${held}" == "true" ]]; then
        HELD=1
        release_hold
    fi
    log "head ${head_sha:0:8} (${head_ref} -> ${base})"

    # The checks the base branch's ruleset requires: each must be among the head's checks.
    # Read into a variable first: a die inside a process substitution wouldn't stop the gate.
    local required=() required_list
    required_list="$(gh_retry api "repos/${repo}/rules/branches/${base}" \
        --jq '[.[] | select(.type == "required_status_checks") | .parameters.required_status_checks[].context] | unique | .[]')"
    [[ -z "${required_list}" ]] || mapfile -t required <<<"${required_list}"

    # 2 and 3. Checks on the current head, then threads, conflicts and the lock; any change goes round again.
    local deadline=$((SECONDS + timeout_min * 60))
    HEAD_REF="${head_ref}"
    BASE="${base}"
    HEAVY_RECORD="${state}/heavy-${key}"
    local reruns_file="${state}/reruns-${key}" green_polls=0 lock_since="" lock_holders="" check_failures=0 checks_err="${state}/checks-err-${key}"
    while true; do
        local now now_head now_state
        now="$(gh_retry pr view "${PR}" --repo "${repo}" --json headRefOid,state --jq '[.headRefOid, .state] | join("\u001f")')"
        IFS="${SEP}" read -r now_head now_state <<<"${now}"
        # Auto-merge turned on before the gate may land it first (#5035): GitHub then never says whether it merges
        # cleanly, so nothing below would end the wait.
        if [[ "${now_state}" == "MERGED" ]]; then
            log "merged"
            return 0
        fi
        [[ "${now_state}" != "CLOSED" ]] || die 2 "#${PR} was closed before it merged"
        if [[ "${now_head}" != "${head_sha}" ]]; then
            log "the head moved to ${now_head:0:8}; gating that"
            release_hold
            head_sha="${now_head}"
            green_polls=0
        fi
        local checks checks_status=0
        # gh pr checks exits non-zero while checks are pending or failing, so its status isn't the answer: its JSON
        # is. "No checks reported" is pending (read again next poll). Anything else with no output is GitHub not
        # answering: CHECKS_TRIES of those in a row stop the gate with exit 7, its last error kept (#4954 review).
        checks="$("${GH}" pr checks "${PR}" --repo "${repo}" --json name,workflow,bucket,startedAt,link \
            --jq 'group_by(.workflow + "/" + .name) | map(max_by(.startedAt)) | .[] | [.bucket, .workflow, .name, .link] | map(tostring) | join("\u001f")' \
            2>"${checks_err}")" || checks_status=$?
        # A gh without pr checks --json (Ubuntu's 2.46 package) won't answer however often it's asked (#5248).
        if [[ "${checks_status}" -ne 0 ]] && grep -q 'unknown flag: --json' "${checks_err}" 2>/dev/null; then
            rm -f "${checks_err}"
            die 2 "this gh ($("${GH}" --version 2>/dev/null | head -n1)) has no 'pr checks --json', which the gate reads checks with: install a current gh (GitHub's own apt repository; Ubuntu's package lags)"
        fi
        if [[ "${checks_status}" -ne 0 && -z "${checks}" ]] && ! grep -qi 'no checks reported' "${checks_err}" 2>/dev/null; then
            check_failures=$((check_failures + 1))
            if ((check_failures >= CHECKS_TRIES)); then
                local said
                # The first line that says something: gh's usage text after an error ends in a blank line (#5248).
                said="$(grep -m1 -v '^[[:space:]]*$' "${checks_err}" 2>/dev/null || true)"
                rm -f "${checks_err}"
                die 7 "GitHub didn't answer: gh pr checks ${PR} -- ${said:-no message}"
            fi
        else
            check_failures=0
        fi
        rm -f "${checks_err}"
        local pending=0 other_pending=0 failed=() names=() bucket workflow name link
        while IFS="${SEP}" read -r bucket workflow name link; do
            [[ -n "${bucket}" ]] || continue
            names+=("${name}")
            case "${bucket}" in
                pass | skipping) ;;
                pending)
                    pending=$((pending + 1))
                    [[ "${name}" == benchmark-regression || "${name}" == benchmark-second-runner ]] || other_pending=$((other_pending + 1))
                    ;;
                *) failed+=("${workflow:+${workflow} / }${name}${SEP}${link}") ;;
            esac
        done <<<"${checks}"
        local missing=() want
        for want in "${required[@]}"; do
            printf '%s\n' "${names[@]}" | grep -qxF -- "${want}" || missing+=("${want}")
        done

        if [[ -z "${checks}" || "${pending}" -gt 0 ]]; then
            green_polls=0
            # Heavy Checks' benchmarks, already running when the gate started, are all that's left.
            [[ "${pending}" -eq 0 || "${other_pending}" -gt 0 ]] || hold
        elif [[ "${#failed[@]}" -gt 0 ]]; then
            green_polls=0
            # Every failure is classified before anything is rerun: one real failure stops the gate. An aggregate
            # job's failure (CI Success) follows from another job's in the same run, so it's left to that one.
            local entry run_ids=() real=() derived=() failed_runs=()
            for entry in "${failed[@]}"; do
                failed_runs+=("$(sed -nE 's#.*/actions/runs/([0-9]+).*#\1#p' <<<"${entry#*"${SEP}"}")")
            done
            for entry in "${failed[@]}"; do
                local label="${entry%%"${SEP}"*}" url="${entry#*"${SEP}"}"
                local run_id job_id
                run_id="$(sed -nE 's#.*/actions/runs/([0-9]+).*#\1#p' <<<"${url}")"
                job_id="$(sed -nE 's#.*/job/([0-9]+).*#\1#p' <<<"${url}")"
                if [[ -z "${run_id}" || -z "${job_id}" ]]; then
                    real+=("${label}: not an Actions job (${url:-no link})")
                    continue
                fi
                local job_log verdict status=0
                if ! job_log="$(gh_try run view "${run_id}" --repo "${repo}" --job "${job_id}" --log-failed)"; then
                    real+=("${label}: its log couldn't be read ($(grep -v '^[[:space:]]*$' "${ERRFILE}" | tail -n 1 || true)) (${url})")
                    continue
                fi
                # A job cancelled at its timeout has no failed step's log: read the whole job's instead.
                if [[ ! "${job_log}" =~ [^[:space:]] ]] &&
                    ! job_log="$(gh_try run view "${run_id}" --repo "${repo}" --job "${job_id}" --log)"; then
                    real+=("${label}: its log couldn't be read ($(grep -v '^[[:space:]]*$' "${ERRFILE}" | tail -n 1 || true)) (${url})")
                    continue
                fi
                verdict="$(bash "${script_dir}/classify-failure.sh" <<<"${job_log}")" || status=$?
                case "${status}" in
                    0)
                        log "${label}: ${verdict}"
                        [[ " ${run_ids[*]} " == *" ${run_id} "* ]] || run_ids+=("${run_id}")
                        ;;
                    3) derived+=("${label}${SEP}${run_id}${SEP}${url}${SEP}${verdict}") ;;
                    *) real+=("${label}: ${verdict} (${url})") ;;
                esac
            done
            for entry in "${derived[@]}"; do
                local d_label d_run d_url d_verdict
                IFS="${SEP}" read -r d_label d_run d_url d_verdict <<<"${entry}"
                # Another failed job in the same run explains it; alone in its run, it's a real failure.
                if [[ "$(printf '%s\n' "${failed_runs[@]}" | grep -cxF -- "${d_run}")" -gt 1 ]]; then
                    log "${d_label}: follows from another failed job in run ${d_run}"
                else
                    real+=("${d_label}: ${d_verdict}, and no other job in its run failed (${d_url})")
                fi
            done
            if [[ "${#real[@]}" -gt 0 ]]; then
                printf 'pr-gate #%s: failed:\n' "${PR}" >&2
                printf '  %s\n' "${real[@]}" >&2
                exit 1
            fi
            local done_reruns
            done_reruns="$(grep -c "^${head_sha}$" "${reruns_file}" 2>/dev/null || true)"
            if [[ "${done_reruns:-0}" -ge "${max_reruns}" ]]; then
                die 1 "head ${head_sha:0:8} still fails after ${done_reruns} reruns of its infrastructure failures"
            fi
            local rerun_id
            for rerun_id in "${run_ids[@]}"; do
                log "rerunning the failed jobs of run ${rerun_id}"
                gh_retry run rerun "${rerun_id}" --repo "${repo}" --failed >/dev/null
            done
            echo "${head_sha}" >>"${reruns_file}"
        elif [[ "${#missing[@]}" -gt 0 ]]; then
            green_polls=0
            log "waiting for required check(s) not reported yet: ${missing[*]}"
        else
            green_polls=$((green_polls + 1))
            if [[ "${green_polls}" -ge 2 ]]; then
                log "every check passed"
                # Review threads, every page.
                local owner="${repo%%/*}" name_only="${repo#*/}" unresolved=0 count pages
                # shellcheck disable=SC2016 # $owner, $name, $number and $endCursor are GraphQL variables
                pages="$(gh_retry api graphql --paginate -F owner="${owner}" -F name="${name_only}" -F number="${PR}" -f query='
                    query($owner: String!, $name: String!, $number: Int!, $endCursor: String) {
                      repository(owner: $owner, name: $name) { pullRequest(number: $number) {
                        reviewThreads(first: 100, after: $endCursor) {
                          nodes { isResolved } pageInfo { hasNextPage endCursor } } } } }' \
                    --jq '[.data.repository.pullRequest.reviewThreads.nodes[] | select(.isResolved | not)] | length')"
                while read -r count; do
                    [[ "${count}" =~ ^[0-9]+$ ]] && unresolved=$((unresolved + count))
                done <<<"${pages}"
                [[ "${unresolved}" -eq 0 ]] || die 4 "#${PR} has ${unresolved} unresolved review thread(s)"

                local merge_info mergeable merge_head
                merge_info="$(gh_retry pr view "${PR}" --repo "${repo}" --json mergeable,headRefOid --jq '[.mergeable, .headRefOid] | join("\u001f")')"
                IFS="${SEP}" read -r mergeable merge_head <<<"${merge_info}"
                if [[ "${merge_head}" != "${head_sha}" ]]; then
                    log "the head moved to ${merge_head:0:8}; gating that"
                    release_hold
                    head_sha="${merge_head}"
                    green_polls=0
                elif [[ "${mergeable}" == "CONFLICTING" ]]; then
                    die 5 "#${PR} has a merge conflict with ${base}"
                elif [[ "${mergeable}" != "MERGEABLE" ]]; then
                    log "GitHub hasn't worked out whether it merges cleanly (${mergeable:-no answer}); waiting"
                else
                    # Every set -e check applies here, outside any condition, so a read that fails stops the gate.
                    HEAD_SHA="${head_sha}"
                    heavy_checks
                    [[ "${HEAVY}" != "pass" ]] || release_hold
                    if [[ "${HEAVY}" != "pass" ]]; then
                        hold # a performance pull request's Heavy Checks run is still to come or still running
                    elif ! "${merge}"; then
                        log "ready (--no-merge: not queued)"
                        return 0
                    else
                        local holders
                        holders="$(gh_retry pr list --repo "${repo}" --state open --label merging --json number --jq '.[].number')"
                        holders="$(grep -vx "${PR}" <<<"${holders}" | tr '\n' ' ' || true)"
                        if [[ -z "${holders// /}" ]]; then
                            break
                        fi
                        # The wait is per holder (#5237): a new one gets the whole wait, not what's left of the last's.
                        if [[ "${holders}" != "${lock_holders}" ]]; then
                            lock_holders="${holders}"
                            lock_since="${SECONDS}"
                        fi
                        if ((SECONDS - lock_since >= LOCK_WAIT_SECONDS)); then
                            log "#${holders% } has held the merging lock for $((LOCK_WAIT_SECONDS / 60)) min; going ahead"
                            break
                        fi
                        log "waiting for #${holders% } to finish merging (the merging lock)"
                    fi
                fi
            fi
        fi
        [[ "${SECONDS}" -lt "${deadline}" ]] || die 6 "timed out after ${timeout_min} min with ${pending} check(s) pending"
        sleep "${INTERVAL}"
    done

    # Merge: take the lock, queue the merge for the head that was checked, and hold the lock until it merges.
    gh_retry pr edit "${PR}" --repo "${repo}" --add-label merging >/dev/null
    LOCKED=1
    gh_retry pr merge "${PR}" --repo "${repo}" --auto --squash --match-head-commit "${head_sha}" >/dev/null
    log "ready; auto-merge is on (squash, head ${head_sha:0:8})"
    local lock_deadline=$((SECONDS + LOCK_MINUTES * 60))
    while ((SECONDS < lock_deadline)); do
        now_state="$(gh_try pr view "${PR}" --repo "${repo}" --json state --jq .state || true)"
        if [[ "${now_state}" == "MERGED" ]]; then
            log "merged"
            return 0
        fi
        [[ "${now_state}" != "CLOSED" ]] || die 2 "#${PR} was closed before it merged"
        sleep "${INTERVAL}"
    done
    log "not merged within ${LOCK_MINUTES} min; auto-merge stays on, and the merging lock is released"
}

# One line, so bash has read the exit before main runs: after main returns it reads nothing more from this file,
# which may have been edited or switched to another branch in the meantime (#5262).
main "$@"; exit
