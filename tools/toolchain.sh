#!/usr/bin/env bash
# Lists what the toolchain adds to a build that no action declares: the tools, the target, the system
# headers as the compiler sees them, and every file a link reads. tools/buck2 keys the cache by it.
# usage: tools/toolchain.sh CXX AR
set -euo pipefail
cxx=$1 ar=$2
sha256() { if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi; }
clean() { env -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u LIBRARY_PATH "$cxx" "$@"; }

# The sanitizers bring their own runtimes, and nothing here needs to link for lld to list its inputs.
linked() {
  local mode
  for mode in address,undefined,fuzzer thread; do
    clean -fuse-ld=lld "-fsanitize=$mode" -Wl,--trace -o /dev/null -x c++ /dev/null 2>/dev/null || true
  done | sed -n 's/^\(\/[^(]*\).*/\1/p' | grep -v '^/tmp/' | sort -u
}

ld=$("$cxx" -print-prog-name="$([ "$(uname -s)" = Linux ] && echo ld.lld || echo ld)")
"$cxx" --version
"$cxx" -dumpmachine
sha256 "$cxx" "$ar" "$ld"
echo "system headers: $(printf '#include <%s>\n' algorithm atomic filesystem iostream memory thread vector |
  clean -std=c++20 -E -x c++ - | sha256)"
if [ "$(uname -s)" = Linux ]; then
  libraries=$(linked)
  [[ "$libraries" == *libc.so* && "$libraries" == *libstdc++* ]] || { echo "$0: cannot list what a link reads" >&2; exit 2; }
  sha256 $libraries
fi
