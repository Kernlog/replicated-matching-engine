#include "node/node.hpp"

#include <gtest/gtest.h>
#include <spdlog/sinks/callback_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "codec/client_record.hpp"
#include "testing/command_stream.hpp"
#include "tests/node/cluster.hpp"
#include "tests/node/scripted_leader.hpp"

namespace rme::node {
namespace {

std::vector<std::byte> bytes(const codec::ClientRecordBytes& record) {
  return {record.begin(), record.end()};
}

// Registers a session through the leader and returns its id.
std::uint64_t register_client(LocalCluster& cluster, std::uint32_t leader, std::uint64_t nonce) {
  cluster.node(leader).submit(bytes(codec::encode_register(nonce)));
  std::uint64_t session = 0;
  EXPECT_TRUE(LocalCluster::eventually([&] {
    for (const Recorded& recorded : cluster.outcomes(leader)) {
      if (recorded.outcome.result == engine::SessionResult::kRegistered &&
          recorded.outcome.seq == nonce) {
        session = recorded.outcome.client;
        return true;
      }
    }
    return false;
  }));
  return session;
}

std::size_t applied_commands(LocalCluster& cluster, std::uint32_t id, std::uint64_t session) {
  const std::vector<Recorded> outcomes = cluster.outcomes(id);
  return static_cast<std::size_t>(std::ranges::count_if(outcomes, [&](const Recorded& recorded) {
    return recorded.outcome.client == session &&
           recorded.outcome.result == engine::SessionResult::kApplied;
  }));
}

void submit_commands(LocalCluster& cluster, std::uint32_t leader, std::uint64_t session,
                     std::uint64_t from, std::uint64_t count, testing::CommandStream& stream) {
  for (std::uint64_t seq = from; seq < from + count; ++seq) {
    cluster.node(leader).submit(bytes(codec::encode(
        engine::ClientCommand{.client = session, .seq = seq, .command = stream.next()})));
  }
}

// A node records an outcome before it publishes the index it applied, so until a status covers what
// was recorded, equal indexes may only mean that every status is equally old.
bool converged(LocalCluster& cluster, std::uint32_t size) {
  const NodeStatus first = cluster.node(1).status();
  for (std::uint32_t id = 2; id <= size; ++id) {
    const NodeStatus status = cluster.node(id).status();
    if (status.applied != first.applied || status.replica_hash != first.replica_hash) {
      return false;
    }
  }
  for (std::uint32_t id = 1; id <= size; ++id) {
    const std::vector<Recorded> recorded = cluster.outcomes(id);
    if (!recorded.empty() && recorded.back().index > first.applied) {
      return false;
    }
  }
  return first.applied != 0;
}

TEST(Node, NodesOfOneClusterDrawDifferentElectionTimeouts) {
  NodeConfig config;
  config.members = {{consensus::NodeId(1), "127.0.0.1", 0},
                    {consensus::NodeId(2), "127.0.0.1", 0},
                    {consensus::NodeId(3), "127.0.0.1", 0}};
  std::vector<std::uint32_t> first_ticks;
  for (const io::PeerAddress& member : config.members) {
    config.id = member.id;
    consensus::Raft raft(raft_config(config));
    std::uint32_t ticks = 0;
    while (raft.role() == consensus::Role::kFollower) {
      raft.tick();
      ++ticks;
    }
    first_ticks.push_back(ticks);
  }
  EXPECT_NE(first_ticks[0], first_ticks[1]);
  EXPECT_NE(first_ticks[1], first_ticks[2]);
  EXPECT_NE(first_ticks[0], first_ticks[2]);
}

TEST(Node, ThreeNodesElectReplicateAndAgreeOnTheBook) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 77);
  testing::CommandStream stream(5);
  submit_commands(cluster, leader, session, 1, 200, stream);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return applied_commands(cluster, leader, session) == 200 && converged(cluster, 3); }));
  for (std::uint32_t id = 1; id <= 3; ++id) {
    EXPECT_EQ(applied_commands(cluster, id, session), 200U) << id;
  }
}

TEST(Node, RestartedFollowerRecoversFromDiskAndCatchesUp) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint32_t follower = leader % 3 + 1;
  const std::uint64_t session = register_client(cluster, leader, 5);
  testing::CommandStream stream(9);
  submit_commands(cluster, leader, session, 1, 100, stream);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  cluster.stop(follower);
  submit_commands(cluster, leader, session, 101, 100, stream);
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return applied_commands(cluster, leader, session) == 200; }));
  cluster.start(follower);
  EXPECT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
}

