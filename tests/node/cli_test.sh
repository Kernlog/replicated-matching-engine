#!/usr/bin/env bash
# What operators and the image's health check ask of the binary, without starting a node.
set -euo pipefail
bin=$1
grep -Eq '^rme_node [^ ]+ commit [^ ]+ mode [a-z]+ toolchain [^ ]+ compiler .+' <<< "$("$bin" --version)"

fail() { echo "$1" >&2; exit 1; }
exec 3< <(exec python3 -c '
import socket, time
s = socket.create_server(("127.0.0.1", 0))
print(s.getsockname()[1], flush=True)
time.sleep(30)')
listener=$!
trap 'kill "$listener" 2>/dev/null || true' EXIT
read -r port <&3
"$bin" --healthcheck "127.0.0.1:$port" || fail "an open port is unhealthy"
kill "$listener"
wait "$listener" 2>/dev/null || true
! "$bin" --healthcheck "127.0.0.1:$port" || fail "a closed port is healthy"
! "$bin" --healthcheck nonsense || fail "a malformed address is healthy"
