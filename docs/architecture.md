# Architecture

A 3-node replicated limit order book. Clients submit commands to the leader; the command is
replicated with Raft, applied to a deterministic matching engine on every node, and acknowledged
only once it is committed and applied. Every node also publishes the committed command stream as
a sequenced UDP feed.

```mermaid
flowchart LR
  C[clients] -- Submit / Ack --> G
  subgraph node [one node]
    G[gateway thread<br/>Asio] -- SPSC commands --> K
    N[network thread<br/>Asio] -- SPSC messages --> K
    K[core thread<br/>Raft + replica] -- SPSC outbox --> N
    K -- SPSC storage work --> S[storage thread<br/>group commit]
    S -- synced seq --> K
    K -- SPSC acks --> G
    K -- SPSC feed --> M[md thread<br/>sendmmsg]
  end
  N <-- AppendEntries / votes --> P[peers]
  S --> D[(WAL segments<br/>hard state<br/>snapshot)]
  M -- UDP datagrams --> F[feed subscribers]
  F -- snapshot request --> G
```

## Threads

| Thread | Owns | Never does |
|---|---|---|
| core | `Raft`, the `Replica` (order book + sessions), the held-message queue | block, allocate per order, take a lock |
| network | peer sockets, frame decode, reconnects | touch Raft state |
| storage | `DiskStorage` (WAL, hard state, snapshot) | anything but write and sync |
| gateway | client sockets, ack routing | apply or propose itself |
| md | UDP socket, packing | wait for subscribers |

The core spins for a while after its last work, then looks for more every 50 us, and a command on a quiet
cluster meets several such waits. `--busy-poll` never sleeps. It is for clusters that see up to a few hundred
commands a second and care about the median, on machines with a CPU to spare: a node then keeps one busy even
when idle, instead of 0.15 to 0.4 of one at up to 100/s. Median latency with two nodes and WALs on a real disk,
on three 4-vCPU machines:

| Offered rate | default | `--busy-poll` |
|---|---|---|
| 100/s | 0.9, 1.8, 1.8 ms | 0.5, 0.5, 0.5 ms |
| 500/s | 0.8, 1.3, 2.5 ms | 0.4, 0.5, 0.6 ms |

It does not help p99, which the disk sets, and at 10k/s with WALs in memory it makes no difference.

`--cpus` keeps the core, storage and network threads on CPUs you choose. It is for a node that shares
its machine with other busy programs. On a quiet machine it makes little difference, and the gateway thread is not
pinned. One node at 50k/s beside two programs that never sleep, on six 4-vCPU machines: median latency 6.1 to
16.4 ms without it and 3.6 to 10.6 ms with it, lower on every one, by 27 to 56%.

The gateway stops reading a client that is behind on its acks and lets TCP push back, so a client has
to read while it sends. One that is owed too much even so is disconnected, and can reconnect and resend.

What clients can make a gateway hold is bounded, by default to about 1 GB:

| Limit | Default | Past it |
|---|---|---|
| clients at a time, `--max-clients` | 512, and 64 fewer than the limit on open files | the new one is refused |
| replies not taken, all clients | 256 MB and one reply | clients owed more than 256 KB are disconnected, those that take their replies slowest first |
| replies not taken, one client | 16 MB and one reply | it is disconnected |
| sessions used over one connection | 8,192 | it is disconnected |
| time a client takes nothing, or is gone without a word | 15 s | it is disconnected |

Each client allowed adds up to 1.5 MB: 256 KB of replies, the commands it waits for, its read buffer
and its sessions. The kernel's socket buffers and the sessions the replica keeps come on top. With
`--max-clients` at 1,024 or more, clients owed 256 KB or less can fill the 256 MB between them. They
are never disconnected for it, so every client owed more is.

A snapshot for the market data feed is built on the core thread. One is built at a time, for all that
asked before it was begun, and the core then does other work for nine times as long. Clients share
its bytes, which count once among the replies not taken.

