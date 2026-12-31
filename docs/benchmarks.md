# Benchmarks

Every number here comes from `bench/report.sh` (microbenchmarks and replicated latency),
`bench/sweep.sh` and `bench/failover.py`, run from the same commit. Raw HdrHistogram output is in
[bench/](bench/).

## Host and method

- AMD Ryzen 7 7800X3D (Zen 4, 8 cores / 16 threads, 96 MB L3), 23 GB RAM, Ubuntu 24.04 VM on
  Linux 6.18. Virtualized: no `isolcpus`, and the hypervisor schedules the vCPUs, which shows up as
  millisecond outliers in the far tail.
- The binaries that ship: built by Buck2 in `lto` with clang 20 for x86-64-v3, at c8eb1c7.
- Each part waited until other programs on the machine used less than a quarter of a core, and ran again if
  they took more than 0.6 of one meanwhile. Latency tables hold the median of three such runs.
- The 3-node cluster runs as three local processes. With `--cpus` each node's core thread gets its
  own physical core, its network thread another, and its storage thread the core thread's SMT
  sibling; the load generator is pinned to the last core.
- All three nodes share one virtual disk, which sustains about 110-280 `fdatasync`/s. A real
  deployment gives each node its own disk, so the disk-backed numbers below are a lower bound;
  runs with `DATA_ROOT=/dev/shm` keep the WALs in memory to measure the software path alone.
- Latency is open loop: commands go out at fixed intervals and each is timed from when it was
  scheduled to go out until its ack (commit and apply on the leader) arrives, so a stall counts
  against every command scheduled behind it. Percentiles are from HdrHistogram at 3 significant
  digits.

## Single node

| Benchmark | Result |
|---|---|
| matching engine, 1M-command stream | 43.4M commands/s, 0 allocations, 5.3 MB book |
| per-command apply latency | p50 30 ns, p99 80 ns, p99.9 130 ns |
| record decode / encode | 331M/s / 203M/s |
| CRC32C (SSE4.2) | 12.8 GiB/s |
| command log replay | 118M commands/s |
| SPSC ring, two cores | 48M items/s single, 1.08G items/s in batches of 64, 123 ns round trip |
| WAL, 256-byte entries | 278 entries/s syncing each one; 28.1k entries/s with group commit (110 syncs/s) |
| peer transport, loopback | 1.48M AppendEntries/s, 0.69 writes per 1,000 frames |

## Replicated latency

Three nodes, pinned, open loop for 20 s after 2 s of warm-up, four pipelined sessions on the
leader. Every command was applied in the runs below. One more on disk, at 5k/s, lost its leader when the
shared disk stalled and was run again: see [a slow disk](architecture.md#a-slow-disk).

WALs in memory (the software path):

| Offered rate | p50 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|
| 10k/s | 146 us | 201 us | 1.3 ms | 3.6 ms | 6.1 ms |
| 50k/s | 151 us | 2.1 ms | 7.0 ms | 19.0 ms | 20.9 ms |
| 100k/s | 160 us | 1.6 ms | 12.6 ms | 20.7 ms | 22.3 ms |

![Latency by percentile, WALs in memory](bench/latency-memory.svg)

WALs on the shared virtual disk (every ack waits for the `fdatasync` of two nodes, all three contending
for the same device). Measured when an ack also waited for all the leader had written since:

| Offered rate | p50 | p99 | p99.9 | max |
|---|---|---|---|---|
| 1k/s | 30.9 ms | 44.6 ms | 63.5 ms | 72.8 ms |
| 5k/s | 35.9 ms | 64.0 ms | 121 ms | 131 ms |
| 20k/s | 52.5 ms | 74.5 ms | 86.8 ms | 91.4 ms |

![Latency by percentile, WALs on disk](bench/latency-disk.svg)

Group commit is what keeps the disk case flat: at 20k/s the cluster still applies every command
because each `fdatasync` covers everything that arrived while the previous one ran.

## Batch size

The highest offered rate applied in full with p99 under 10 ms, by how many commands Raft may pack
into one log entry (`--max-entry-bytes`), WALs in memory, rates tried 25k to 300k:

| Commands per entry | Sustained rate | p50 | p99 | p99.9 |
|---|---|---|---|---|
| 1 | 150k/s | 287 us | 7.6 ms | 17.8 ms |
| 8 | 150k/s | 658 us | 6.3 ms | 12.6 ms |
| 64 | 150k/s | 274 us | 3.8 ms | 13.2 ms |
| 512 | 150k/s | 258 us | 2.6 ms | 12.9 ms |
| 1365 (64 KiB) | 150k/s | 762 us | 9.3 ms | 16.9 ms |

One run for each rate, so the latencies vary. The rate does not depend on the batch size any more.

## Failover

100 runs: a client streams commands through the gateways, the leader is killed with SIGKILL, and
the longest gap between consecutive acks is the client-visible unavailability. Election timeout is
10 ticks of 10 ms, randomized per node.

| p50 | p90 | p99 | max | mean |
|---|---|---|---|---|
| 123 ms | 173 ms | 323 ms | 323 ms | 133 ms |

Other programs used part of the machine during these 100 runs.

## Thread pinning

Same cluster at 10k/s, WALs in memory, three runs each:

| | p50 | p99 | p99.9 (median of 3) | worst p99.9 |
|---|---|---|---|---|
| default | 147 us | 200 us | 1.3 ms | 1.8 ms |
| `--cpus` + `--busy-poll` | 146 us | 199 us | 1.8 ms | 1.8 ms |

On a quiet machine pinning makes no difference.

## Reproducing

```sh
build() { tools/buck2 build --target-platforms //buck2:lto "$1" --out "$2"; }
mkdir -p build/release/{node,tools} build/bench/bench
build //node:rme_node build/release/node/rme_node && build //tools:loadgen build/release/tools/loadgen
build //tools:chaos_client build/release/tools/chaos_client
for name in engine queue io; do build "//bench:${name}_bench" "build/bench/bench/${name}_bench"; done
bench/report.sh out/          # microbenchmarks, latency tables, .hgrm files, plots
CPUS="2,8,3 4,10,5 6,12,7" LOADGEN_CPUS=14,15 DATA_ROOT=/dev/shm bench/sweep.sh
DATA_ROOT=/dev/shm python3 bench/failover.py 100
```
