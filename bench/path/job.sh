#!/usr/bin/env bash
# One measurement. usage: job.sh <bin-dir> <out-dir> cost|stages|cpu|ab|disk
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
    for rate in 10000 50000 100000; do
      stages yqp $rate yqp-$rate-1
      stages yp $rate sched-yp-$rate --perf sched --perf-out /tmp/sched.data
    done ;;
  cpu) for rate in 100000 300000; do for label in main quiet; do
      run "$bin/$label" $rate --seconds 9 --preload "$bin/names.so" --perf cpu --perf-out /tmp/cpu.data
      for sort in comm,dso comm,dso,symbol; do
        sudo perf report -i /tmp/cpu.data --stdio --percent-limit 0.1 --sort pid,$sort > "$out/$sort-$label-$rate.txt" 2>/dev/null
      done
      run "$bin/$label" $rate --seconds 9 --preload "$bin/names.so" --perf calls --perf-out "$out/calls-$label-$rate.txt"
      run "$bin/$label" $rate --seconds 5 --preload "$bin/counts.so"
    done; done ;;
  ab) for round in 1 2 3 4; do for rate in 10000 100000; do for label in main quiet y yquiet yhold ywide; do
      run "$bin/$label" $rate --seconds 4 --preload "$bin/names.so"
    done; done; done ;;
  disk) mkdir -p "$HOME/data"; df "$HOME/data"; lsblk
    for round in 1 2 3; do for rate in 1000 5000; do for label in y yhold; do
      run "$bin/$label" $rate --seconds 6 --data-root "$HOME/data" --preload "$bin/names.so"
    done; stages yp $rate disk-$rate-$round --data-root "$HOME/data"; done; done ;;
esac
sudo chown -R "$USER" "$out"