How fast a client takes its replies is measured from when they were sent, and it starts as if it had
taken 16 KB. So one that is far away can be disconnected for others that take more meanwhile: with
200 ms to the first acknowledgement it counts as slower than clients that take over 80 KB/s, until
its own replies have picked up speed. That takes enough of those to fill the 256 MB, or clients that
connect again hundreds of times a second to do so. There is no grace period, since the latter would
never leave it.

A client refused because its own dead connections still hold their places gets in once those time
out.

Threads talk only through single-producer single-consumer rings (`core/spsc.hpp`): cached indices
on separate 128-byte lines, acquire/release only, batch push and pop.

The peer port has to be on a private network. Nothing on it is authenticated or encrypted, and nodes
believe what comes over it: anyone who can reach it can send Raft messages as any member, rewrite the
log, or stop a node with a message no member would send.

## Ordering rules

1. A Ready's hard state and entries go to the storage thread with a sequence number. Every reply
   in that Ready, and every committed entry it carries, is held until storage reports that number
   synced (Raft thesis 10.2.1: a vote or an acknowledged entry is durable before anything that
   depends on it leaves).
2. The leader's AppendEntries leave immediately; its own vote toward commit counts only after its
   fsync (`Raft::persisted`). A batch whose entries were replaced in the meantime reports nothing,
   checked by Log Matching on its last index and term.
3. Within one sync the hard state file is replaced before any entry is written, so a crash never
   keeps an entry from a term the node had not durably entered.
4. An ack leaves only after the command's entry is applied on the leader. Retries carry the same
   (session, seq); the replica answers a duplicate from the session cache with the original events.
   A session keeps only its last result. A client that is cut off with several commands in flight and
   resends them still has each applied once, but of those applied before the resend only the last
   comes back with its events. The older ones are acked as `kStale`, without them.

The replicated state is bounded too, by rules that depend on the log alone, so every node applies
them alike. A session is forgotten once 2^20 entries pass without a command from it, or when it is
the least recently used of more than 524,288. Of the stored results, the least recently used are
dropped while they hold more than 524,288 events, but their sessions stay: resending such a command
still does nothing, and is acked as a duplicate without events. So no snapshot is larger than 38 MB,
and any fits in a frame, whose limit is 64 MB. A client that gets `kUnknownSession` for a command it
had sent before cannot tell whether that was applied. This takes 524,288 newer sessions, which
clients that open them as fast as they can manage within seconds.

Rules 1 and 2 live in `ReadyQueue` (`consensus/node.hpp`). The node runs it over its storage thread,
the simulator over a fake disk whose syncs take time, cover several writes and can be torn.

## Storage

- WAL segments are preallocated, written with one `pwritev` per batch and made durable with
  `fdatasync`; truncation is an append of a lower index, compaction an append of a snapshot mark.
- Reserved blocks let a node whose disk fills up go on to the end of its segment. But ext4 and XFS journal the
  first write to each, and the next sync waits for that too. So zeros, which is what such a block reads as, are
  written up to 256 KB ahead of the log's end, and one sync in many pays for all of those blocks.
- A full segment is synced before the next one is created, and segments are removed from the front
  one at a time, each removal synced, so a crash can only damage the end of the last segment. There
  a record with an all-zero sector is a torn write: the log ends at it and the tail is zeroed.
- A process holds a lock on its data directory for as long as it is open, so a second node, or an
  audit, on the same directory is refused before it reads or repairs anything. The kernel drops the
  lock when the process ends, however it ends.
- Open syncs every file and directory it recovers from before reading them. A killed process can
  leave writes and renames in the page cache alone, and once Raft has acted on them a later power
  loss must not take them back.
- A failed fsync ends the process before anything that depends on it is published. The kernel then
  keeps the lost pages as if they were written, and syncs them without an error from then on, so
  open also writes the last segment over itself. Earlier ones were synced before the next existed.
- Anything a crash cannot explain (a missing segment, damage before the last segment, any other CRC
  failure, entries that follow a snapshot the WAL does not mark) makes open refuse, since going on
  could drop synced entries.
