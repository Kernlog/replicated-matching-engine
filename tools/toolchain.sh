#!/usr/bin/env bash
# Lists what the toolchain adds to a build that no action declares: the tools and the libraries that
# hold most of their code, the target, every system header we read, and every file a link reads.
# tools/buck2 keys the cache by it. tools/check_reproducible.sh checks that no header is missing.
# With clang-tidy as a third tool the list covers what a check reads too.
# usage: tools/toolchain.sh CXX AR [CLANG_TIDY]
set -euo pipefail
export LC_ALL=C  # the order of the list is part of the key
cd "$(dirname "$0")/.."
cxx=$1 ar=$2 tidy=${3:-}
hash_files() { if linux; then xargs -0 sha256sum; else xargs -0 shasum -a 256; fi; }
clean() { env -u TMPDIR -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u LIBRARY_PATH "$cxx" "$@"; }
linux() { [ "$(uname -s)" = Linux ]; }

# What our code includes, then what only third-party code does.
includes=$({
  git grep -hoE '^#include <[^>]+>' -- '*.cpp' '*.hpp' 2>/dev/null ||
    grep -rhoE '^#include <[^>]+>' --include='*.[ch]pp' --exclude-dir={buck-out,build,vcpkg,vcpkg_installed} .
  printf '#include <%s>\n' bits/stdc++.h coroutine cxxabi.h experimental/{source_location,string_view} \
    linux/{futex,version}.h net/if.h netdb.h netinet/tcp.h poll.h regex.h sanitizer/common_interface_defs.h stdio.h \
    sys/{epoll,eventfd,ioctl,personality,stat,timerfd,un,wait}.h termios.h
} | sort -u)

# As C++ and, for the C files of a dependency, as C: the C library's headers differ between them.
headers() {
  {
    guarded | clean -std=c++20 -O2 -M -x c++ -
    printf '#include <%s.h>\n' errno inttypes limits math pthread sched signal stdatomic stdbool stdio \
      stdlib string sys/time time unistd | clean -O2 -M -x c -
  } | tr -s ' \\' '\n' | grep '^/' | sort -u
}
guarded() {
  sed -e '/intrin\.h/s|^|#ifdef __x86_64__\n|; /intrin\.h/s|$|\n#endif|' \
    -e 's|#include \(<[^>]*>\)|#if __has_include(\1)\n&\n#endif|' <<< "$includes"
}
# The sanitizers bring their own runtimes, and nothing here needs to link for lld to list its inputs.
linked() {
  local mode archive
  {
    for mode in address,undefined,fuzzer thread; do
      clean -fuse-ld=lld "-fsanitize=$mode" -Wl,--trace -o /dev/null -x c++ /dev/null 2>/dev/null || true
    done
    # The linker names an archive only once it needs something from it.
    for archive in libgcc.a libgcc_eh.a libc_nonshared.a; do clean "-print-file-name=$archive"; done
  } | sed -n 's/^\(\/[^(]*\).*/\1/p' | grep -v '^/tmp/' | sort -u
}
# LLVM also loads what its Windows manifest merger, line editor and interpreter need. Nothing we run
# calls into those, so another version of them must not cost a machine its cache.
loaded() {
  ldd "$@" | sed -n 's|.* => \(/[^ ]*\).*|\1|p' | grep -vE '/lib(xml2|icu[a-z]*|lzma|edit|bsd|md|ffi)\.so' | sort -u
}
list() {
  local ld libraries
  ld=$("$cxx" -print-prog-name="$(linux && echo ld.lld || echo ld)")
  printf '%s\n' "$cxx" "$ar" "$ld"
  headers
  find "$("$cxx" -print-resource-dir)/share" -type f 2>/dev/null | sort  # what the sanitizers skip
  if linux; then
    loaded "$cxx" "$ar" "$ld"
    libraries=$(linked)
    [[ "$libraries" == *libc.so* && "$libraries" == *libstdc++* ]] || { echo "$0: cannot list what a link reads" >&2; exit 2; }
    printf '%s\n' "$libraries"
  fi
  if [ -n "$tidy" ]; then
    echo "$tidy"
    if linux; then ldd "$tidy" | sed -n 's|.* => \(/[^ ]*\).*|\1|p' | sort -u; fi
    # It finds clang's own headers beside itself, which need not be the compiler's.
    find "$(dirname "$(realpath "$tidy")")/../lib/clang/" -path '*/include/*' -type f | sort
  fi
}

# Hashing all of it takes about a second, so the listing is kept until a file in it, or a directory
# one lies in, changes. A change always moves the inode's change time, which nothing can set back.
state() {
  sed -n 's|^[0-9a-f]\{64\}  \(/.*\)|\1|p' | while read -r file; do printf '%s\n%s\n' "$file" "${file%/*}"; done |
    sort -u | if linux; then xargs stat -L -c '%n %s %Z %i'; else xargs stat -L -f '%N %z %c %i'; fi
}
memo=${XDG_CACHE_HOME:-$HOME/.cache}/rme-buck2/toolchain-$({ echo "$* $includes"; cat tools/toolchain.sh; } | cksum | tr -d ' ')
if [ -f "$memo" ] && [ "$(state < "$memo" 2>/dev/null)" = "$(cat "$memo.state" 2>/dev/null)" ]; then
  cat "$memo"
  exit
fi
files=$(list)
listing=$("$cxx" --version && "$cxx" -dumpmachine && tr '\n' '\0' <<< "$files" | hash_files)
mkdir -p "${memo%/*}"
state <<< "$listing" > "$memo.state.$$" && printf '%s\n' "$listing" > "$memo.$$"
mv "$memo.$$" "$memo" && mv "$memo.state.$$" "$memo.state"
printf '%s\n' "$listing"