// Hashing walks the whole replica on the core thread, so a node that nobody compares must not do
// it.
TEST(Node, HashesTheReplicaOnlyWhenAsked) {
  for (const bool publish_hash : {false, true}) {
    const io::TempDir dir;
    NodeConfig config;
    config.id = consensus::NodeId(1);
    config.members = {{config.id, "127.0.0.1", 0}};
    config.data_dir = dir.path();
    config.listen_host = "127.0.0.1";
    config.publish_hash = publish_hash;
    Node node(config);
    node.start();
    // A lone node elects itself; the core has gone idle many times before that first tick-driven
    // entry is applied.
    ASSERT_TRUE(LocalCluster::eventually([&] { return node.status().applied != 0; }));
    node.stop();
    EXPECT_EQ(node.status().replica_hash != 0, publish_hash);
  }
}

// A leader at its uncommitted limit must hold commands back, not drop them: a dropped seq would
// make every later command of the session out of order.
TEST(Node, LeaderAtItsUncommittedLimitHoldsCommandsInsteadOfDroppingThem) {
  NodeConfig base;
  base.raft.max_entry_bytes = codec::kClientRecordSize;
  base.raft.max_uncommitted_entries = 2;
  LocalCluster cluster(3, {}, base);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 3);
  testing::CommandStream stream(2);
  submit_commands(cluster, leader, session, 1, 500, stream);
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return applied_commands(cluster, leader, session) == 500; }));
  const std::vector<Recorded> outcomes = cluster.outcomes(leader);
  EXPECT_EQ(std::ranges::count_if(outcomes,
                                  [](const Recorded& recorded) {
                                    return recorded.outcome.result ==
                                           engine::SessionResult::kOutOfOrder;
                                  }),
            0);
}

NodeConfig compacting() {
  NodeConfig base;
  base.snapshot_every = 64;
  base.raft.max_entry_bytes = 4 * codec::kClientRecordSize;
  return base;
}

TEST(Node, CompactsTheLogAndKeepsAgreeing) {
  LocalCluster cluster(3, {}, compacting());
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 21);
  testing::CommandStream stream(4);
  submit_commands(cluster, leader, session, 1, 600, stream);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return applied_commands(cluster, leader, session) == 600 && converged(cluster, 3); }));
  for (std::uint32_t id = 1; id <= 3; ++id) {
    EXPECT_TRUE(LocalCluster::eventually([&] {
      return cluster.node(id).status().snapshot_index >= 64;
    })) << id;
  }
}

TEST(Node, CompactsByBytesWithTheEntryLimitOutOfReach) {
  NodeConfig base = compacting();
  base.snapshot_every = 1'000'000;
  base.snapshot_every_bytes = 4096;
  LocalCluster cluster(3, {}, base);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 26);
  testing::CommandStream stream(13);
  submit_commands(cluster, leader, session, 1, 600, stream);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return applied_commands(cluster, leader, session) == 600 && converged(cluster, 3); }));
  for (std::uint32_t id = 1; id <= 3; ++id) {
    EXPECT_TRUE(LocalCluster::eventually([&] {
      return cluster.node(id).status().snapshot_index != 0;
    })) << id;
  }
}

// Under steady load the next write is queued before the last one syncs, so the core always holds
// something. Here the disk never syncs a batch until later entries are already waiting behind it.
TEST(Node, CompactsWhileWritesAreAlwaysInFlight) {
  const io::TempDir dir;
  ScriptedLeader leader;
  NodeConfig config = leader.follower(dir.path());
  config.snapshot_every = 8;
  std::atomic<bool> load_over{false};
  auto node = std::make_unique<Node>(config);
  node->before_sync([&] {
    // The Ready being synced may not be published yet, so only the second one after it is certain
    // to be behind it in the queue.
    const std::uint64_t taken = node->status().commit;
    while (!load_over.load() && node->status().commit < taken + 2) {
      std::this_thread::yield();
    }
  });
  node->start();
  leader.connect(*node);
  // The load goes on until the cut shows: once it ends the disk waits for entries that never come,
  // and on a slow machine that can be before the first snapshot is durable.
  std::uint64_t sent = 0;
  EXPECT_TRUE(LocalCluster::eventually(
      [&] {
        ++sent;
        EXPECT_TRUE(LocalCluster::eventually([&] {
          leader.append(sent, sent);
          return node->status().commit == sent;
        }));
        return node->status().snapshot_index >= 32;
      },
      std::chrono::seconds(20)));
  load_over.store(true);
  EXPECT_TRUE(LocalCluster::eventually([&] { return node->status().applied == sent; }));
  node->stop();
  node.reset();
  const io::Durable durable = io::DiskStorage(dir.path()).take_recovered();
  const consensus::Snapshot snapshot = durable.snapshot.value_or(consensus::Snapshot{});
  EXPECT_EQ(snapshot.index.value() + durable.log.size(), sent);
  EXPECT_EQ(snapshot.term, ScriptedLeader::kTerm);
  const std::optional<engine::Replica> image = engine::Replica::restore(snapshot.data);
  EXPECT_EQ(image ? image->applied_index() : 0, snapshot.index.value());
}

