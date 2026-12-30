#!/usr/bin/env bash
# One measurement. usage: job.sh <bin-dir> <out-dir> cost|stages|tail|limits|slow|cpu
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd) bin=$1 out=$2
mkdir -p "$out"
run() { python3 "$here/measure.py" "$@" --label "$label" | tee -a "$out/runs.jsonl" | cut -c1-400; }
stages() { # build rate name [measure flags]
  label=$1 run "$bin/$1" "$2" --seconds 6 --probe /dev/shm/probe "${@:4}"
  if [ -e /tmp/sched.data ]; then
    sudo perf script -i /tmp/sched.data --ns -F comm,tid,cpu,time,event,trace > /tmp/sched.txt 2>/dev/null
    python3 "$here/stages.py" /dev/shm/probe --sched /tmp/sched.txt > "$out/$3.txt" 2>&1; sudo rm -f /tmp/sched.data
  else
    python3 "$here/stages.py" /dev/shm/probe > "$out/$3.txt" 2>&1
  fi
  head -30 "$out/$3.txt"
}
lscpu | grep -E 'Model name|^CPU\(s\)|Thread' | tee "$out/machine.txt"
grep -n -A12 '_S_for(const void' /usr/include/c++/13/bits/atomic_wait.h > "$out/libstdcxx.txt"
case $3 in
  cost) for round in 1 2 3 4; do for rate in 10000 50000; do for label in y yp; do
      run "$bin/$label" $rate --seconds 5 $([ $label = yp ] && echo --probe /dev/shm/probe)
    done; done; done ;;
  stages)
    for round in 1 2 3; do for rate in 10000 50000 100000; do stages yp $rate yp-$rate-$round; done; done
    for rate in 10000 50000 100000; do stages yp $rate sched-yp-$rate --perf sched --perf-out /tmp/sched.data; done
    head -50 /tmp/sched.txt > "$out/sched-sample.txt" ;;
  tail)
    # Two nodes take the same path as three and leave the runner some CPU.
    for round in 1 2 3 4; do for rate in 50000 100000; do for every in 100000 0; do
      label=every$every run "$bin/y" $rate --seconds 8 --nodes 2 --flags "--snapshot-every $every --max-entry-bytes 48"
    done; done; done
    for rate in 50000 100000; do for every in 100000 0; do
      stages yp $rate tail-$rate-every$every --nodes 2 --seconds 8 --flags "--snapshot-every $every --max-entry-bytes 48" --perf sched --perf-out /tmp/sched.data
    done; done ;;
  rate) for round in 1 2 3 4; do for rate in 100000 150000 200000 250000 300000; do for every in 100000 0; do
      label=every$every run "$bin/y" $rate --seconds 4 --nodes 2 --flags "--snapshot-every $every"
    done; done; done ;;
  limits) for round in 1 2; do for nodes in 1 2 3; do for loads in 1 2; do for rate in 200000 400000 600000; do
      label=y-$nodes-nodes-$loads-loads
      run "$bin/y" $rate --seconds 4 --nodes $nodes --loads $loads --preload "$bin/names.so"
    done; done; done; done ;;
  slow) export RME_SYNC_US=2000
    for round in 1 2 3 4; do for rate in 5000 20000; do for label in ys yshold; do
      run "$bin/$label" $rate --seconds 4 --preload "$bin/names.so"
    done; done; done
    for rate in 5000 20000; do stages ysp $rate slow-$rate; done ;;
  cpu) for round in 1 2 3 4 5 6; do for label in y yquiet; do
      run "$bin/$label" 50000 --seconds 4 --nodes 2 --preload "$bin/names.so"
    done; done
    for rate in 10000 100000 200000; do for label in y yquiet; do
      run "$bin/$label" $rate --seconds 9 --nodes 2 --preload "$bin/names.so" --perf cpu --perf-out /tmp/cpu.data
      sudo perf report -i /tmp/cpu.data --stdio --percent-limit 0.03 --sort pid,comm,dso,symbol > "$out/functions-$label-$rate.txt" 2>/dev/null
      run "$bin/$label" $rate --seconds 9 --nodes 2 --preload "$bin/names.so" --perf calls --perf-out "$out/calls-$label-$rate.txt"
      run "$bin/$label" $rate --seconds 4 --nodes 2 --preload "$bin/counts.so"
    done; done ;;
esac
sudo chown -R "$USER" "$out"
