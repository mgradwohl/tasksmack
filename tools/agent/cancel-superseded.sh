#!/usr/bin/env bash
# tools/agent/cancel-superseded.sh -- Cancel a pull request's Actions runs that are still queued or running for a
# commit that is no longer its head (#4134, #4512), so a push doesn't leave the old commit's CI spending minutes.
#
# Usage:
#   tools/agent/cancel-superseded.sh [--dry-run] [--repo OWNER/NAME] <PR number>
#
# Only runs on the pull request's own branch whose commit isn't its current head are cancelled; the head's runs,
# and every other branch's, are left alone. --dry-run prints what it would cancel. GH overrides the gh executable.
# Exits 0 when done (or nothing needed cancelling), 2 on a usage error, 7 when GitHub couldn't be reached.

set -euo pipefail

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

    local info head_ref head_sha
    info="$("${gh}" pr view "${pr}" --repo "${repo}" --json headRefName,headRefOid --jq '[.headRefName, .headRefOid] | @tsv')" || exit 7
    IFS=$'\t' read -r head_ref head_sha <<<"${info}"
    [[ -n "${head_ref}" && -n "${head_sha}" ]] || { echo "cancel-superseded: #${pr} has no head" >&2; exit 7; }

    local runs
    runs="$("${gh}" run list --repo "${repo}" --branch "${head_ref}" --limit 100 --json databaseId,headSha,status,workflowName \
        --jq '.[] | select(.status == "queued" or .status == "in_progress" or .status == "waiting" or .status == "pending" or .status == "requested") | [.databaseId, .headSha, .workflowName] | @tsv')" || exit 7
    local id sha workflow count=0
    while IFS=$'\t' read -r id sha workflow; do
        [[ -n "${id}" && "${sha}" != "${head_sha}" ]] || continue
        count=$((count + 1))
        if "${dry_run}"; then
            echo "would cancel ${workflow} run ${id} (commit ${sha:0:8})"
        else
            # A run that finished in the meantime can't be cancelled; that's fine.
            "${gh}" run cancel "${id}" --repo "${repo}" >/dev/null 2>&1 || true
            echo "cancelled ${workflow} run ${id} (commit ${sha:0:8})"
        fi
    done <<<"${runs}"
    echo "#${pr}: ${count} superseded run(s) on ${head_ref}; head is ${head_sha:0:8}"
}

main "$@"
exit