// With one entry in flight the leader stops sending as soon as the follower is gone, so everything
// after that is unsent and holds the cut back, but only until the log is twice the interval.
TEST(Node, DownFollowerHoldsTheCutBackOneIntervalAtMost) {
  constexpr std::uint64_t kEvery = 64;
  NodeConfig base = compacting();
  base.snapshot_every = kEvery;
  base.raft.max_entry_bytes = codec::kClientRecordSize;
  base.raft.max_entries_per_append = 1;
  base.raft.max_inflight = 1;
  LocalCluster cluster(3, {}, base);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 25);
  cluster.stop(leader % 3 + 1);
  testing::CommandStream stream(12);
  submit_commands(cluster, leader, session, 1, 90, stream);
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return cluster.node(leader).status().applied >= 90; }));
  EXPECT_EQ(cluster.node(leader).status().snapshot_index, 0U);
  submit_commands(cluster, leader, session, 91, 900, stream);
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return cluster.node(leader).status().applied >= 990; }));
  // A cut also waits for the snapshot of the last one to be on disk.
  EXPECT_TRUE(LocalCluster::eventually([&] {
    const NodeStatus status = cluster.node(leader).status();
    return status.applied < status.snapshot_index + 2 * kEvery;
  }));
}

using std::chrono::milliseconds;

