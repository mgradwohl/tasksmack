#!/usr/bin/env bash
# The pinned LLVM release's backup artifact (#4982), for setup-llvm with expect-release.
#
# The release's .debs live in the Actions cache under KEY (Linux-llvm-debs-<release>-...). GitHub evicts
# caches under quota pressure, and apt.llvm.org serves only its newest release, so an evicted entry left a
# release unable to install its pinned LLVM (#4972). llvm-cache-warm.yml and release.yml's main runs also
# upload the .debs as a workflow artifact named llvm-debs-backup-<KEY>, which no cache eviction reaches; it
# expires only after its retention (90 days), and the warm job uploads a fresh one well before that.
#
# This finds the newest unexpired backup a run on main uploaded and, when CACHE_HIT isn't 'true', restores
# its .debs into CACHE_DIR, where install-llvm.sh installs them as it would a cache hit. setup-llvm's "Assert
# the LLVM release" step then checks the release and that every package is one build, as for the cache.
#
# Environment: REPO (owner/name), KEY, CACHE_DIR, CACHE_HIT ('true' after a cache hit), GH_TOKEN (needs
# actions: read; without it the lookup fails, and the job goes on as it would with no backup), GITHUB_OUTPUT.
# Outputs: restored=true|false, backup-age-days=<whole days since the newest backup's upload>|none|unknown (none:
# there is no backup; unknown: the lookup failed, so whether one exists isn't known).
# Test hooks: GH (the gh command, default gh), NOW_EPOCH (the current time, in seconds).
set -euo pipefail

REPO="${REPO:?}"
KEY="${KEY:?}"
CACHE_DIR="${CACHE_DIR:?}"
CACHE_HIT="${CACHE_HIT:-false}"
OUTPUT="${GITHUB_OUTPUT:-/dev/null}"
GH="${GH:-gh}"
NAME="llvm-debs-backup-${KEY}"

finish() {
  echo "restored=$1" >> "$OUTPUT"
  echo "backup-age-days=$2" >> "$OUTPUT"
  exit 0
}

# The newest unexpired backup a run of this repository's own main branch uploaded, as "<id> <created_at>".
# A fork's pull request from the fork's own main also reports head_branch main, and its run executes the fork's
# workflow, so only a run whose head is this repository is a candidate. A run of a tag named main reports
# head_branch main too (#5216), and a tag needs only write access, not a push to the protected branch: so a
# candidate is trusted only when its run's commit is on the main branch's history, asked of the branch's own
# ref (heads/main, which a tag can't answer for). The newest few candidates are tried, newest first.
errors="${RUNNER_TEMP:-/tmp}/llvm-debs-backup-$$.err"
if ! candidates=$("$GH" api "repos/${REPO}/actions/artifacts?name=${NAME}&per_page=100" \
  --jq '[.artifacts[] | select(.expired | not) | select(.workflow_run.head_branch == "main")
         | select(.workflow_run.head_repository_id == .workflow_run.repository_id)]
        | sort_by(.created_at) | reverse | .[:5][] | "\(.id) \(.workflow_run.head_sha) \(.created_at)"' 2> "$errors") \
  || ! main_sha=$("$GH" api "repos/${REPO}/git/ref/heads/main" --jq '.object.sha' 2> "$errors"); then
  echo "::notice::Couldn't look up the LLVM .deb backup ${NAME} (does the job grant actions: read?): $(cat "$errors")"
  rm -f "$errors"
  finish false unknown
fi
rm -f "$errors"
listing=""
unverified=false # a compare that failed: whether that candidate is on main isn't known
while read -r cand_id cand_sha cand_created; do
  [[ -n "${cand_id:-}" ]] || continue
  if [[ ! "${cand_sha:-}" =~ ^[0-9a-f]{40}$ ]]; then
    continue
  fi
  # On main's history: main's head is that commit, or is ahead of it with nothing of its own (ahead, not diverged).
  if [[ "$cand_sha" == "$main_sha" ]]; then
    listing="${cand_id} ${cand_created}"
    break
  fi
  if ! status=$("$GH" api "repos/${REPO}/compare/${cand_sha}...${main_sha}" --jq '.status' 2>/dev/null); then
    echo "::notice::Couldn't check whether LLVM .deb backup artifact ${cand_id}'s commit ${cand_sha} is on main."
    unverified=true
    continue
  fi
  if [[ "$status" == "ahead" ]]; then
    listing="${cand_id} ${cand_created}"
    break
  fi
  echo "::notice::Not using LLVM .deb backup artifact ${cand_id}: its run's commit ${cand_sha} isn't on main's history."
done <<< "$candidates"
# None trusted, and one couldn't be checked: unknown, as a failed listing is, so the cache warm doesn't take it for
# "no backup" and upload another.
if [[ -z "$listing" && "$unverified" == "true" ]]; then
  finish false unknown
fi
if [[ -z "$listing" ]]; then
  echo "No LLVM .deb backup ${NAME} from main."
  finish false none
fi
read -r id created <<< "$listing"
if [[ ! "$id" =~ ^[0-9]+$ ]] || ! created_epoch=$(date -u -d "$created" +%s 2>/dev/null); then
  echo "::notice::Couldn't read the LLVM .deb backup lookup's answer: ${listing}"
  finish false unknown
fi
now="${NOW_EPOCH:-$(date -u +%s)}"
age_days=$(((now - created_epoch) / 86400))
echo "Newest LLVM .deb backup: ${NAME} (artifact ${id}, uploaded ${created}, ${age_days} days ago)."

if [[ "$CACHE_HIT" == "true" ]]; then
  finish false "$age_days"
fi

zip="${RUNNER_TEMP:-/tmp}/llvm-debs-backup-$$.zip"
trap 'rm -f "$zip"' EXIT
if ! "$GH" api "repos/${REPO}/actions/artifacts/${id}/zip" > "$zip"; then
  echo "::warning::The LLVM package cache missed and downloading its backup ${NAME} (artifact ${id}) failed."
  finish false "$age_days"
fi
if ! mkdir -p "$CACHE_DIR"; then
  finish false "$age_days"
fi
# Only top-level .deb files: the backup holds nothing else, and a path with a directory in it is refused.
if ! python3 -I - "$zip" "$CACHE_DIR" <<'PY'
import pathlib, sys, zipfile
archive, dest = sys.argv[1], pathlib.Path(sys.argv[2])
with zipfile.ZipFile(archive) as z:
    names = z.namelist()
    if not names or any("/" in n or "\\" in n or not n.endswith(".deb") for n in names):
        sys.exit(f"unexpected entries in the backup: {names}")
    for n in names:
        (dest / n).write_bytes(z.read(n))
print(f"Restored {len(names)} .debs from the backup.")
PY
then
  echo "::warning::The LLVM .deb backup ${NAME} (artifact ${id}) isn't a plain set of .debs; not using it."
  find "$CACHE_DIR" -maxdepth 1 -name '*.deb' -delete
  finish false "$age_days"
fi
echo "::warning::The LLVM package cache missed; installing LLVM from its backup ${NAME}, uploaded ${created}."
finish true "$age_days"
