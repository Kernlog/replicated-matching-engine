#include "sim/swarm.hpp"

#include <algorithm>
#include <string>

#include "core/rng.hpp"

namespace rme::sim {

namespace {

std::uint32_t rate(Rng& rng, bool on, std::uint64_t max_per_mille) {
  return on ? static_cast<std::uint32_t>(1 + rng.below(max_per_mille)) : 0U;
}

}  // namespace

SimConfig swarm(std::uint64_t seed) {
  Rng rng(seed ^ 0x5A5A5A5A5A5A5A5AULL);
  SimConfig config;
  config.seed = seed;
  config.nodes = rng.chance(1, 4) ? 5 : 3;
  config.network.min_latency = Time(1);
  config.network.max_latency = Time(2 + rng.below(40));
  config.network.drop = rate(rng, rng.chance(1, 2), 200);
  config.network.delay = rate(rng, rng.chance(1, 2), 100);
  config.network.delay_spike = Time(20 + rng.below(200));
  config.network.duplicate = rate(rng, rng.chance(1, 2), 100);
  config.network.reorder = rate(rng, rng.chance(1, 2), 100);
  config.network.partitions = rng.chance(1, 2);
  config.network.min_partition_gap = Time(500 + rng.below(3000));
  config.network.max_partition_gap = config.network.min_partition_gap + Time(rng.below(8000));
  config.network.min_partition = Time(50 + rng.below(500));
  config.network.max_partition = config.network.min_partition + Time(rng.below(3000));
  config.faults.crash_one_in =
      rng.chance(1, 2) ? static_cast<std::uint32_t>(200 + rng.below(5000)) : 0;
  config.faults.sync_crash_one_in =
      rng.chance(1, 2) ? static_cast<std::uint32_t>(100 + rng.below(5000)) : 0;
  config.faults.torn_writes = rng.chance(1, 2);
  config.faults.min_down = Time(20 + rng.below(200));
  config.faults.max_down = config.faults.min_down + Time(rng.below(3000));
  config.workload.propose_per_mille = static_cast<std::uint32_t>(50 + rng.below(950));
  config.workload.clients.count = static_cast<std::uint32_t>(1 + rng.below(24));
  config.workload.clients.retry_after = Time(100 + rng.below(900));
  config.workload.snapshot_every = rng.chance(1, 4) ? 0 : 16 + rng.below(512);
  config.faults.wipe_one_in =
      rng.chance(1, 3) ? static_cast<std::uint32_t>(2000 + rng.below(20000)) : 0;
  const std::uint64_t floor_ticks =
      std::max<std::uint64_t>(3, (4 * config.network.max_latency.value() + 9) / 10);
  config.raft.election_ticks = static_cast<std::uint32_t>(floor_ticks + rng.below(16));
  config.raft.max_entries_per_append = rng.chance(1, 3) ? 1 : 1 + rng.below(64);
  config.raft.max_inflight = static_cast<std::uint32_t>(1 + rng.below(8));
  config.raft.pre_vote = rng.chance(1, 2);
  config.raft.check_quorum = rng.chance(1, 2);
  if (config.faults.wipe_one_in != 0) {
    config.network.late = rate(rng, rng.chance(1, 2), 100);
    config.network.late_by =
        config.faults.max_down + Time(rng.below(4000)) + config.network.max_latency;
  }
  // A stream of its own, so the seeds that leave it off keep the run they always had.
  Rng transfer(seed ^ 0x3C3C3C3C3C3C3C3CULL);
  if (transfer.chance(1, 4)) {
    config.network.snapshot_transfer = Time(1 + transfer.below(5000));
    config.network.snapshots_block = transfer.chance(1, 2);
  }
  // Likewise. Slow enough to overlap many steps, but no slower than elections can bear; a stall
  // outlasts one or several.
  Rng storage(seed ^ 0xA5A5A5A5A5A5A5A5ULL);
  if (storage.chance(3, 4)) {
    const std::uint64_t election = config.raft.election_ticks * config.tick_interval.value();
    config.storage.max_sync = Time(1 + storage.below(election / 4));
    config.storage.stall = rate(storage, storage.chance(1, 2), 20);
    config.storage.max_stall = Time(election * (1 + storage.below(8)));
    config.storage.batch_one_in = static_cast<std::uint32_t>(2 + storage.below(8));
  }
  // Likewise, with a constant that leaves it off for every seed pinned in the tests. An entry holds
  // up to 24 commands of 48 bytes.
  Rng size(seed ^ 0x007B007B007B007BULL);
  if (size.chance(1, 4) && config.workload.snapshot_every != 0) {
    config.workload.snapshot_every_bytes = 1024 + size.below(32'768);
  }
  // Likewise. Fewer sessions than clients, or fewer results, so that some are lost all the time.
  Rng limits(seed ^ 0x115E115E115E115EULL);
  if (limits.chance(1, 4)) {
    config.replica.max_sessions = 1 + limits.below(24);
    config.replica.max_result_events = 1 + limits.below(24);
  }
  // Likewise. Long enough for a leader to run out of room for writes, and short enough to end well
  // inside the heal window.
  Rng hang(seed ^ 0x001B001B001B001BULL);
  if (hang.chance(1, 4)) {
    const std::uint64_t election = config.raft.election_ticks * config.tick_interval.value();
    config.storage.hang_one_in = static_cast<std::uint32_t>(100 + hang.below(2000));
    config.storage.max_hang = Time(std::min<std::uint64_t>(election * 40, 10'000));
    config.storage.room = hang.chance(1, 2) ? 1 + hang.below(64) : 0;
  }
  return config;
}

std::string describe(const SimConfig& config) {
  const auto& n = config.network;
  const auto& f = config.faults;
  return "nodes=" + std::to_string(config.nodes) +
         " latency=" + std::to_string(n.min_latency.value()) + ".." +
         std::to_string(n.max_latency.value()) + " drop=" + std::to_string(n.drop) +
         " delay=" + std::to_string(n.delay) + " dup=" + std::to_string(n.duplicate) +
         " reorder=" + std::to_string(n.reorder) + " late=" + std::to_string(n.late) + "x" +
         std::to_string(n.late_by.value()) +
         " transfer=" + std::to_string(n.snapshot_transfer.value()) +
         (n.snapshots_block ? " blocking" : "") + " partitions=" + (n.partitions ? "on" : "off") +
         " crash=1/" + std::to_string(f.crash_one_in) + " sync_crash=1/" +
         std::to_string(f.sync_crash_one_in) + " torn=" + (f.torn_writes ? "on" : "off") +
         " wipe=1/" + std::to_string(f.wipe_one_in) +
         " sync=" + std::to_string(config.storage.max_sync.value()) +
         " stall=" + std::to_string(config.storage.stall) + "x" +
         std::to_string(config.storage.max_stall.value()) + " hang=1/" +
         std::to_string(config.storage.hang_one_in) + "x" +
         std::to_string(config.storage.max_hang.value()) +
         " room=" + std::to_string(config.storage.room) + " batch=1/" +
         std::to_string(config.storage.batch_one_in) +
         " clients=" + std::to_string(config.workload.clients.count) +
         " snapshot_every=" + std::to_string(config.workload.snapshot_every) +
         " snapshot_every_bytes=" + std::to_string(config.workload.snapshot_every_bytes) +
         " propose=" + std::to_string(config.workload.propose_per_mille) + "/1000" +
         " election=" + std::to_string(config.raft.election_ticks) +
         " per_append=" + std::to_string(config.raft.max_entries_per_append) +
         " inflight=" + std::to_string(config.raft.max_inflight) +
         " sessions=" + std::to_string(config.replica.max_sessions) +
         " results=" + std::to_string(config.replica.max_result_events) +
         " prevote=" + (config.raft.pre_vote ? "on" : "off") +
         " checkquorum=" + (config.raft.check_quorum ? "on" : "off");
}

}  // namespace rme::sim