TEST(StallWatch, TellsOfADiskThatFinishesNothingAndOnceWhenItIsBack) {
  const StallWatch::Time start{};
  StallWatch watch;
  std::vector<std::pair<std::int64_t, StallWatch::News>> told;
  for (milliseconds at{0}; at < milliseconds(12'000); at += milliseconds(10)) {
    const bool back = at >= milliseconds(7000);
    const StallWatch::News news = watch.check(start + at, back ? 2 : 1, !back);
    if (news != StallWatch::News::kNone) {
      told.emplace_back(at.count(), news);
    }
  }
  EXPECT_EQ(told, (std::vector<std::pair<std::int64_t, StallWatch::News>>{
                      {1000, StallWatch::News::kStalled},
                      {6000, StallWatch::News::kStalled},
                      {7000, StallWatch::News::kBack}}));
}

TEST(StallWatch, IsQuietAboutASlowDiskAndAnIdleNode) {
  const StallWatch::Time start{};
  StallWatch slow;
  StallWatch idle;
  for (milliseconds at{0}; at < milliseconds(20'000); at += milliseconds(10)) {
    const auto finished = static_cast<std::uint64_t>(at / milliseconds(900));
    EXPECT_EQ(slow.check(start + at, finished, true), StallWatch::News::kNone) << at.count();
    // A write that takes half a second, after a long time without one.
    const bool writes = at >= milliseconds(10'000) && at < milliseconds(10'500);
    EXPECT_EQ(idle.check(start + at, 7, writes), StallWatch::News::kNone) << at.count();
  }
}

TEST(StallWatch, IsQuietAboutTheFirstWriteOfANode) {
  StallWatch watch;
  const StallWatch::Time up = StallWatch::Time{} + std::chrono::hours(1);
  EXPECT_EQ(watch.check(up, 0, true), StallWatch::News::kNone);
  EXPECT_EQ(watch.check(up + milliseconds(990), 0, true), StallWatch::News::kNone);
  EXPECT_EQ(watch.check(up + milliseconds(1000), 0, true), StallWatch::News::kStalled);
}

// What the nodes log while it is there.
class Logged {
 public:
  Logged() : before_(spdlog::default_logger()) {
    spdlog::set_default_logger(std::make_shared<spdlog::logger>(
        "test", std::make_shared<spdlog::sinks::callback_sink_mt>(
                    [this](const spdlog::details::log_msg& message) {
                      const std::scoped_lock lock(mutex_);
                      lines_.emplace_back(message.payload.data(), message.payload.size());
                    })));
  }
  Logged(const Logged&) = delete;
  Logged& operator=(const Logged&) = delete;
  Logged(Logged&&) = delete;
  Logged& operator=(Logged&&) = delete;
  ~Logged() { spdlog::set_default_logger(before_); }

  [[nodiscard]] std::ptrdiff_t count(const std::string& text) {
    const std::scoped_lock lock(mutex_);
    return std::ranges::count_if(
        lines_, [&](const std::string& line) { return line.find(text) != std::string::npos; });
  }

 private:
  std::shared_ptr<spdlog::logger> before_;
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

TEST(Node, SaysThatItsDiskHangsWhetherItLeadsOrFollows) {
  Logged logged;
  std::array<std::atomic<bool>, 3> held{};
  LocalCluster cluster(3, [&](std::uint32_t id, Node& node, gateway::Gateway&) {
    node.before_sync([&disk = held.at(id - 1)] { disk.wait(true); });
  });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t session = register_client(cluster, leader, 31);
  testing::CommandStream stream(31);
  std::uint64_t seq = 0;
  for (const std::uint32_t id : {leader, leader % 3 + 1}) {
    const std::string name = "node " + std::to_string(id) + ": its disk ";
    auto& disk = held.at(id - 1);
    const std::ptrdiff_t hung = logged.count(name + "hangs");
    disk.store(true);
    submit_commands(cluster, leader, session, ++seq, 1, stream);
    EXPECT_TRUE(LocalCluster::eventually([&] { return logged.count(name + "hangs") > hung; }));
    const std::ptrdiff_t back = logged.count(name + "is back");
    disk.store(false);
    disk.notify_all();
    EXPECT_TRUE(LocalCluster::eventually([&] { return logged.count(name + "is back") > back; }));
  }
}

// While its disk hangs, a node restores a snapshot, applies what follows and cuts its log behind
// that. What it stored must open to the same state.
TEST(Node, StoresACutItMadeAheadOfItsDisk) {
  constexpr std::uint64_t kInstalled = 100;
  constexpr std::uint64_t kCut = kInstalled + 8;
  const io::TempDir dir;
  ScriptedLeader leader;
  std::atomic<bool> disk_runs{false};
  NodeConfig config = leader.follower(dir.path());
  config.snapshot_every = kCut - kInstalled;
  auto node = std::make_unique<Node>(config);
  node->before_sync([&disk_runs] { disk_runs.wait(false); });
  node->start();
  leader.connect(*node);
  engine::Replica replica;
  std::vector<engine::Outcome> outcomes;
  replica.apply(kInstalled, {}, outcomes);
  EXPECT_TRUE(LocalCluster::eventually([&] {
    leader.send(
        ScriptedLeader::kLeader,
        consensus::InstallSnapshot{consensus::Snapshot{consensus::Index(kInstalled),
                                                       ScriptedLeader::kTerm, replica.snapshot()},
                                   ScriptedLeader::kRun});
    return node->status().applied == kInstalled;
  }));
  for (std::uint64_t index = kInstalled + 1; index <= kCut; ++index) {
    EXPECT_TRUE(LocalCluster::eventually([&] {
      leader.append(index, index);
      return node->status().applied == index;
    }));
  }
  EXPECT_TRUE(LocalCluster::eventually([&] { return node->status().snapshot_index == kCut; }));
  disk_runs.store(true);
  disk_runs.notify_all();
  node->stop();
  node.reset();
  const io::Durable durable = io::DiskStorage(dir.path()).take_recovered();
  const consensus::Snapshot snapshot = durable.snapshot.value_or(consensus::Snapshot{});
  EXPECT_EQ(snapshot.index.value(), kCut);
  EXPECT_TRUE(durable.log.empty());
  const std::optional<engine::Replica> image = engine::Replica::restore(snapshot.data);
  EXPECT_EQ(image ? image->applied_index() : 0, kCut);
}

// A follower that misses more than a snapshot interval restarts from its own snapshot and WAL,
// then takes the leader's snapshot for the entries the leader no longer holds.
TEST(Node, FollowerBehindTheLeadersSnapshotCatchesUp) {
  LocalCluster cluster(3, {}, compacting());
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint32_t follower = leader % 3 + 1;
  const std::uint64_t session = register_client(cluster, leader, 22);
  testing::CommandStream stream(6);
  submit_commands(cluster, leader, session, 1, 300, stream);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  const std::uint64_t stopped_at = cluster.node(follower).status().applied;
  cluster.stop(follower);
  submit_commands(cluster, leader, session, 301, 600, stream);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return cluster.node(leader).status().snapshot_index > stopped_at + 64; }));
  cluster.start(follower);
  EXPECT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
}

