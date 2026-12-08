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
#   --max-reruns N    Rerun a head's failed jobs at most N times, and only failures tools/agent/classify-failure.sh
#                     calls infrastructure (default 3). A real failure is never rerun.
#   --timeout MIN     Give up after MIN minutes of waiting (default 120).
#   --interval SEC    Seconds between polls (default 60).
#   --repo OWNER/NAME The repository (default: the one gh resolves for this checkout).
#   -h, --help        Show this help.
#
# What "ready" means, in order:
#   1. The pull request is open, not a draft, changes at least one file, and isn't from main or a release branch.
#   2. Every check on its current head finished, reading only the newest run of each check name, and each passed
#      or was skipped. A failure the classifier calls infrastructure (a runner lost, a download that failed, a
#      cache restored to the wrong drive) is rerun, up to --max-reruns times per head; any other failure stops
#      the gate. Every check counts, not only the ruleset's required ones: AGENTS.md asks for CI green.
#   3. No review thread is unresolved, and GitHub doesn't report a merge conflict.
# Then it runs `gh pr merge --auto --squash`, which merges when GitHub allows it, or adds the pull request to the
# merge queue once that's on (#3818). It never uses --admin, never pushes, and never updates the branch.
#
# A GitHub API call that fails is retried; the gate never merges on a failed read.
#
# One gate per pull request: a PID file in the state folder (TASKSMACK_AGENT_STATE, default
# $XDG_STATE_HOME/tasksmack-agent or ~/.local/state/tasksmack-agent) refuses a second one while the first runs.
# The rerun counts are kept there too. GH overrides the gh executable (tests use a stub).
#
# Exit codes: 0 ready (and queued to merge, unless --no-merge), 1 a real check failure, 2 usage error or a pull
# request the gate refuses, 3 a gate is already running for it, 4 unresolved review threads, 5 a merge conflict,
# 6 timed out waiting, 7 GitHub couldn't be reached.
#
# The body is one function called at the end, so bash has read the whole file before any of it runs: editing
# the script while a gate runs can't change what that gate does.

set -euo pipefail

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

# The PID file is removed on any exit, but only while it's still this gate's.
# shellcheck disable=SC2329 # run by the EXIT trap
remove_pidfile() {
    [[ -n "${PIDFILE:-}" && "$(cat "${PIDFILE}" 2>/dev/null)" == "$$" ]] && rm -f "${PIDFILE}"
    return 0
}

# gh, retried: a transient API failure is waited out, never read as an answer.
gh_retry() {
    local attempt output
    for attempt in 1 2 3 4; do
        if output="$("${GH}" "$@" 2>/dev/null)"; then
            printf '%s' "${output}"
            return 0
        fi
        [[ "${attempt}" -lt 4 ]] && sleep "$((RETRY_SLEEP * attempt))"
    done
    die 7 "GitHub didn't answer: gh $*"
}

