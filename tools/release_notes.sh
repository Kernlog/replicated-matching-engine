#!/usr/bin/env bash
# Prints the section of CHANGELOG.md for a version; a candidate has the notes of what it becomes.
# usage: tools/release_notes.sh v1.2.3[-rc.1]
set -euo pipefail
version=${1#v}
notes=$(awk -v heading="## ${version%%-*}" '
  /^## / { found = $0 == heading || index($0, heading " ") == 1; next }
  found' "$(dirname "$0")/../CHANGELOG.md")
[ -n "${notes//[[:space:]]/}" ] || { echo "CHANGELOG.md has nothing about ${version%%-*}" >&2; exit 1; }
echo "$notes"