// A follower that lost its disk comes back with only the operator's marker: it rejoins without
// voting, catches up, and drops the marker once a leader of the current term confirms its log.
TEST(Node, WipedFollowerRecoversAndClearsItsMarker) {
  LocalCluster cluster(3, {}, compacting());
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint32_t follower = leader % 3 + 1;
  const std::uint64_t session = register_client(cluster, leader, 24);
  testing::CommandStream stream(10);
  submit_commands(cluster, leader, session, 1, 300, stream);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  cluster.wipe(follower);
  submit_commands(cluster, leader, session, 301, 100, stream);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  EXPECT_TRUE(LocalCluster::eventually([&] {
    return !cluster.node(follower).status().recovering &&
           !std::filesystem::exists(cluster.data_dir(follower) / "LOST_STATE");
  }));
}

// Recovery ends in memory before the entries and the vote that ended it are on disk. A crash in
// between must come back as a node that still knows it lost state. The write before those is let
// through, so waiting for anything but the last one drops the marker too early.
TEST(Node, LostStateMarkerOutlivesTheWritesRecoveryDependsOn) {
  const io::TempDir dir;
  const std::filesystem::path marker = dir.path() / "LOST_STATE";
  std::ofstream(marker).flush();
  ScriptedLeader leader;
  std::atomic<bool> disk_runs{false};
  std::atomic<int> syncs{0};
  auto node = std::make_unique<Node>(leader.follower(dir.path()));
  node->before_sync([&] {
    if (syncs.fetch_add(1) > 0) {
      disk_runs.wait(false);
    }
  });
  node->start();
  leader.connect(*node);
  EXPECT_TRUE(LocalCluster::eventually([&] {
    for (const consensus::NodeId peer : {ScriptedLeader::kLeader, ScriptedLeader::kPeer}) {
      leader.send(peer, consensus::VoteResponse{
                            .granted = false, .pre_vote = true, .to = ScriptedLeader::kRun});
    }
    return node->status().term == ScriptedLeader::kTerm.value() && syncs.load() == 1;
  }));
  for (const std::uint64_t index : {1U, 2U}) {
    EXPECT_TRUE(LocalCluster::eventually([&] {
      leader.append(index, index);
      return node->status().commit == index;
    }));
    EXPECT_TRUE(std::filesystem::exists(marker)) << "only the term is durable, commit " << index;
    EXPECT_TRUE(node->status().recovering);
    // Once the second sync has begun, the core can see the first one done.
    EXPECT_TRUE(LocalCluster::eventually([&] { return syncs.load() == 2; }));
  }
  disk_runs.store(true);
  disk_runs.notify_all();
  EXPECT_TRUE(LocalCluster::eventually(
      [&] { return !std::filesystem::exists(marker) && !node->status().recovering; }));
  node->stop();
  node.reset();
  const io::Durable durable = io::DiskStorage(dir.path()).take_recovered();
  EXPECT_EQ(durable.state.term, ScriptedLeader::kTerm);
  EXPECT_EQ(durable.state.vote, ScriptedLeader::kLeader);
  EXPECT_EQ(durable.log.size(), 2U);
}