main() {
    PR=""
    local merge=true max_reruns=3 timeout_min=120 repo=""
    INTERVAL=60
    RETRY_SLEEP="${TASKSMACK_AGENT_RETRY_SLEEP:-10}"
    GH="${GH:-gh}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --no-merge) merge=false; shift ;;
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
    if [[ -z "${repo}" ]]; then
        repo="$(gh_retry repo view --json nameWithOwner --jq .nameWithOwner)"
    fi
    [[ "${repo}" =~ ^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$ ]] || die 2 "not OWNER/NAME: ${repo}"
    local script_dir
    script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

    # One gate per pull request.
    local state="${TASKSMACK_AGENT_STATE:-${XDG_STATE_HOME:-${HOME}/.local/state}/tasksmack-agent}"
    mkdir -p "${state}"
    local pidfile="${state}/gate-${PR}.pid"
    if [[ -f "${pidfile}" ]]; then
        local other
        other="$(<"${pidfile}")"
        if [[ "${other}" =~ ^[0-9]+$ ]] && [[ "${other}" != "$$" ]] && kill -0 "${other}" 2>/dev/null; then
            die 3 "a gate is already running for #${PR} (PID ${other}, ${pidfile})"
        fi
    fi
    echo "$$" >"${pidfile}"
    PIDFILE="${pidfile}"
    trap remove_pidfile EXIT

    # 1. What the gate refuses outright.
    local info state_pr draft head_ref head_sha base changed
    info="$(gh_retry pr view "${PR}" --repo "${repo}" --json state,isDraft,headRefName,headRefOid,baseRefName,changedFiles \
        --jq '[.state, .isDraft, .headRefName, .headRefOid, .baseRefName, .changedFiles] | @tsv')"
    IFS=$'\t' read -r state_pr draft head_ref head_sha base changed <<<"${info}"
    [[ "${state_pr}" == "OPEN" ]] || die 2 "#${PR} is ${state_pr}, not open"
    [[ "${draft}" == "false" ]] || die 2 "#${PR} is a draft"
    [[ "${head_ref}" != "main" && "${head_ref}" != release/* ]] || die 2 "#${PR}'s head is ${head_ref}: never gate main or a release branch itself"
    [[ "${changed}" =~ ^[0-9]+$ && "${changed}" -gt 0 ]] || die 2 "#${PR} changes no files (an empty branch)"
    log "head ${head_sha:0:8} (${head_ref} -> ${base})"

    # 2. Checks on the current head: the newest run of each check name.
    local deadline=$((SECONDS + timeout_min * 60))
    local reruns_file="${state}/reruns-${PR}"
    while true; do
        local now_head
        now_head="$(gh_retry pr view "${PR}" --repo "${repo}" --json headRefOid --jq .headRefOid)"
        if [[ "${now_head}" != "${head_sha}" ]]; then
            log "the head moved to ${now_head:0:8}; gating that"
            head_sha="${now_head}"
        fi
        local checks
        # gh pr checks exits non-zero while checks are pending or failing, so its status isn't the answer: an empty
        # reply is (no checks yet), and is retried like any other read below.
        checks="$("${GH}" pr checks "${PR}" --repo "${repo}" --json name,workflow,bucket,startedAt,link \
            --jq 'group_by(.workflow + "/" + .name) | map(max_by(.startedAt)) | .[] | [.bucket, .workflow, .name, .link] | @tsv' \
            2>/dev/null || true)"
        local pending=0 failed=() bucket workflow name link
        while IFS=$'\t' read -r bucket workflow name link; do
            [[ -n "${bucket}" ]] || continue
            case "${bucket}" in
                pass | skipping) ;;
                pending) pending=$((pending + 1)) ;;
                *) failed+=("${workflow} / ${name}"$'\t'"${link}") ;;
            esac
        done <<<"${checks}"
        if [[ -z "${checks}" ]]; then
            pending=1
        elif [[ "${pending}" -eq 0 && "${#failed[@]}" -eq 0 ]]; then
            log "every check passed"
            break
        elif [[ "${pending}" -eq 0 ]]; then
            # Every failure is classified before anything is rerun: one real failure stops the gate.
            local entry run_ids=() real=()
            for entry in "${failed[@]}"; do
                local label="${entry%%$'\t'*}" url="${entry#*$'\t'}"
                local run_id job_id
                run_id="$(sed -nE 's#.*/actions/runs/([0-9]+).*#\1#p' <<<"${url}")"
                job_id="$(sed -nE 's#.*/job/([0-9]+).*#\1#p' <<<"${url}")"
                if [[ -z "${run_id}" || -z "${job_id}" ]]; then
                    real+=("${label}: not an Actions job (${url})")
                    continue
                fi
                local job_log verdict
                job_log="$(gh_retry run view "${run_id}" --repo "${repo}" --job "${job_id}" --log-failed)"
                if verdict="$(bash "${script_dir}/classify-failure.sh" <<<"${job_log}")"; then
                    log "${label}: ${verdict}"
                    [[ " ${run_ids[*]} " == *" ${run_id} "* ]] || run_ids+=("${run_id}")
                else
                    real+=("${label}: ${verdict} (${url})")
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
            local run_id
            for run_id in "${run_ids[@]}"; do
                log "rerunning the failed jobs of run ${run_id}"
                gh_retry run rerun "${run_id}" --repo "${repo}" --failed >/dev/null
            done
            echo "${head_sha}" >>"${reruns_file}"
        fi
        [[ "${SECONDS}" -lt "${deadline}" ]] || die 6 "timed out after ${timeout_min} min with ${pending} check(s) pending"
        sleep "${INTERVAL}"
    done

    # 3. Review threads and conflicts.
    local owner="${repo%%/*}" name_only="${repo#*/}" unresolved
    # shellcheck disable=SC2016 # $owner, $name and $number are GraphQL variables, not shell ones
    unresolved="$(gh_retry api graphql -F owner="${owner}" -F name="${name_only}" -F number="${PR}" -f query='
        query($owner: String!, $name: String!, $number: Int!) {
          repository(owner: $owner, name: $name) { pullRequest(number: $number) {
            reviewThreads(first: 100) { nodes { isResolved } } } } }' \
        --jq '[.data.repository.pullRequest.reviewThreads.nodes[] | select(.isResolved | not)] | length')"
    [[ "${unresolved}" == "0" ]] || die 4 "#${PR} has ${unresolved} unresolved review thread(s)"
    local mergeable
    mergeable="$(gh_retry pr view "${PR}" --repo "${repo}" --json mergeable --jq .mergeable)"
    [[ "${mergeable}" != "CONFLICTING" ]] || die 5 "#${PR} has a merge conflict with ${base}"

    if ! "${merge}"; then
        log "ready (--no-merge: not queued)"
        return 0
    fi
    gh_retry pr merge "${PR}" --repo "${repo}" --auto --squash >/dev/null
    log "ready; auto-merge is on (squash)"
}

main "$@"
exit
