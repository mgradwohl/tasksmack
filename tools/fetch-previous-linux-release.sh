#!/usr/bin/env bash
# fetch-previous-linux-release.sh -- Download and verify the last published release's .debs, for the upgrade check.
#
# Usage:
#   fetch-previous-linux-release.sh <version> <out dir>
#
# release.yml's fetch-previous-linux-release job runs this before validate-linux-upgrade-previous installs this
# run's .deb over the one it downloads (#4459): the upgrade most users take, from the release before this one, on
# both architectures. tools/fetch-previous-windows-release.ps1 does the same for the Windows installers (#3757),
# and this follows its rules:
#
# The previous release is the published one (not a draft or a pre-release) with the highest vX.Y.Z tag below
# <version>, the version being built: v0.11.1 for a 0.12.0 build, and v0.11.1 for a 0.11.2 build on release/0.11
# even once v0.12.0 is out, so the check is always an upgrade, never a downgrade. When there is none, or it ships
# no .deb (TaskSmack-<version>-Linux.deb, -linux-aarch64.deb), it says so with a ::notice:: and writes
# found=false: there is nothing to upgrade from, and the check is skipped.
#
# Otherwise it downloads the .debs it ships, SHA256SUMS and SHA256SUMS.bundle with gh release download, and checks
# them as the User Guide's "Verifying a Release" has users do: cosign verify-blob on the bundle, with the
# certificate pinned to this repository's release.yml at the release's own tag and to GitHub's OIDC issuer, then
# each .deb against its SHA256SUMS line. Any failure exits 1. A release with a .deb but no SHA256SUMS or bundle
# fails too, since it can't be verified that way.
#
# Writes found, tag, version, x64 and arm64 (each .deb's file name, empty when the release has none for that
# architecture) to $GITHUB_OUTPUT when it is set, and the same as key=value lines to <out dir>/previous-release.txt.
#
# Environment: GITHUB_REPOSITORY (owner/name) names the repository; GH (default gh) and COSIGN (default cosign) name
# the tools, for the tests.

set -uo pipefail

GH="${GH:-gh}"
COSIGN="${COSIGN:-cosign}"

fail() {
  echo "::error::fetch-previous-linux-release.sh: $*"
  exit 1
}

output() {
  if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
    echo "$1=$2" >> "$GITHUB_OUTPUT"
  fi
}

# "X Y Z" from a strict vX.Y.Z tag (no leading zeroes, as release.yml's validate requires), or nothing.
release_version() {
  if [[ "$1" =~ ^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]]; then
    echo "${BASH_REMATCH[1]} ${BASH_REMATCH[2]} ${BASH_REMATCH[3]}"
  fi
}

# Whether version a ("X Y Z") is below version b.
version_below() {
  local -a a b
  read -r -a a <<<"$1"
  read -r -a b <<<"$2"
  local i
  for i in 0 1 2; do
    if ((a[i] != b[i])); then
      ((a[i] < b[i]))
      return
    fi
  done
  return 1
}

