#!/bin/bash
# hang.sh <rate>|slow : v0.1.1 against this branch, in turn, with the leader's disk hung
BASE=5251f3120cbda600e2754cc0bb58d6ba21a7277c; git fetch -q --depth 1 origin $BASE || exit 1; git worktree add -q --detach $PWD/../base $BASE || exit 1
gcc -O2 -shared -fPIC -o hang.so trial/hang.c -ldl || exit 1; export RME_HANG=/dev/shm/hang; O=$PWD/out; mkdir -p $O
tools/buck2 build --target-platforms //buck2:lto //node:rme_node --out $O/new 2>&1 | grep -E "error|BUILD"; tools/buck2 build --target-platforms //buck2:lto //trial:hangbench --out $O/bench 2>&1 | grep -E "error|BUILD"
(cd ../base && tools/buck2 build --target-platforms //buck2:lto //node:rme_node --out $O/v011 2>&1 | grep -E "error|BUILD"); sha256sum $O/*; lscpu | grep "Model name"
one() { # version rate hang slow down
  local v=$1 base=$((11000 + RANDOM % 18000)) d m=() p=(); d=$(mktemp -d -p /dev/shm); rm -rf $RME_HANG; mkdir -p $RME_HANG; shift; for i in 1 2 3; do m+=(--member 127.0.0.1:$((base+i))); done
  for i in 1 2 3; do LD_PRELOAD=$PWD/hang.so $O/$v --id $i --data-dir $d/$i --listen 127.0.0.1 --client-port $((base+10+i)) "${m[@]}" > $d/n$i.log 2>&1 & p+=($!); done
  sleep 1.5; local up=0; for i in ${p[@]}; do kill -0 $i 2>/dev/null && up=$((up + 1)); done; [ $up = 3 ] || grep -h -i error $d/n*.log | head -2 | sed 's/^/HANG node down: /'; echo "HANG $v $(timeout 120 $O/bench $base $1 $2 $3 $4 $RME_HANG ${p[@]} 2>&1 | tail -1) up=$up wins=$(cat $d/n*.log | grep -c 'role 3') handed_over=$(cat $d/n*.log | grep -c 'gave up')"
  rm -rf $RME_HANG; kill -9 "${p[@]}" 2>/dev/null; wait "${p[@]}" 2>/dev/null; rm -rf $d; }
for r in $(seq ${2:-3}); do vs="v011 new"; [ $((r % 2)) = 0 ] && vs="new v011"
  if [ $1 = slow ]; then for s in 50 150 400 900; do for rate in 100 5000 50000; do for v in $vs; do one $v $rate 12 $s 0; done; done; done
  else for down in ${3:-0 1}; do for h in 3 31 0; do for v in $vs; do one $v $1 $h 0 $down; done; done; done; fi; done
