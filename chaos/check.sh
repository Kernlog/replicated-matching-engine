#!/usr/bin/env bash
# Checks one chaos run directory: the WAL audit, then Porcupine over the client history.
set -euo pipefail
cd "$(dirname "$0")/.."
run=$1
audit=${AUDIT:-build/release/tools/audit}
wiped=()
for dir in "$run"/wiped-*; do
  if [ -d "$dir" ]; then wiped+=(--wiped "$dir"); fi
done
"$audit" --history "$run/history.tsv" --snapshot-every "$(cat "$run/snapshot_every")" \
  --data "$run/node1" --data "$run/node2" --data "$run/node3" "${wiped[@]}"
(cd chaos/porcupine && go run . "../../$run/history.tsv")
