#include "gateway/client.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <thread>
#include <vector>

#include "testing/command_stream.hpp"
#include "tests/node/cluster.hpp"

namespace rme::gateway {
namespace {

using node::LocalCluster;

ClientOptions options(LocalCluster& cluster, std::uint64_t nonce) {
  ClientOptions out;
  for (std::uint32_t id = 1; id <= 3; ++id) {
    out.members.push_back({"127.0.0.1", cluster.client_port(id)});
  }
  out.nonce = nonce;
  return out;
}

TEST(Client, FollowsRedirectsAndSurvivesLeaderLossWithEachSeqAppliedOnce) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t first_leader = cluster.leader().value_or(1);
  ClientOptions opts = options(cluster, 11);
  opts.first = first_leader - 1;
  Client client(opts);
  client.open();
  testing::CommandStream stream(21);
  for (int i = 0; i < 100; ++i) {
    client.submit(stream.next());
  }
  cluster.stop(first_leader);
  for (int i = 0; i < 100; ++i) {
    client.submit(stream.next());
  }
  const std::uint32_t survivor = first_leader % 3 + 1;
  std::map<std::uint64_t, int> applied;
  const auto count_applied = [&] {
    applied.clear();
    for (const node::Recorded& recorded : cluster.outcomes(survivor)) {
      if (recorded.outcome.client == client.session() &&
          recorded.outcome.result == engine::SessionResult::kApplied) {
        ++applied[recorded.outcome.seq];
      }
    }
    return applied.size() == 200;
  };
  EXPECT_TRUE(LocalCluster::eventually(count_applied));
  EXPECT_GT(client.stats().reconnects, 1U);
  for (const auto& [seq, count] : applied) {
    EXPECT_EQ(count, 1) << seq;
  }
}

// The leader's disk hangs with a command in flight. The others have it on disk, so they take over
// and answer, though the old leader is as alive as before and its disk never comes back meanwhile.
TEST(Client, IsServedWhileTheLeadersDiskHangs) {
  std::array<std::atomic<bool>, 3> held{};
  LocalCluster cluster(3, [&](std::uint32_t id, node::Node& node, Gateway&) {
    node.before_sync([&disk = held.at(id - 1)] { disk.wait(true); });
  });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t stalled = cluster.leader().value_or(1);
  ClientOptions opts = options(cluster, 13);
  opts.first = stalled - 1;
  opts.give_up_after = std::chrono::seconds(120);
  Client client(opts);
  client.open();
  client.submit(engine::Cancel{OrderId(1)});
  ASSERT_EQ(client.target(), stalled - 1);
  auto& disk = held.at(stalled - 1);
  disk.store(true);
  std::atomic<int> answered{0};
  std::jthread submits([&] {
    for (int i = 0; i < 50; ++i) {
      client.submit(engine::Cancel{OrderId(1)});
      ++answered;
    }
  });
  EXPECT_TRUE(
      LocalCluster::eventually([&] { return answered.load() == 50; }, std::chrono::seconds(60)));
  EXPECT_NE(cluster.node(stalled).status().role, consensus::Role::kLeader);
  disk.store(false);
  disk.notify_all();
  submits.join();
  EXPECT_NE(client.target(), stalled - 1);
  for (std::uint32_t id = 1; id <= 3; ++id) {
    std::map<std::uint64_t, int> applied;
    EXPECT_TRUE(LocalCluster::eventually([&] {
      applied.clear();
      for (const node::Recorded& recorded : cluster.outcomes(id)) {
        if (recorded.outcome.client == client.session() &&
            recorded.outcome.result == engine::SessionResult::kApplied) {
          ++applied[recorded.outcome.seq];
        }
      }
      return applied.size() == 51;
    })) << "node "
        << id;
    for (const auto& [seq, count] : applied) {
      EXPECT_EQ(count, 1) << "node " << id << " seq " << seq;
    }
  }
}

TEST(Client, StartsAtAFollowerAndIsRedirected) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] {
    const auto leader = cluster.leader();
    return leader && cluster.node(leader.value_or(1) % 3 + 1).status().leader == leader.value_or(0);
  }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  ClientOptions opts = options(cluster, 12);
  opts.first = leader % 3;
  Client client(opts);
  client.open();
  EXPECT_NE(client.session(), 0U);
  EXPECT_EQ(client.stats().redirects, 1U);
  EXPECT_EQ(client.submit(engine::Cancel{OrderId(1)}).result, engine::SessionResult::kApplied);
}

}  // namespace
}  // namespace rme::gateway