- Each WAL record also carries how much of its segment was already synced when it was written. In
  the last segment, damage below that point is refused instead of cut off as a torn write. Nothing
  vouches for the last batch, so damage there still reads as torn. Recording it would take a second
  fsync per batch: at one entry per batch that raised the median commit from 3.3 to 6.5 ms on an SSD
  with ext4, while the field costs nothing measurable. Records from before the field hold a zero
  there and are treated as before; older versions ignore it, so upgrades and downgrades need no step.
- The hard state is durable before any record of its term, so open also refuses a hard state older
  than the newest term in the WAL or snapshot: that file was lost or put back, and the node may have
  voted since. A vote in a term the log never reached leaves no such trace.
- Hard state and snapshot files are replaced with write, fsync, rename, fsync directory.
- Every `--snapshot-every` applied entries (default 100,000), or sooner once they hold
  `--snapshot-every-bytes` (default 64 MB), the core snapshots the replica and compacts the log
  behind it. The cut is the replica's applied index, which trails Raft's while
  applies are held for storage, so compaction keeps up under continuous load and drops only entries
  that are already durable. A leader that has yet to send some follower those entries waits for up
  to one more interval, so while a node is down the log holds at most twice as much. That is 128 MB
  by default, plus what is not applied yet, in memory and to replay after a restart; the WAL takes
  up to two 64 MB segments more on disk. `--snapshot-every 0` turns both limits off. Closed WAL
  segments whose entries all sit below the latest snapshot mark are deleted after the next sync, and
  synced segments are dropped from the page cache.
- Freeing 100,000 entries at once would hold the core for 4 to 8 ms, so what a cut drops is freed as new entries
  arrive, at least twice as fast. On a node that gets none it stays in memory, on top of the limit above.
- The replica counts sequenced records and its snapshot carries the count, so market data seqs
  continue across restarts and installed snapshots.

## A slow disk

A command counts as committed once two of the three nodes have it on disk, so a slow disk under a follower
holds nothing up unless the third node is gone. One under the leader does, since it answers a command only
once everything it wrote before is on its own disk. Its heartbeats do not wait for that, so the others
would stay loyal for as long as the disk hangs. After 10 election timeouts in which its disk finishes
nothing, 1 s by default, it hands over: it steps down if the others answer and hold everything it has
committed, so that they can go on without it. Clients then waited 1.2 s in all, however long the disk hung.
Under load it goes sooner. Once 1,024 writes wait for the disk it takes on no more and sends nothing,
heartbeats included, so the others elect a leader without being asked.

A shorter stall costs clients its own length, so handing over sooner would gain little and move the lead for
a disk that is merely slow, as when it writes a snapshot of up to 38 MB. By design, a disk that finishes
something within every 10 timeouts keeps the lead, however slow that makes it. A node whose disk hangs
cannot ask for votes, so it does not take the lead back until the disk answers. A single node never steps
down.

If the disks of two nodes stall for longer than an election takes, 100 to 200 ms by default, the leader
hears nothing in time and steps down. Votes have to be on disk as well, so elections repeat until the
disks are fast again. No acked command is lost, and the cluster goes on by itself: after 8 forced stalls
it took commands again on the first try. Where disks stall more often, `--election-ticks` waits longer,
10 ms for each tick. A dead leader is then replaced, and one whose disk hangs hands over, that much later.
`compose.yaml` sets 50, because its three nodes share a disk.

## Losing a disk

A node that restarts with an empty data directory would otherwise act as a new member and could
vote again in a term it already voted in. After replacing a node's disk, start it with
`--lost-state`, or create an empty `LOST_STATE` file in its data directory before it starts. The
node then rejoins without voting and without counting toward any commit quorum until it has
learned every peer's term and caught up to a leader of the current term. It removes the marker
itself, but only once the term, vote and entries that ended recovery are durable, so a crash at any
point before that keeps the protection. Recover one node at a time, and wait for the marker to go
before the next: with two of three nodes recovering, no leader can be elected, and recovery needs
one.

A node that refuses to open a damaged data directory is brought back the same way: clear the
directory, then start it with `--lost-state`.

