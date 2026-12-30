#include "sim/cluster.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace rme::sim {
namespace {

TEST(ClusterTest, FaultFreeReplicasConvergeOnTheSameBook) {
  SimConfig config;
  config.duration = Time(20'000);
  config.workload.stop_at = Time(18'000);
  config.heal_window = Time(0);
  config.faults.crash_one_in = 0;
  Cluster cluster(config);
  const SimStats stats = cluster.run();
  EXPECT_GT(stats.clients.acked, 300U);
  EXPECT_EQ(stats.crashes, 0U);
  for (std::size_t i = 0; i < cluster.size(); ++i) {
    EXPECT_EQ(cluster.machine(i).applied(), cluster.machine(0).applied()) << i;
    EXPECT_EQ(cluster.machine(i).book_hash(), cluster.machine(0).book_hash()) << i;
    EXPECT_EQ(cluster.machine(i).events_hash(), cluster.machine(0).events_hash()) << i;
  }
  EXPECT_EQ(cluster.machine(0).commands(), stats.clients.acked);
  EXPECT_EQ(stats.clients.retries, 0U);
}

TEST(ClusterTest, CrashesInsideSyncRecover) {
  SimConfig config;
  config.duration = Time(50'000);
  config.workload.stop_at = Time(45'000);
  config.faults.crash_one_in = 0;
  config.faults.sync_crash_one_in = 200;
  Cluster cluster(config);
  const SimStats stats = cluster.run();
  EXPECT_GT(stats.sync_crashes, 10U);
  EXPECT_GT(stats.applied, 0U);
  std::size_t up = 0;
  for (std::size_t i = 0; i < cluster.size(); ++i) {
    up += cluster.up(i) ? 1U : 0U;
  }
  EXPECT_GE(up, 2U);
}

TEST(ClusterTest, SlowSyncsAreSharedAndReplicasStillAgree) {
  SimConfig config;
  config.duration = Time(20'000);
  config.workload.stop_at = Time(18'000);
  config.heal_window = Time(0);
  config.faults.crash_one_in = 0;
  config.storage.max_sync = Time(60);
  Cluster cluster(config);
  const SimStats stats = cluster.run();
  EXPECT_TRUE(stats.violations.empty()) << stats.violations.front();
  EXPECT_GT(stats.writes, stats.syncs * 5 / 4);
  EXPECT_GT(stats.clients.acked, 100U);
  for (std::size_t i = 0; i < cluster.size(); ++i) {
    EXPECT_EQ(cluster.machine(i).applied(), cluster.machine(0).applied()) << i;
    EXPECT_EQ(cluster.machine(i).book_hash(), cluster.machine(0).book_hash()) << i;
  }
}

TEST(ClusterTest, FiveNodesRun) {
  SimConfig config;
  config.nodes = 5;
  config.duration = Time(20'000);
  const SimStats stats = Cluster(config).run();
  EXPECT_GT(stats.applied, 1000U);
}

TEST(ClusterTest, RecoversAfterHealFromHeavyFaults) {
  SimConfig config;
  config.seed = 11;
  config.duration = Time(30'000);
  config.network.drop = 300;
  config.network.partitions = true;
  config.network.min_partition_gap = Time(500);
  config.network.max_partition_gap = Time(1000);
  config.network.min_partition = Time(2000);
  config.network.max_partition = Time(4000);
  config.faults.crash_one_in = 300;
  config.faults.sync_crash_one_in = 300;
  const SimStats stats = Cluster(config).run();
  EXPECT_TRUE(stats.violations.empty()) << stats.violations.front();
  EXPECT_GT(stats.recovered_after, Time(0));
  EXPECT_LT(stats.recovered_after, Time(5'000));
}

TEST(ClusterTest, ReportsLivenessFailureWhenTheWindowIsTooShort) {
  SimConfig config;
  config.duration = Time(5'000);
  config.heal_window = Time(1);
  config.workload.stop_at = Time(0);
  const SimStats stats = Cluster(config).run();
  ASSERT_EQ(stats.violations.size(), 4U);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_NE(stats.violations[i].find("is stuck"), std::string::npos) << stats.violations[i];
  }
  EXPECT_NE(stats.violations.back().find("no majority"), std::string::npos);
}

TEST(ClusterTest, ReportsANodeStillRecoveringWhenTheWindowEnds) {
  int reported = 0;
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.duration = Time(20'000);
    config.heal_window = Time(5);
    config.faults.crash_one_in = 0;
    config.faults.wipe_one_in = 400;
    // Down long enough to count as idle, with a window too short to hear from the leader.
    config.faults.min_down = Time(3'000);
    config.faults.max_down = Time(3'000);
    config.workload.snapshot_every = 64;
    for (const std::string& violation : Cluster(config).run().violations) {
      reported += violation.ends_with("is still recovering") ? 1 : 0;
    }
  }
  EXPECT_GT(reported, 0);
}

TEST(ClusterTest, EveryNodeCatchesUpAfterHealThoughSnapshotsWereSlow) {
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.duration = Time(30'000);
    config.network.snapshot_transfer = Time(3'000);
    config.workload.snapshot_every = 64;
    config.faults.crash_one_in = 500;
    Cluster cluster(config);
    const SimStats stats = cluster.run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_GT(stats.network.slow_snapshots, 0U) << seed;
    for (std::size_t i = 0; i < cluster.size(); ++i) {
      EXPECT_GT(cluster.machine(i).applied(), cluster.heal_mark()) << "seed " << seed;
    }
  }
}

TEST(ClusterTest, WipedNodesRejoinThroughRecovery) {
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.duration = Time(60'000);
    config.faults.crash_one_in = 0;
    config.faults.wipe_one_in = 400;
    config.workload.snapshot_every = 64;
    const SimStats stats = Cluster(config).run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_GT(stats.wipes, 3U) << seed;
    EXPECT_GT(stats.snapshots, 3U) << seed;
    EXPECT_GT(stats.recovered_after, Time(0)) << seed;
  }
}

TEST(ClusterTest, CompactsByBytesWithTheEntryLimitOutOfReach) {
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.faults.crash_one_in = 500;
    config.workload.snapshot_every = 1'000'000;
    EXPECT_EQ(Cluster(config).run().snapshots, 0U) << seed;
    config.workload.snapshot_every_bytes = 8192;
    const SimStats stats = Cluster(config).run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_GT(stats.snapshots, 3U) << seed;
  }
}

TEST(ClusterTest, ReplicasAgreeOnWhatTheyForgetAtTheirLimits) {
  std::uint64_t forgotten = 0;
  std::uint64_t dropped = 0;
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.network.drop = 50;
    config.faults.crash_one_in = 500;
    config.workload.clients.count = 12;
    config.replica.max_sessions = 10;
    config.replica.max_result_events = 8;
    const SimStats stats = Cluster(config).run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    EXPECT_GT(stats.snapshots, 3U) << seed;
    forgotten += stats.reached.at(static_cast<std::size_t>(Situation::kSessionForgotten));
    dropped += stats.reached.at(static_cast<std::size_t>(Situation::kResultDropped));
  }
  EXPECT_GT(forgotten, 100U);
  EXPECT_GT(dropped, 100U);
}

// How often depends on the seeds. When a leader must hand over, and when not, is in
// StalledDiskTest; this shows that it happens among real elections and breaks no invariant.
TEST(ClusterTest, ALeaderWhoseDiskHangsHandsOver) {
  std::uint64_t handed_over = 0;
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig config;
    config.seed = seed;
    config.faults.crash_one_in = 0;
    config.storage.max_sync = Time(20);
    config.storage.hang_one_in = 2000;
    config.storage.max_hang = Time(5000);
    const SimStats stats = Cluster(config).run();
    EXPECT_TRUE(stats.violations.empty()) << "seed " << seed << ": " << stats.violations.front();
    handed_over += stats.reached.at(static_cast<std::size_t>(Situation::kStalledLeaderHandedOver));
  }
  EXPECT_GT(handed_over, 0U);
}

TEST(ClusterTest, ClientsRetryThroughLeaderChanges) {
  SimConfig config;
  config.duration = Time(60'000);
  config.network.partitions = true;
  config.network.drop = 50;
  const SimStats stats = Cluster(config).run();
  EXPECT_TRUE(stats.violations.empty()) << stats.violations.front();
  EXPECT_GT(stats.clients.retries, 0U);
  EXPECT_GT(stats.clients.acked, 100U);
}

}  // namespace
}  // namespace rme::sim
