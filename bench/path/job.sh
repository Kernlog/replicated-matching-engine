#!/usr/bin/env bash
# One measurement. usage: job.sh <bin-dir> <out-dir> cost|stages|cpu|limits
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd) bin=$1 out=$2
mkdir -p "$out"
run() { python3 "$here/measure.py" "$@" --label "$label" | tee -a "$out/runs.jsonl"; }
lscpu | grep -E 'Model name|^CPU\(s\)|Thread|MHz' | tee "$out/machine.txt"
cat /sys/devices/system/clocksource/clocksource0/current_clocksource | tee -a "$out/machine.txt"
case $3 in
  cost)
    for round in 1 2 3 4; do for rate in 10000 50000; do
      for label in main probed; do
        run "$bin/$label" $rate --seconds 5 --preload "$bin/names.so" $([ $label = probed ] && echo --probe /dev/shm/probe)
      done; done; done ;;
  stages)
    for round in 1 2 3; do for rate in 10000 50000 100000; do
      label=probed run "$bin/probed" $rate --seconds 6 --probe /dev/shm/probe
      python3 "$here/stages.py" /dev/shm/probe | tee "$out/stages-$rate-$round.txt"
    done; done ;;
  cpu)
    label=main
    for rate in 100000 ${MAX_RATE:-150000}; do
      run "$bin/main" $rate --seconds 6 --preload "$bin/names.so" --perf cpu --perf-out "$out/cpu-$rate.data"
      sudo perf report -i "$out/cpu-$rate.data" --stdio --percent-limit 0.4 --sort pid,comm > "$out/threads-$rate.txt" 2>/dev/null
      sudo perf report -i "$out/cpu-$rate.data" --stdio --percent-limit 0.15 --sort pid,comm,symbol > "$out/functions-$rate.txt" 2>/dev/null
      run "$bin/main" $rate --seconds 6 --preload "$bin/names.so" --perf calls --perf-out "$out/calls-$rate.txt"
      run "$bin/main" $rate --seconds 6 --preload "$bin/counts.so"
    done ;;
  limits)
    for round in 1 2 3; do for rate in 50000 100000 150000 200000 300000 400000; do
      label=main run "$bin/main" $rate --seconds 5 --preload "$bin/names.so"
    done; done ;;
esac
sudo chown -R "$USER" "$out"; rm -f "$out"/*.data "$out"/*.data.old; true
