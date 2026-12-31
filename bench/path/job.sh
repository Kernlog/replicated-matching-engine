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
  cost) cat > /tmp/mark.cpp <<'END'
#include <cstdio>
#include "probe.hpp"
int main() {
  const auto t = rme::probe::now();
  for (int i = 0; i < 4000000; ++i) rme::probe::mark(rme::probe::kSent, i);
  std::printf("ns per mark %.1f\n", double(rme::probe::now() - t) / 4e6);
}
END
    mkdir -p /tmp/marks; sed -n "/^+++ b\/core\/probe.hpp/,/^diff/p" "$here/probes.patch" | grep "^+[^+]\|^+$" | cut -c2- > /tmp/probe.hpp
    g++ -std=c++20 -O2 -I/tmp -o /tmp/mark /tmp/mark.cpp && RME_PROBE=/tmp/marks /tmp/mark | tee "$out/mark.txt"; /tmp/mark | tee -a "$out/mark.txt"
    for round in 1 2 3 4 5; do for rate in 10000 50000; do for label in y yp; do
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
    for round in 1 2 3 4 5; do for rate in 5000 20000; do for label in s shold; do
      run "$bin/$label" $rate --seconds 4
    done; done; done ;;
  hold) for round in 1 2 3 4 5 6 7 8; do for label in y yhold; do
      run "$bin/$label" 10000 --seconds 5
    done; done ;;
  disk) mkdir -p "$HOME/data"; df "$HOME/data"
    for round in 1 2 3 4 5; do for rate in 1000 5000; do for label in y yhold; do
      run "$bin/$label" $rate --seconds 5 --data-root "$HOME/data" --flags "--election-ticks 100"
    done; done; done ;;
  floor) g++ -std=c++20 -O2 -pthread -o /tmp/floor "$here/floor.cpp" || exit 1
    for round in 1 2 3 4 5; do
      for how in block spin; do /tmp/floor /dev/shm $how | tee -a "$out/floor.txt"; done
      label=y run "$bin/y" 10000 --seconds 4
      label=y-2-nodes run "$bin/y" 10000 --seconds 4 --nodes 2
    done ;;
  pin-*) lscpu -e | tee -a "$out/machine.txt"; mkdir -p "$HOME/data"
    # The core on CPU 0 with storage and network beside it on CPU 1, or all of the node kept to both, or free.
    pinned() { # label rate more
      label=$1-free run "$bin/main" "$2" "${@:3}"
      label=$1-cpus run "$bin/main" "$2" "${@:3}" --pins 0,1,1
      label=$1-taskset run "$bin/main" "$2" "${@:3}" --node-cpus 0,1
    }
    for round in 1 2 3 4 5 6; do for rate in 5000 50000; do
      common=(--nodes 1 --seconds 5 --load-cpus 2,3 --data-root "$HOME/data")
      pinned quiet $rate "${common[@]}"
      hogs=(); for i in 1 2; do sh -c 'while :; do :; done' & hogs+=($!); done
      pinned rivals-anywhere $rate "${common[@]}"
      for hog in "${hogs[@]}"; do taskset -cp 3 "$hog" > /dev/null; done
      pinned rivals-on-3 $rate "${common[@]}"
      kill "${hogs[@]}"; wait "${hogs[@]}" 2> /dev/null
    done; done ;;
  again-*) lscpu -e | tee -a "$out/machine.txt"; mkdir -p "$HOME/data"
    both() { # label rate
      common=(--nodes 1 --seconds 5 --load-cpus 2,3 --data-root "$HOME/data")
      label=$1-free run "$bin/main" "$2" "${common[@]}"
      label=$1-cpus run "$bin/main" "$2" "${common[@]}" --pins 0,1,1
    }
    for round in 1 2 3 4 5 6; do
      both quiet 5000
      hogs=(); for i in 1 2; do sh -c 'while :; do :; done' & hogs+=($!); done
      both rivals-anywhere 50000
      kill "${hogs[@]}"; wait "${hogs[@]}" 2> /dev/null
    done ;;
  poll-*) lscpu -e | tee -a "$out/machine.txt"; mkdir -p "$HOME/data"
    for round in 1 2 3 4 5; do for nodes in 1 2; do for spec in 10:30 100:12 500:6; do
      for label in sleeps busy-poll; do
        kept=$label; label=$nodes-nodes-$label
        run "$bin/main" "${spec%:*}" --seconds "${spec#*:}" --nodes $nodes --data-root "$HOME/data" \
          --flags="--election-ticks 100 $([ $kept = busy-poll ] && echo --busy-poll)"
      done
    done; done; done ;;
  settings) for round in 1 2 3 4 5; do for rate in 100 500 2000 10000; do
      label=sleeps run "$bin/y" $rate --seconds 5 --nodes 2
      label=busy-poll run "$bin/y" $rate --seconds 5 --nodes 2 --flags=--busy-poll
    done; done ;;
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