// Resending a command asks for its whole result again, and one entry has room for a thousand
// resends of a result that can hold a fill for every order of the book.
TEST(Node, HoldsOneResultAtATimeHoweverManyAnEntryAsksFor) {
  constexpr std::uint64_t kOrders = 500;
  constexpr std::uint64_t kResends = 1000;
  const io::TempDir dir;
  const consensus::Term term(1);
  std::vector<consensus::Entry> log;
  const auto append = [&](const std::vector<codec::ClientRecordBytes>& records) {
    std::vector<std::byte> data;
    for (const codec::ClientRecordBytes& record : records) {
      data.insert(data.end(), record.begin(), record.end());
    }
    log.push_back({term, consensus::Index(log.size() + 1), consensus::EntryType::kCommand, data});
  };
  append({codec::encode_register(1)});
  engine::Replica replica;
  std::vector<engine::Outcome> opened;
  replica.apply(1, log.front().data, opened);
  const std::uint64_t session = opened.front().client;
  std::vector<codec::ClientRecordBytes> records;
  for (std::uint64_t seq = 1; seq <= kOrders; ++seq) {
    records.push_back(codec::encode(engine::ClientCommand{
        .client = session,
        .seq = seq,
        .command = engine::LimitOrder{OrderId(seq), Side::kSell, Price(100), Qty(1)}}));
  }
  append(records);
  const codec::ClientRecordBytes sweep = codec::encode(engine::ClientCommand{
      .client = session,
      .seq = kOrders + 1,
      .command = engine::MarketOrder{OrderId(kOrders + 1), Side::kBuy, Qty(kOrders)}});
  append({sweep});
  append(std::vector<codec::ClientRecordBytes>(kResends, sweep));
  {
    io::DiskStorage storage(dir.path());
    storage.save({.term = term, .vote = std::nullopt});
    storage.append(log);
    storage.sync();
  }
  NodeConfig config;
  config.id = consensus::NodeId(1);
  config.members = {{config.id, "127.0.0.1", 0}};
  config.data_dir = dir.path();
  std::size_t resends = 0;
  std::set<const engine::Event*> held;
  Node node(config, [&](std::uint64_t index, const engine::LentOutcome& outcome) {
    if (index == log.size()) {
      EXPECT_EQ(outcome.result, engine::SessionResult::kDuplicate);
      EXPECT_EQ(outcome.events.size(), kOrders + 1);
      held.insert(outcome.events.data());
      ++resends;
    }
  });
  node.start();
  EXPECT_TRUE(LocalCluster::eventually([&] { return node.status().applied > log.size(); }));
  node.stop();
  EXPECT_EQ(resends, kResends);
  EXPECT_EQ(held.size(), 1U);
}

// Feed seqs come from the replica, which snapshots carry, so a follower that restarts from its own
// snapshot and then installs the leader's numbers every entry exactly as the leader did.
TEST(Node, FeedSeqsSurviveSnapshotsAndRestarts) {
  std::mutex mutex;
  std::array<std::map<std::uint64_t, std::uint64_t>, 3> seqs;
  LocalCluster cluster(
      3,
      [&](std::uint32_t id, Node& node, gateway::Gateway&) {
        node.on_entry([&, id](const consensus::Entry& entry, std::uint64_t first_seq) {
          const std::scoped_lock lock(mutex);
          seqs.at(id - 1)[entry.index.value()] = first_seq;
        });
      },
      compacting());
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint32_t follower = leader % 3 + 1;
  const std::uint64_t session = register_client(cluster, leader, 23);
  testing::CommandStream stream(8);
  submit_commands(cluster, leader, session, 1, 200, stream);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  cluster.stop(follower);
  submit_commands(cluster, leader, session, 201, 400, stream);
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return applied_commands(cluster, leader, session) == 600; }));
  cluster.start(follower);
  ASSERT_TRUE(LocalCluster::eventually([&] { return converged(cluster, 3); }));
  // The follower is now past the leader's snapshot, so what it applies next is numbered from the
  // replica state that snapshot carried.
  const std::uint64_t rejoined_at = cluster.node(follower).status().applied;
  submit_commands(cluster, leader, session, 601, 100, stream);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return applied_commands(cluster, leader, session) == 700 && converged(cluster, 3); }));
  const std::scoped_lock lock(mutex);
  std::size_t after_rejoin = 0;
  for (const auto& [index, first_seq] : seqs.at(follower - 1)) {
    const auto found = seqs.at(leader - 1).find(index);
    ASSERT_NE(found, seqs.at(leader - 1).end()) << "index " << index;
    EXPECT_EQ(first_seq, found->second) << "index " << index;
    after_rejoin += index > rejoined_at ? 1U : 0U;
  }
  EXPECT_GE(after_rejoin, 20U);
}

}  // namespace
}  // namespace rme::node
