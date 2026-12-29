#!/usr/bin/env bash
# Prints our license and those of the libraries linked into the node, which have to go with the binary.
# usage: tools/licenses.sh
set -euo pipefail
cd "$(dirname "$0")/.."
mode=(--target-platforms //buck2:lto)
archives=$(tools/buck2 cquery "${mode[@]}" "kind('^http_archive$', deps(//node:rme_node))" | sed 's/ (.*//' | sort)
[ -n "$archives" ] || { echo "tools/licenses.sh: found no libraries" >&2; exit 1; }
printf '%s\n\n' "rme_node" && cat LICENSE
for archive in $archives; do
  name=${archive#*:}
  dir=$(tools/buck2 build "${mode[@]}" --show-simple-output "$archive")
  files=$(find "$dir" -maxdepth 1 \( -name 'LICENSE*' -o -name 'COPYING*' \) | sort)
  [ -n "$files" ] || { echo "tools/licenses.sh: $name has no license file" >&2; exit 1; }
  printf '\n%s\n%s\n\n' "$(printf '=%.0s' {1..80})" "${name%.src}"
  # shellcheck disable=SC2086
  cat $files
done
