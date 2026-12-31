// simprobe <mode> <first> <count>: swarm seeds bent toward what applying ahead of the disk changes
#include <cstdlib>
#include <iostream>
#include <string>
#include "sim/cluster.hpp"
#include "sim/swarm.hpp"
using namespace rme; using namespace rme::sim;
int main(int, char** a) {
  const std::string mode = a[1]; const std::uint64_t first = std::stoull(a[2]), count = std::stoull(a[3]);
  std::uint64_t failed = 0, ahead = 0, snaps = 0, crashes = 0, wipes = 0, elected = 0;
  for (std::uint64_t seed = first; seed < first + count; ++seed) {
    SimConfig c = swarm(seed); Rng r(seed ^ 0xABCDEF);
    const std::uint64_t election = c.raft.election_ticks * c.tick_interval.value();
    c.workload.snapshot_every = 1 + r.below(12); c.workload.snapshot_every_bytes = 0; c.workload.propose_per_mille = 500 + r.below(500);
    c.faults.torn_writes = true; c.faults.crash_one_in = 100 + r.below(1500); c.faults.sync_crash_one_in = r.chance(1, 2) ? 50 + r.below(1000) : 0; c.faults.min_down = Time(10); c.faults.max_down = Time(10 + r.below(500));
    c.storage.max_sync = Time(1 + r.below(election / 2)); c.storage.stall = 1 + r.below(100); c.storage.max_stall = Time(election * (1 + r.below(8)));
    c.storage.hang_one_in = 10 + r.below(200); c.storage.max_hang = Time(election * (2 + r.below(40))); c.storage.room = r.chance(1, 2) ? 1 + r.below(64) : 0; c.storage.batch_one_in = 2 + r.below(8);
    if (mode == "single") { c.nodes = 1; c.network.partitions = false; c.faults.wipe_one_in = 0; }
    else if (mode == "five") c.nodes = 5; else c.nodes = 3;
    if (mode == "wipe" || (mode == "five" && r.chance(1, 2))) { c.faults.wipe_one_in = 300 + r.below(3000); c.network.late = r.below(100); c.network.late_by = c.faults.max_down + Time(r.below(2000)) + c.network.max_latency; }
    c.duration = Time(60'000); c.heal_window = Time(60'000);
    const SimStats s = Cluster(c).run();
    ahead += s.reached.at(13); snaps += s.snapshots; crashes += s.crashes; wipes += s.wipes; elected += s.applied;
    if (!s.violations.empty()) { ++failed; if (failed <= 10) std::cout << "FAIL mode=" << mode << " seed=" << seed << " " << s.violations.front() << "\n  " << describe(c) << std::endl; }
  }
  std::cout << "SIMPROBE mode=" << mode << " seeds=" << first << "+" << count << " failed=" << failed << " leader_ahead_of_disk=" << ahead << " cuts=" << snaps << " crashes=" << crashes << " wipes=" << wipes << " applied=" << elected << std::endl;
}