Messages can outlive the disk they were about. Every start of a node draws a random 64-bit
incarnation; a request names the incarnation it is meant for and the answer repeats it, so acks,
votes, terms and commit indexes from before the loss are not taken for current ones. This assumes
only that two starts of one node never draw the same number.

The incarnation changed the peer protocol, and nodes speak only one version of it: a node cuts off a
peer that speaks another and logs an error naming it. Upgrade all nodes together, since a cluster
with mixed versions has only as many voters as run the same one. Its number also changes with what an
entry does to the state, as it did for the limits on sessions and results. A node refuses to start
from a snapshot that is past them. One whose state was past them and came back below starts, and may
then disagree with the others for good, so such a cluster needs the steps in
[release.md](release.md#upgrading-to-the-limits-on-sessions-and-results). Time alone does not bring a
state below the limits: a session expires after 2^20 more entries, and an idle cluster writes none.

## Verification

| Layer | Tool | Where |
|---|---|---|
| protocol | TLA+ model of elections and AppendEntries, checked by TLC | `spec/`, `tlc.yml` |
| consensus | deterministic simulator: fake clock, network, disk; swarm fault schedules; invariant checker | `sim/`, 950 seeds plus every bug-log seed per PR, a new block of 100,000 nightly |
| engine | replay of 10M commands built by CMake with gcc and by Buck2 with clang must produce the same book hash | `replay-gate` |
| wire | libFuzzer over record, frame and Raft message decoders | `fuzz/` |
| real IO tests | every one run hundreds of times, also starved of CPU and of disk | `tools/stress.py`, nightly |
| threads | TSan over the whole suite | `tsan` |
| real IO | Docker chaos: kill, partition, latency, pause, disk wipe, each with whole logs and with nodes compacting every 1,000 entries; state audit and Porcupine | `chaos/`, nightly |

Each commit runs 900 seeds of its own, picked by its hash, so every push explores new ones and a
rerun repeats them. Seeds 1 to 50 run twice, in separate processes, and must leave the same trace.
When a seed fails, CI runs the 900 on the parent commit too and says whether the bug is new or was
already there; the check fails either way.

The simulator counts the seeds that reach each rare situation in `sim/situations.hpp`, such as a
snapshot installed during an election. The nightly fails if one is never reached.

## Replaying a failing seed

The simulator is a pure function of its seed, so any failure reproduces exactly:

```sh
tools/buck2 run //tools:sim -- --seeds 4242 --verbose   # one seed with its fault schedule and trace
tools/sim_seeds.py pr                                    # what CI runs for this commit
```

A chaos run keeps its nemesis schedule, client history, every node's data directory and a copy of
each disk it wiped:

```sh
FAULTS=kill,partition SEED=7 chaos/run.sh && chaos/check.sh chaos/runs/kill,partition-snap0-7
SNAPSHOT_EVERY=1000 FAULTS=wipe SEED=7 chaos/run.sh && chaos/check.sh chaos/runs/wipe-snap1000-7
```

The first form keeps whole logs, which the audit replays from index 1. In the second the nodes
compact and install snapshots, and the audit checks each snapshot against a replay of the entries
still present in the WAL files. It refuses a run whose files no longer hold every entry below the
newest snapshot, since the acks there could not all be checked.

## Layout

| Directory | Contents |
|---|---|
| `core/` | strong types, RNG, hashing, SPSC ring |
| `engine/` | order book, price ladder, order pool, sessions, snapshots |
| `codec/` | fixed-size command records, CRC32C |
| `consensus/` | sans-IO Raft: PreVote, CheckQuorum, pipelining, compaction, InstallSnapshot, recovery |
| `sim/` | deterministic simulator and checker |
| `io/` | frames, WAL, `DiskStorage`, storage thread, peer transport |
| `node/`, `gateway/`, `md/` | the node binary, client protocol, market data |
| `chaos/`, `bench/` | fault injection, history checks, load generation |
| `buck2/`, `third_party/` | toolchain, build modes and pinned dependencies ([building](build.md)) |
