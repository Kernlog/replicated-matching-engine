#!/usr/bin/env bash
# The highest offered rate the cluster applies in full with p99 under P99_LIMIT_US (default 10 ms),
# and the latency at that rate.
# usage: bench/sweep.sh [seconds] ; RATES overrides the rates tried, in increasing order.
set -euo pipefail
cd "$(dirname "$0")/.."
best="" line=""
for rate in ${RATES:-25000 50000 100000 150000 200000 300000}; do
  run=$(bench/cluster.sh "$rate" "${1:-8}" 2>&1 | tail -1) || break
  p99=$(sed -n 's/.*p99_us=\([0-9]*\).*/\1/p' <<<"$run")
  [ "${p99:-999999999}" -lt "${P99_LIMIT_US:-10000}" ] || break
  best=$rate line=$run
done
echo "${best:-none of the rates}: $line"
