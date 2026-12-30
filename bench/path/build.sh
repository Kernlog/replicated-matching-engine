#!/usr/bin/env bash
# Builds rme_node and loadgen, the way they ship, for every line of bench/path/refs. usage: build.sh <out-dir>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd) out=$(mkdir -p "$1" && cd "$1" && pwd)
while read -r name commit patches; do
  tree=$(mktemp -d)/$name
  git -C "$here" worktree add -q --detach "$tree" "$commit"
  mkdir -p "$out/$name"
  cd "$tree"
  for patch in $patches; do git apply -3 "$here/$patch"; done
  tools/buck2 build --target-platforms //buck2:lto //node:rme_node --out "$out/$name/rme_node"
  tools/buck2 build --target-platforms //buck2:lto //tools:loadgen --out "$out/$name/loadgen"
  tools/buck2 kill
done < <(grep -v '^#' "$here/refs")
g++ -O2 -fPIC -shared -o "$out/names.so" "$here/preload.cpp" -ldl
g++ -O2 -fPIC -shared -fno-builtin -DCOUNT -o "$out/counts.so" "$here/preload.cpp" -ldl
