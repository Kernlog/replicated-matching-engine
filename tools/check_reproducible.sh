#!/usr/bin/env bash
# Builds everything twice from scratch and without the cache: on this machine, and through remote
# execution in a container that holds the toolchain and nothing else. An action that fails only there
# uses something it does not declare; an output that differs depends on it. Either way its cached
# result cannot be trusted. Then runs the tests whose passes are cached in the container too. Also
# compares what the compiles and links read outside the tree with tools/toolchain.sh, whose list keys
# the cache. Each mode reads files of its own.
# --local needs neither docker nor Linux: the second build runs here as well, in another directory,
# so it cannot see what an action takes from this machine.
# usage: tools/check_reproducible.sh [--local] [MODE]
set -euo pipefail
cd "$(dirname "$0")/.."
container=true
if [ "${1:-}" = --local ]; then container=false; shift; fi
mode=${1:-release}
version=1.10.3 sha=3385b09797af75c4e53d5a61c24662e909ffa8096e1942d781bd21e67095eda7
other=$(mktemp -d)
worker=
trap '(cd "$other/tree" 2>/dev/null && tools/buck2 kill >/dev/null 2>&1); [ -z "$worker" ] || docker rm -f "$worker" >/dev/null; rm -rf "$other"' EXIT
mkdir "$other/tree"
git ls-files -z --cached --others --exclude-standard | tar --null -T - -cf - | tar -xf - -C "$other/tree"
second=()

if $container; then
  curl -fsSL --retry 3 -o "$other/nativelink.tar.gz" \
    "https://github.com/TraceMachina/nativelink/releases/download/v$version/nativelink-$version-x86_64-unknown-linux-musl.tar.gz"
  echo "$sha  $other/nativelink.tar.gz" | sha256sum -c --quiet
  tar -xzf "$other/nativelink.tar.gz" -C "$other" nativelink

  packages=$(tools/llvm.py packages) compiler=()
  if [ -n "${RME_CXX:-}" ]; then
    packages+=" clang-18 libclang-rt-18-dev lld-18 llvm-18"
  else
    llvm=$(tools/llvm.py)
    compiler=(-v "$llvm:$llvm:ro")
  fi
  docker build -q --build-arg PACKAGES="$packages" -t rme-worker buck2/worker >/dev/null
  toolchain=$(tools/buck2 toolchain)
  mapfile -t tools < <(sed -n 's|^[0-9a-f]\{64\}  ||p' <<< "$toolchain" | head -2)  # the compiler and llvm-ar
  diff <(echo "$toolchain") \
    <(docker run --rm "${compiler[@]}" -v "$other/tree:/tree:ro" rme-worker /tree/tools/toolchain.sh "${tools[@]}") ||
    { echo "the container (>) has another toolchain than this machine (<)"; exit 1; }

  # SYS_ADMIN lets the worker take the network away from each action, and TSan's runtime turns address
  # randomization off for itself, which docker's seccomp profile forbids.
  worker=$(docker run -d --cap-add SYS_ADMIN --security-opt seccomp=unconfined -e WORKER_SLOTS="$(nproc)" -p 127.0.0.1::50051 \
    "${compiler[@]}" -v "$other/nativelink:/nativelink:ro" -v "$PWD/buck2/worker/server.json5:/server.json5:ro" \
    rme-worker /nativelink /server.json5)
  address=grpc://$(docker port "$worker" 50051)
  printf '%s\n' '[buck2_re_client]' "engine_address = $address" "action_cache_address = $address" \
    "cas_address = $address" 'tls = false' > "$other/tree/.buckconfig.local"
  second=(-c rme.remote_execution=true --remote-only)
fi

hashes() {
  tools/buck2 build --target-platforms "//buck2:$mode" //... --keep-going --show-output "$@" 2> "$other/log" |
    awk 'NF == 2 { print $2 }' |
    while read -r file; do [ ! -f "$file" ] || printf '%s %s\n' "$(git hash-object --no-filters "$file")" "$file"; done | sort -k2 ||
    { grep -v 'Waiting on' "$other/log" >&2; return 1; }
}
tools/buck2 clean >/dev/null 2>&1
here=$(RME_CACHE=off hashes)
[ -n "$here" ] || { echo "nothing was built"; exit 1; }

# Everything the compiles and links read outside the tree must be in the cache's key.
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
    <(tools/buck2 toolchain | sed -n 's|^[0-9a-f]\{64\}  ||p' | xargs realpath -s | sort -u))
  [ -z "$unlisted" ] || { echo "$mode reads files that tools/toolchain.sh does not list:"; echo "$unlisted"; exit 1; }
fi

cd "$other/tree"
if $container; then
  there=$(hashes "${second[@]}") || { echo "not hermetic: these actions fail in a container with only the toolchain"; exit 1; }
else
  there=$(RME_CACHE=off hashes)
fi
diff <(echo "$here") <(echo "$there") || { echo "not reproducible"; exit 1; }
echo "$mode: $(wc -l <<< "$here" | tr -d ' ') outputs identical"
case "$container-$mode" in
  true-release | true-asan | true-tsan)
    tools/buck2 test --target-platforms "//buck2:$mode" //tests/... --include deterministic "${second[@]}" 2> "$other/log" ||
      { grep -v 'Waiting on' "$other/log"; exit 1; }
    grep '^Tests finished' "$other/log" ;;
esac
