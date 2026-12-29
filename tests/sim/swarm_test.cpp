#include "sim/swarm.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>

#include "sim/cluster.hpp"

namespace rme::sim {
namespace {

TEST(SwarmTest, EachFaultTypeIsBothOnAndOffAcrossSeeds) {
  constexpr int kSeeds = 400;
  int drop = 0;
  int partitions = 0;
  int crash = 0;
  int sync_crash = 0;
  int five_nodes = 0;
  for (std::uint64_t seed = 1; seed <= kSeeds; ++seed) {
    const SimConfig config = swarm(seed);
    drop += config.network.drop > 0 ? 1 : 0;
    partitions += config.network.partitions ? 1 : 0;
    crash += config.faults.crash_one_in > 0 ? 1 : 0;
    sync_crash += config.faults.sync_crash_one_in > 0 ? 1 : 0;
    five_nodes += config.nodes == 5 ? 1 : 0;
  }
  for (const int on : {drop, partitions, crash, sync_crash}) {
    EXPECT_GT(on, kSeeds / 2 - 50);
    EXPECT_LT(on, kSeeds / 2 + 50);
  }
  EXPECT_GT(five_nodes, kSeeds / 4 - 40);
  EXPECT_LT(five_nodes, kSeeds / 4 + 40);
}

TEST(SwarmTest, ConfigIsAPureFunctionOfTheSeed) {
  EXPECT_EQ(describe(swarm(7)), describe(swarm(7)));
  std::set<std::string> seen;
  for (std::uint64_t seed = 1; seed <= 100; ++seed) {
    seen.insert(describe(swarm(seed)));
  }
  EXPECT_EQ(seen.size(), 100U);
}

TEST(SwarmTest, SwarmSeedsKeepEverySafetyInvariant) {
  for (std::uint64_t seed = 1; seed <= 100; ++seed) {
    SimConfig config = swarm(seed);
    config.duration = Time(50'000);
    const SimStats stats = Cluster(config).run();
    EXPECT_TRUE(stats.violations.empty())
        << "seed " << seed << " (" << describe(config) << "): " << stats.violations.front();
    EXPECT_GT(stats.recovered_after, Time(0)) << "seed " << seed;
  }
}

// Alone from the start, the follower returns with a hundred seconds of log to replay an entry per
// round trip, and twenty to do it in. It keeps going, which is not a violation.
TEST(SwarmTest, FollowerStillReplayingABacklogIsSlowNotStuck) {
  for (std::uint64_t seed = 1; seed <= 5; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.network.min_latency = Time(20);
    config.network.max_latency = Time(20);
    config.network.partitions = true;
    config.network.min_partition_gap = Time(1);
    config.network.max_partition_gap = Time(1);
    config.network.min_partition = config.duration;
    config.network.max_partition = config.duration;
    config.faults.crash_one_in = 0;
    config.workload.propose_per_mille = 1000;
    config.workload.snapshot_every = 0;
    config.raft.max_entries_per_append = 1;
    config.raft.max_inflight = 1;
    Cluster cluster(config);
    const SimStats stats = cluster.run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_EQ(cluster.now(), config.duration + config.heal_window) << "seed " << seed;
    int behind = 0;
    for (std::size_t i = 0; i < cluster.size(); ++i) {
      behind += cluster.machine(i).applied() < cluster.heal_mark() ? 1 : 0;
    }
    EXPECT_EQ(behind, 1) << "seed " << seed;
  }
}

// Seeds that found B-001 (unbounded uncommitted log under overload): they must recover after heal.
TEST(SwarmTest, RegressionSeedsRecover) {
  for (const std::uint64_t seed : {59U, 161U, 239U, 291U, 446U, 463U}) {
    const SimStats stats = Cluster(swarm(seed)).run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_GT(stats.recovered_after, Time(0)) << "seed " << seed;
  }
}

}  // namespace
}  // namespace rme::sim
