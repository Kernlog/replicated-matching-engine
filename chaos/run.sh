#!/usr/bin/env bash
# One chaos run: fresh cluster, workload and nemesis side by side, then a clean stop so every
# node's WAL is final for the checker. SNAPSHOT_EVERY=0 keeps every node's whole log for the audit;
# a small interval makes nodes compact, restart from snapshots and install them on each other.
set -euo pipefail
cd "$(dirname "$0")/.."
faults=${FAULTS:-kill,partition,latency,pause}
seconds=${SECONDS_PER_RUN:-60}
seed=${SEED:-1}
export SNAPSHOT_EVERY=${SNAPSHOT_EVERY:-0}
export ELECTION_TICKS=${ELECTION_TICKS:-10}
out=${OUT:-chaos/runs/$faults-snap$SNAPSHOT_EVERY-$seed}
client=${CLIENT:-build/release/tools/chaos_client}
mkdir -p "$out"
# Copying onto a directory left by an earlier run would nest the new data beneath the old.
rm -rf "$out"/node[123] "$out"/wiped-*
echo "$SNAPSHOT_EVERY" > "$out/snapshot_every"
docker build -q -t rme-chaos-tools:local chaos >/dev/null
docker compose down -v --remove-orphans >/dev/null 2>&1 || true
# Compose restarts a crashed node, so every death is recorded and must be one the nemesis caused.
docker events --filter event=die --filter "label=com.docker.compose.project.working_dir=$PWD" \
  --filter label=com.docker.compose.oneoff=False \
  --format '{{.Actor.Attributes.name}} exit {{.Actor.Attributes.exitCode}}' > "$out/deaths.log" &
deaths=$!
trap 'kill "$deaths" 2>/dev/null || true' EXIT
docker compose up -d --wait >/dev/null
"$client" --member 127.0.0.1:7001 --member 127.0.0.1:7002 --member 127.0.0.1:7003 \
  --workers "${WORKERS:-8}" --seconds "$seconds" --out "$out/history.tsv" &
workload=$!
python3 chaos/nemesis.py --faults "$faults" --seconds "$((seconds - 10))" --seed "$seed" --out "$out"
failed=0
wait "$workload" || { echo "$out: the cluster stopped serving clients" >&2; failed=1; }
docker compose stop >/dev/null
for node in node1 node2 node3; do
  docker compose cp "$node:/data" "$out/$node" >/dev/null
done
echo "$out: $(wc -l < "$out/history.tsv") operations, $(grep -c . "$out/nemesis.tsv") faults"
sleep 1
killed=$(grep -cE $'\t(kill|wipe) node' "$out/nemesis.tsv" || true)
died=$(grep -cv ' exit 0$' "$out/deaths.log" || true)
stopped=$(grep -c ' exit 0$' "$out/deaths.log" || true)
if [ "$died" != "$killed" ] || [ "$stopped" != 3 ]; then
  echo "$out: $killed nodes killed but $died died; $stopped of 3 stopped cleanly" >&2
  cat "$out/deaths.log" >&2
  failed=1
fi
exit "$failed"