if [[ $# -ne 2 ]]; then
  echo "Usage: $0 <version> <out dir>" >&2
  exit 2
fi
version="$1"
out_dir="$2"
build=$(release_version "v$version")
[[ -n "$build" ]] || fail "the version must be X.Y.Z with no leading v, not '$version'."
repo="${GITHUB_REPOSITORY:-}"
[[ -n "$repo" ]] || fail "GITHUB_REPOSITORY is unset."
if [[ -d "$out_dir" && -n "$(ls -A "$out_dir")" ]]; then
  fail "$out_dir isn't empty."
fi
mkdir -p "$out_dir" || fail "couldn't create $out_dir."

# Every release, a page of 100 at a time: tag, draft, prerelease and the asset names, tab-separated.
if ! releases=$("$GH" api --paginate "repos/$repo/releases?per_page=100" \
  --jq '.[] | [.tag_name, .draft, .prerelease, ([.assets[].name] | join(" "))] | @tsv'); then
  fail "gh api couldn't list $repo's releases."
fi
echo "$repo has $(grep -c . <<<"$releases") release(s); building $version."

best_tag=""
best_version=""
best_assets=""
while IFS=$'\t' read -r tag draft prerelease assets; do
  [[ -n "$tag" && "$draft" == "false" && "$prerelease" == "false" ]] || continue
  candidate=$(release_version "$tag")
  [[ -n "$candidate" ]] || continue
  version_below "$candidate" "$build" || continue
  if [[ -z "$best_version" ]] || version_below "$best_version" "$candidate"; then
    best_tag="$tag"
    best_version="$candidate"
    best_assets="$assets"
  fi
done <<<"$releases"

if [[ -z "$best_tag" ]]; then
  echo "::notice::No published release of $repo is below $version, so there is no .deb to upgrade from: the upgrade check is skipped."
  output found false
  exit 0
fi
tag="$best_tag"
previous="${tag#v}"
read -r -a asset_names <<<"$best_assets"
has_asset() {
  local name
  for name in "${asset_names[@]}"; do
    [[ "$name" == "$1" ]] && return 0
  done
  return 1
}
x64="" arm64=""
has_asset "TaskSmack-$previous-Linux.deb" && x64="TaskSmack-$previous-Linux.deb"
has_asset "TaskSmack-$previous-linux-aarch64.deb" && arm64="TaskSmack-$previous-linux-aarch64.deb"
debs=()
[[ -n "$x64" ]] && debs+=("$x64")
[[ -n "$arm64" ]] && debs+=("$arm64")
if [[ ${#debs[@]} -eq 0 ]]; then
  echo "::notice::$tag, the last published release below $version, ships no .deb (TaskSmack-$previous-Linux.deb or -linux-aarch64.deb): the upgrade check is skipped."
  output found false
  exit 0
fi
for required in SHA256SUMS SHA256SUMS.bundle; do
  has_asset "$required" || fail "$tag ships ${debs[*]} but no $required, so they can't be verified as the User Guide's 'Verifying a Release' does."
done
echo "Upgrading from $tag, which ships ${debs[*]}."

patterns=()
for name in "${debs[@]}" SHA256SUMS SHA256SUMS.bundle; do
  patterns+=(--pattern "$name")
done
"$GH" release download "$tag" --repo "$repo" --dir "$out_dir" "${patterns[@]}" || fail "gh release download $tag failed."

# Each regex metacharacter backslash-escaped: a bracket expression, which ${var//...} can't do in one pass.
regex_escape() {
  # shellcheck disable=SC2001,SC2016 # a bracket expression ${var//...} lacks; $ is a character here, not an expansion
  sed 's/[.[\*^$()+?{}|]/\\&/g' <<<"$1"
}
repo_re=$(regex_escape "$repo")
tag_re=$(regex_escape "$tag")
identity="^https://github\\.com/$repo_re/\\.github/workflows/release\\.yml@refs/tags/$tag_re\$"
echo "cosign verify-blob SHA256SUMS: certificate identity $identity, OIDC issuer https://token.actions.githubusercontent.com"
"$COSIGN" verify-blob --bundle "$out_dir/SHA256SUMS.bundle" --certificate-identity-regexp "$identity" \
  --certificate-oidc-issuer https://token.actions.githubusercontent.com "$out_dir/SHA256SUMS" ||
  fail "$tag's SHA256SUMS.bundle doesn't verify."

problems=()
for name in "${debs[@]}"; do
  lines=$(awk -v name="$name" '{ file = $2; sub(/^\*/, "", file) } file == name { print $1 }' "$out_dir/SHA256SUMS")
  count=$(grep -c . <<<"$lines")
  if [[ "$count" -eq 0 ]]; then
    problems+=("SHA256SUMS has no line for $name")
  elif [[ "$count" -gt 1 ]]; then
    problems+=("SHA256SUMS lists $name more than once")
  else
    actual=$(sha256sum "$out_dir/$name" | cut -d' ' -f1)
    if [[ "${actual,,}" != "${lines,,}" ]]; then
      problems+=("$name has SHA-256 $actual, but SHA256SUMS lists $lines")
    else
      echo "$name: OK (SHA256SUMS)"
    fi
  fi
done
if [[ ${#problems[@]} -gt 0 ]]; then
  fail "$tag's .debs don't match its SHA256SUMS: ${problems[*]}"
fi

printf 'found=true\ntag=%s\nversion=%s\nx64=%s\narm64=%s\n' "$tag" "$previous" "$x64" "$arm64" > "$out_dir/previous-release.txt"
output found true
output tag "$tag"
output version "$previous"
output x64 "$x64"
output arm64 "$arm64"
if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
  printf '### Previous Linux release\n\n- %s: %s, Sigstore signature of SHA256SUMS and SHA-256s verified\n' "$tag" "${debs[*]}" >> "$GITHUB_STEP_SUMMARY"
fi
echo "$tag's ${debs[*]} are verified against its Sigstore-signed SHA256SUMS."
