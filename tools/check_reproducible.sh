#!/usr/bin/env bash
# Builds everything twice from scratch, in two directories and without the cache, and compares every
# binary byte for byte. A difference means some action depends on more than its declared inputs, so
# its cached output cannot be trusted either. Also compares what the compiles and links read outside
# the tree with tools/toolchain.sh, whose list keys the cache. Each mode reads files of its own.
# usage: tools/check_reproducible.sh [MODE]
set -euo pipefail
cd "$(dirname "$0")/.."
mode=${1:-release}
other=$(mktemp -d)
trap '(cd "$other" && tools/buck2 kill >/dev/null 2>&1); rm -rf "$other"' EXIT
git ls-files -z --cached --others --exclude-standard | tar --null -T - -cf - | tar -xf - -C "$other"

hashes() {
  tools/buck2 clean >/dev/null 2>&1
  RME_CACHE=off tools/buck2 build --target-platforms "//buck2:$mode" //... --show-output 2>/dev/null | awk 'NF == 2 { print $2 }' |
    while read -r file; do [ ! -f "$file" ] || printf '%s %s\n' "$(git hash-object --no-filters "$file")" "$file"; done | sort -k2
}
here=$(hashes)

compiled() {
  find buck-out/rme -path '*__dep_files_intermediaries__*' -type f -exec cat {} + | tr -s ' \\' '\n'
}
# Links leave no record of what they read, so each one runs again and says.
linked() {
  tools/buck2 log what-ran --format json --filter-category cxx_link_executable 2>/dev/null |
    python3 -c '
import json, shlex, sys
for line in sys.stdin:
    command = json.loads(line)["reproducer"]["details"]["command"]
    print(shlex.join([*command, "-Wl,--trace", "-o", "/dev/null"]))' |
    xargs -P 4 -d '\n' -n 1 sh -c | sed 's/(.*//'
}
if [ "$(uname -s)" = Linux ]; then
  links=$(linked)
  [[ "$links" == *libc.so* ]] || { echo "no link says what it read"; exit 1; }
  unlisted=$(comm -23 \
    <({ compiled; echo "$links"; } | grep '^/' | grep -vE "^($PWD|/proc/self/cwd)/" | sort -u | xargs realpath -s | sort -u) \
    <(tools/toolchain.sh /usr/bin/clang++-18 /usr/bin/llvm-ar-18 | sed -n 's|^[0-9a-f]\{64\}  ||p' | xargs realpath -s | sort -u))
  [ -z "$unlisted" ] || { echo "$mode reads files that tools/toolchain.sh does not list:"; echo "$unlisted"; exit 1; }
fi
there=$(cd "$other" && hashes)
[ -n "$here" ] || { echo "nothing was built"; exit 1; }
diff <(echo "$here") <(echo "$there") || { echo "not reproducible"; exit 1; }
echo "$mode: $(wc -l <<< "$here" | tr -d ' ') outputs identical"
