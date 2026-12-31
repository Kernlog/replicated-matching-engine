#!/bin/bash
# crashplants.sh : what the crash probe says of the branch, and of each bug in what it runs
P="--target-platforms //buck2:release"; mkdir -p out
for b in none snapshot_before_its_entries mark_before_snapshot_file snapshot_ack_not_held reply_without_write_not_held cut_counts_as_persisted; do [ $b = none ] || trial/plants.py $b || exit 1
  tools/buck2 build $P //trial:crashprobe --out out/c 2>&1 | grep -E "error|FAILED"; echo "PLANT $b"; (ulimit -v 4000000; timeout 900 out/c 1 400 2>&1 | grep -aE "CRASHPROBE|FAIL|ssert" | cut -c1-420 | (head -3; tail -1)); git checkout -q -- consensus io node sim; done
