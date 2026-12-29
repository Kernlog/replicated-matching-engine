#!/usr/bin/env bash
# Builds everything twice from scratch, in two directories and without the cache, and compares every
# binary byte for byte. A difference means some action depends on more than its declared inputs, so
# its cached output cannot be trusted either.
set -euo pipefail
cd "$(dirname "$0")/.."
other=$(mktemp -d)
trap '(cd "$other" && tools/buck2 kill >/dev/null 2>&1); rm -rf "$other"' EXIT
git ls-files -z --cached --others --exclude-standard | tar --null -T - -cf - | tar -xf - -C "$other"

hashes() {
  tools/buck2 clean >/dev/null 2>&1
  RME_CACHE=off tools/buck2 build //... --show-output 2>/dev/null | awk 'NF == 2 { print $2 }' |
    while read -r file; do [ ! -f "$file" ] || printf '%s %s\n' "$(git hash-object --no-filters "$file")" "$file"; done | sort -k2
}
here=$(hashes)

# Everything the compiles just read outside the tree must be in the cache's key.
if [ "$(uname -s)" = Linux ]; then
  llvm=$(tools/llvm.py)/bin
  unlisted=$(comm -23 \
    <(find buck-out/rme -path '*__dep_files_intermediaries__*' -type f -exec cat {} + | tr -s ' \\' '\n' |
      grep '^/' | grep -v "^$PWD/" | xargs realpath -s | sort -u) \
    <(tools/toolchain.sh "$llvm/clang++" "$llvm/llvm-ar" | sed -n 's|^[0-9a-f]\{64\}  ||p' | xargs realpath -s | sort -u))
  [ -z "$unlisted" ] || { echo "compiles read files that tools/toolchain.sh does not list:"; echo "$unlisted"; exit 1; }
fi
there=$(cd "$other" && hashes)
[ -n "$here" ] || { echo "nothing was built"; exit 1; }
diff <(echo "$here") <(echo "$there") || { echo "not reproducible"; exit 1; }
echo "$(wc -l <<< "$here" | tr -d ' ') outputs identical"
