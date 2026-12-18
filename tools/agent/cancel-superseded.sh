#!/usr/bin/env bash
# tools/agent/cancel-superseded.sh -- Cancel a pull request's Actions runs that are still queued or running for a
# commit that is no longer its head (#4134, #4512), so a push doesn't leave the old commit's CI spending minutes.
#
# Usage:
#   tools/agent/cancel-superseded.sh [--dry-run] [--repo OWNER/NAME] <PR number>
#
# Only runs on the pull request's own branch whose commit isn't its current head are cancelled; the head's runs,
# and every other branch's, are left alone. Runs are found by branch name and kept only when their head is in this
# repository, so a fork's same-named branch is never touched (#5237). It refuses a pull request from a fork and one
# whose head is `main` or `release/*`.
# --dry-run prints what it would cancel. GH overrides the gh executable.
# Exits 0 when done (or nothing needed cancelling), 2 on a usage error or a refused pull request, 7 when GitHub
# couldn't be reached or a run that's still going couldn't be cancelled. The head is read again after the runs are
# listed, so a push in between keeps its new runs.

set -euo pipefail

# The unit separator, not a tab: a tab is IFS whitespace to `read`, so an empty field would vanish.
readonly SEP=$'\x1f'

main() {
    local pr="" repo="" dry_run=false
    local gh="${GH:-gh}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --dry-run) dry_run=true; shift ;;
            --repo) repo="${2:?--repo needs OWNER/NAME}"; shift 2 ;;
            -h | --help) sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed -E 's/^# ?//'; exit 0 ;;
            -*) echo "cancel-superseded: unknown option $1" >&2; exit 2 ;;
            *) [[ -z "${pr}" ]] || { echo "cancel-superseded: one pull request at a time" >&2; exit 2; }; pr="$1"; shift ;;
        esac
    done
    [[ "${pr}" =~ ^[0-9]+$ ]] || { echo "cancel-superseded: give a pull request number" >&2; exit 2; }
    if [[ -z "${repo}" ]]; then
        repo="$("${gh}" repo view --json nameWithOwner --jq .nameWithOwner)" || exit 7
    fi

    local info head_ref head_sha cross
    info="$("${gh}" pr view "${pr}" --repo "${repo}" --json headRefName,headRefOid,isCrossRepository \
        --jq '[.headRefName, .headRefOid, .isCrossRepository] | map(tostring) | join("\u001f")')" || exit 7
    IFS="${SEP}" read -r head_ref head_sha cross <<<"${info}"
    [[ -n "${head_ref}" && -n "${head_sha}" ]] || { echo "cancel-superseded: #${pr} has no head" >&2; exit 7; }
    if [[ "${cross}" != "false" ]]; then
        echo "cancel-superseded: #${pr} comes from a fork; its branch name could match this repository's runs" >&2
        exit 2
    fi
    if [[ "${head_ref}" == "main" || "${head_ref}" == release/* ]]; then
        echo "cancel-superseded: #${pr}'s head is ${head_ref}: never cancel that branch's runs" >&2
        exit 2
    fi

    # gh api's --jq takes no --arg, so the name goes into the filter: only characters a GitHub name can have.
    [[ "${repo}" =~ ^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$ ]] || { echo "cancel-superseded: not a repository name: ${repo}" >&2; exit 2; }
    # Only runs whose head is in this repository (#5237): a fork's pull request on a branch of the same name
    # (patch-1) lists under that name too, and its CI isn't this pull request's to cancel. gh run list can't say
    # which repository a run's head came from; the REST API's head_repository can. GitHub names ignore case.
    local runs
    runs="$("${gh}" api --method GET "repos/${repo}/actions/runs" -f branch="${head_ref}" -F per_page=100 \
        --jq '.workflow_runs[] | select((.head_repository.full_name // "" | ascii_downcase) == ("'"${repo}"'" | ascii_downcase)) | select(.status == "queued" or .status == "in_progress" or .status == "waiting" or .status == "pending" or .status == "requested") | [.id, .head_sha, .name] | map(tostring) | join("\u001f")')" || exit 7
    # The head again, after the list: a push in between must not have its own new runs cancelled as old ones.
    local now_head
    now_head="$("${gh}" pr view "${pr}" --repo "${repo}" --json headRefOid --jq .headRefOid)" || exit 7
    [[ -n "${now_head}" ]] || exit 7
    local id sha workflow count=0 failed=0
    while IFS="${SEP}" read -r id sha workflow; do
        [[ -n "${id}" && "${sha}" != "${head_sha}" && "${sha}" != "${now_head}" ]] || continue
        count=$((count + 1))
        if "${dry_run}"; then
            echo "would cancel ${workflow} run ${id} (commit ${sha:0:8})"
        elif "${gh}" run cancel "${id}" --repo "${repo}" >/dev/null 2>&1; then
            echo "cancelled ${workflow} run ${id} (commit ${sha:0:8})"
        elif [[ "$("${gh}" run view "${id}" --repo "${repo}" --json status --jq .status 2>/dev/null)" == "completed" ]]; then
            # It finished in the meantime, so there was nothing to cancel.
            echo "${workflow} run ${id} (commit ${sha:0:8}) finished before it could be cancelled"
        else
            echo "cancel-superseded: couldn't cancel ${workflow} run ${id} (commit ${sha:0:8})" >&2
            failed=$((failed + 1))
        fi
    done <<<"${runs}"
    echo "#${pr}: ${count} superseded run(s) on ${head_ref}; head is ${now_head:0:8}"
    [[ "${failed}" -eq 0 ]] || exit 7
}

# One line, so bash has read the exit before main runs: after main returns it reads nothing more from this file,
# which may have been edited or switched to another branch in the meantime (#5262).
main "$@"; exit
