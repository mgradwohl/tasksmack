#!/usr/bin/env bash
# tools/agent/classify-failure.sh -- Say whether a failed CI job's log is an infrastructure flake or a real failure
# (#4134, #4512). tools/agent/pr-gate.sh reruns only the flakes.
#
# Usage:
#   gh run view <run> --job <job> --log-failed | tools/agent/classify-failure.sh
#   tools/agent/classify-failure.sh <log file>
#
# Prints "infrastructure: <what matched>" and exits 0, "real: <why>" and exits 1, or "derived: <line>" and exits 3
# for an aggregate job (ci.yml's CI Success, OSV's) whose log only says which other jobs failed: the gate then
# judges those jobs instead. 2 on a usage error.
#
# A real failure wins: a log with a failed test, a compiler error or a failed build step is real whatever else it
# holds, so a flaky network can't hide a broken test. Infrastructure is a short list of what the runner, the
# network or a cache does on its own: a runner lost or shut down, a download or name lookup that failed, a 5xx
# or rate-limit reply, a full disk, an apt mirror mid-sync, and a cached tree restored to the wrong drive (#4895).
# A job the runner cancelled at its timeout counts too: the gate's rerun limit stops a real hang.
# Anything else is real, so a new kind of flake is reported, not rerun forever; add its pattern to
# failure-patterns.txt, which classify-failure.ps1 reads too.

set -euo pipefail

main() {
    local text
    case $# in
        0) text="$(cat)" ;;
        1)
            [[ "$1" != -h && "$1" != --help ]] || { sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed -E 's/^# ?//'; exit 0; }
            [[ -f "$1" ]] || { echo "classify-failure: no such file: $1" >&2; exit 2; }
            text="$(<"$1")"
            ;;
        *) echo "classify-failure: give one log file, or the log on stdin" >&2; exit 2 ;;
    esac

    # The patterns live in failure-patterns.txt, which classify-failure.ps1 reads too. Real failures first: each
    # is a test runner's or a build's own failure line; then infrastructure; the first line a pattern matches is
    # printed.
    local patterns_file entry kind pattern line
    patterns_file="$(dirname "${BASH_SOURCE[0]}")/failure-patterns.txt"
    [[ -f "${patterns_file}" ]] || { echo "classify-failure: no pattern file: ${patterns_file}" >&2; exit 2; }
    for kind in real infra; do
        while IFS= read -r entry || [[ -n "${entry}" ]]; do
            entry="${entry%$'\r'}"
            if [[ -z "${entry}" || "${entry}" == \#* || "${entry%% *}" != "${kind}" ]]; then
                continue
            fi
            pattern="${entry#* }"
            if [[ "${kind}" == real ]]; then
                if line="$(grep -m1 -E -- "${pattern}" <<<"${text}")"; then
                    echo "real: ${line:0:200}"
                    exit 1
                fi
            elif line="$(grep -m1 -i -E -- "${pattern}" <<<"${text}")"; then
                echo "infrastructure: ${line:0:200}"
                exit 0
            fi
        done <"${patterns_file}"
    done

    # An aggregate job's "<job> did not succeed: failure" lines, and nothing else it recognised.
    if line="$(grep -m1 -E -- 'did not succeed( or have an intentional skip)?: (failure|cancelled)' <<<"${text}")"; then
        echo "derived: ${line:0:200}"
        exit 3
    fi
    echo "real: no infrastructure pattern matched"
    exit 1
}

main "$@"
# shellcheck disable=SC2317 # main always exits; this exit is for a main that someday returns
exit
