#!/bin/bash
# probes.sh sim|crash : the reviewer's sweeps over the branch as it is
P="--target-platforms //buck2:release"; mkdir -p out; for b in simprobe crashprobe; do tools/buck2 build $P //trial:$b --out out/$b 2>&1 | grep -E "error|BUILD"; done; lim() { ulimit -v 3000000; "$@"; }
if [ $1 = sim ]; then for m in cut wipe five single; do for k in 0 1 2 3; do (lim timeout 1500 out/simprobe $m $((k * 100000 + 1)) 1500 2>&1) | tail -12 & done; wait; done
  tools/buck2 build $P //tools:sim --out out/sim > /dev/null 2>&1; timeout 2400 tools/sim_seeds.py range 900000 10000 --all-situations | tail -30
else for k in 0 1 2 3; do (lim timeout 2400 out/crashprobe $((k * 1000000 + 1)) 3000 2>&1) | tail -12 & done; wait; fi
