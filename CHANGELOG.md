# Changelog

Versions follow [SemVer](https://semver.org); [docs/release.md](docs/release.md) says what they cover.

## 0.1.0

The first release: a limit order book replicated over three nodes with Raft.

- **Matching:** limit, market, cancel and replace orders in price-time priority, on a deterministic
  single-threaded engine that does not allocate per order.
- **Replication:** a command is acknowledged once a majority has it on disk and the leader has applied it.
  Sessions make a resent command apply once. A node that lost its disk rejoins without endangering
  what was committed.
- **Market data:** every node publishes the committed commands as a sequenced UDP feed, with snapshots
  for subscribers that missed some.
- **Limits:** clients, sessions, stored results, unread replies and the log are all bounded, so neither a
  client nor a node that is away can exhaust a node's memory.
- **Artifacts:** the node for x86-64-v3, its symbols, an image without a shell, an SBOM,
  checksums and signed provenance. The build is reproducible bit for bit.

Known limits:

- Clients and peers are not authenticated and nothing is encrypted. Keep both ports on a private network.
- The cluster has three nodes and one book. Its members are fixed when it starts.
- If the disks of two nodes stall for more than about 100 ms, the cluster stops taking commands until they
  are fast again. `--election-ticks` makes it more patient.
- A flood of new sessions can push out idle ones. A client that resends a command after that is told
  that its session is unknown, and cannot tell whether the command was applied.
