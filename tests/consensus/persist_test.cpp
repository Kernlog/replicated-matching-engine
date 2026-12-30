#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/raft.hpp"
#include "tests/consensus/cluster.hpp"
#include "tests/consensus/process_ready.hpp"

namespace rme::consensus {
namespace {

std::string label(const Message& message) {
  if (std::holds_alternative<VoteResponse>(message.body)) {
    return "send vote";
  }
  if (std::holds_alternative<AppendRequest>(message.body)) {
    return "send append";
  }
  return "send";
}

struct Recorder {
  std::vector<std::string> events;
  std::vector<Message> sent;

  void save(const HardState& /*state*/) { events.emplace_back("save"); }
  void append(std::span<const Entry> /*entries*/) { events.emplace_back("append"); }
  void save_snapshot(const Snapshot& /*snapshot*/) { events.emplace_back("snapshot"); }
  void sync() { events.emplace_back("sync"); }
  void send(Message&& message) {
    events.emplace_back(label(message));
    sent.push_back(std::move(message));
  }
  void apply(const Entry& /*entry*/) { events.emplace_back("apply"); }
  void restore(const Snapshot& /*snapshot*/) { events.emplace_back("restore"); }
};

TEST(PersistTest, VoteIsSyncedBeforeTheGrantIsSent) {
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}});
  raft.step({NodeId(2), NodeId(1), Term(1), VoteRequest{}});
  Recorder recorder;
  process_ready(raft, recorder, recorder, recorder);
  EXPECT_EQ(recorder.events, (std::vector<std::string>{"save", "sync", "send vote"}));
}

TEST(PersistTest, NothingIsSyncedWithoutDurableChanges) {
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}},
            HardState{Term(2), std::nullopt});
  raft.step({NodeId(2), NodeId(1), Term(1), AppendRequest{}});
  Recorder recorder;
  process_ready(raft, recorder, recorder, recorder);
  EXPECT_EQ(recorder.events, (std::vector<std::string>{"send"}));
}

TEST(PersistTest, VoteSurvivesRestart) {
  Cluster cluster(3);
  cluster.isolate(3);
  cluster.campaign(1);
  ASSERT_EQ(cluster.leader_id(), 1U);
  const Term term = cluster.node(1).term();
  EXPECT_EQ(cluster.storage(2).state(), (HardState{term, NodeId(1)}));

  cluster.restart(2);
  EXPECT_EQ(cluster.node(2).term(), term);
  cluster.node(2).step({NodeId(3), NodeId(2), term, VoteRequest{}});
  const Ready ready = cluster.node(2).ready();
  ASSERT_EQ(ready.messages.size(), 1U);
  EXPECT_FALSE(std::get<VoteResponse>(ready.messages[0].body).granted);
}

TEST(PersistTest, RestartedClusterElectsInAHigherTerm) {
  Cluster cluster(3);
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  const Term term = cluster.node(cluster.leader_id()).term();
  for (std::uint32_t id = 1; id <= 3; ++id) {
    cluster.restart(id);
  }
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  EXPECT_GT(cluster.node(cluster.leader_id()).term(), term);
}

Raft leader_of_three() {
  Raft raft(
      RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  EXPECT_EQ(raft.role(), Role::kLeader);
  Recorder ignore;
  process_ready(raft, ignore, ignore, ignore);
  const Index noop = raft.log().last_index();
  for (const std::uint32_t follower : {2U, 3U}) {
    raft.step({NodeId(follower), NodeId(1), raft.term(),
               AppendResponse{true, noop, Index(0), Term(0), false}});
  }
  EXPECT_EQ(raft.commit(), noop);
  process_ready(raft, ignore, ignore, ignore);
  return raft;
}

TEST(SelfAckTest, LeaderSendsAppendsBeforeItsOwnSync) {
  Raft raft = leader_of_three();
  const std::array command{std::byte{1}};
  ASSERT_TRUE(raft.propose(command));
  Recorder recorder;
  process_ready(raft, recorder, recorder, recorder);
  EXPECT_EQ(recorder.events,
            (std::vector<std::string>{"send append", "send append", "append", "sync"}));
}

TEST(SelfAckTest, LeaderCountsItselfOnlyAfterPersist) {
  Raft raft = leader_of_three();
  const Index committed = raft.commit();
  const std::array command{std::byte{1}};
  ASSERT_TRUE(raft.propose(command));
  const Ready ready = raft.ready();
  const Index index = ready.entries.back().index;
  raft.step(
      {NodeId(2), NodeId(1), raft.term(), AppendResponse{true, index, Index(0), Term(0), false}});
  EXPECT_EQ(raft.commit(), committed);
  raft.persisted(index);
  EXPECT_EQ(raft.commit(), index);
}

// Storage that reports only what the test says is durable.
struct ManualStorage {
  std::vector<Write> writes;
  std::uint64_t durable = 0;
  void submit(Write write) { writes.push_back(std::move(write)); }
  [[nodiscard]] std::uint64_t synced() const { return durable; }
};

TEST(ReadyQueueTest, RepliesWaitForTheirOwnWriteAndEveryEarlierOne) {
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const std::vector<Entry> one = {Entry{Term(1), Index(1), EntryType::kCommand, {}}};
  raft.step({NodeId(2), NodeId(1), Term(1),
             AppendRequest{Index(0), Term(0), one, Index(0), Incarnation(0)}});
  queue.take(raft, storage, recorder);
  // Acknowledges entry 1 again and writes nothing itself.
  raft.step({NodeId(2), NodeId(1), Term(1),
             AppendRequest{Index(1), Term(1), {}, Index(1), Incarnation(0)}});
  queue.take(raft, storage, recorder);
  EXPECT_EQ(storage.writes.size(), 1U);
  EXPECT_FALSE(queue.release(raft, storage, recorder, recorder));
  EXPECT_TRUE(recorder.events.empty());
  storage.durable = 1;
  EXPECT_TRUE(queue.release(raft, storage, recorder, recorder));
  EXPECT_EQ(recorder.events, (std::vector<std::string>{"send", "send", "apply"}));
}

std::uint64_t log_bytes(const Raft& raft) {
  std::uint64_t bytes = 0;
  for (Index at = raft.log().snapshot_index() + Index(1); at <= raft.log().last_index();
       at += Index(1)) {
    bytes += sizeof(Entry) + raft.log().at(at).data.size();
  }
  return bytes;
}

constexpr std::size_t kLarge = 1000;
constexpr std::uint64_t kLargeEntry = sizeof(Entry) + kLarge;

TEST(ReadyQueueTest, FollowerCutsByBytesLongBeforeTheEntryLimit) {
  constexpr SnapshotEvery kEvery{.entries = 100'000, .bytes = 10 * kLargeEntry};
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  int cuts = 0;
  for (std::uint64_t i = 1; i <= 100; ++i) {
    const std::vector<Entry> one = {
        Entry{Term(1), Index(i), EntryType::kCommand, std::vector<std::byte>(kLarge)}};
    raft.step({NodeId(2), NodeId(1), Term(1),
               AppendRequest{Index(i - 1), Term(i == 1 ? 0 : 1), one, Index(i), Incarnation(0)}});
    queue.take(raft, storage, recorder);
    storage.durable = storage.writes.back().seq;
    queue.release(raft, storage, recorder, recorder);
    cuts += queue.compact(raft, storage, Index(i), kEvery, [] { return std::vector<std::byte>{}; })
                ? 1
                : 0;
    ASSERT_LT(log_bytes(raft), kEvery.bytes) << i;
  }
  EXPECT_EQ(cuts, 10);
}

TEST(ReadyQueueTest, AnInstalledSnapshotStartsTheByteCountOver) {
  constexpr SnapshotEvery kEvery{.entries = 100'000, .bytes = 10 * kLargeEntry};
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const auto run = [&](Index applied) {
    queue.take(raft, storage, recorder);
    storage.durable = storage.writes.back().seq;
    queue.release(raft, storage, recorder, recorder);
    return queue.compact(raft, storage, applied, kEvery, [] { return std::vector<std::byte>{}; });
  };
  const auto append = [&](std::uint64_t i) {
    const std::vector<Entry> one = {
        Entry{Term(1), Index(i), EntryType::kCommand, std::vector<std::byte>(kLarge)}};
    raft.step({NodeId(2), NodeId(1), Term(1),
               AppendRequest{Index(i - 1), Term(i == 1 ? 0 : 1), one, Index(i), Incarnation(0)}});
    return run(Index(i));
  };
  for (std::uint64_t i = 1; i <= 9; ++i) {
    EXPECT_FALSE(append(i)) << i;
  }
  raft.step({NodeId(2), NodeId(1), Term(1),
             InstallSnapshot{Snapshot{Index(50), Term(1), {}}, Incarnation(0)}});
  EXPECT_FALSE(run(Index(50)));
  for (std::uint64_t i = 51; i <= 59; ++i) {
    EXPECT_FALSE(append(i)) << i;
  }
  EXPECT_TRUE(append(60));
}

TEST(ReadyQueueTest, BothLimitsCanBeTurnedOff) {
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const std::vector<Entry> one = {Entry{Term(1), Index(1), EntryType::kCommand, {}}};
  raft.step({NodeId(2), NodeId(1), Term(1),
             AppendRequest{Index(0), Term(0), one, Index(1), Incarnation(0)}});
  queue.take(raft, storage, recorder);
  storage.durable = 1;
  queue.release(raft, storage, recorder, recorder);
  const auto image = [] { return std::vector<std::byte>{}; };
  EXPECT_FALSE(queue.compact(raft, storage, Index(1), {.entries = 0, .bytes = 1}, image));
  EXPECT_FALSE(queue.compact(raft, storage, Index(1), {.entries = 2, .bytes = 0}, image));
  EXPECT_TRUE(queue.compact(raft, storage, Index(1), {.entries = 2, .bytes = 1}, image));
}

// Node 3 takes one entry and falls silent, so what follows is still to be sent to it.
TEST(ReadyQueueTest, UnsentFollowerHoldsAByteCutBackOneIntervalAtMost) {
  constexpr SnapshotEvery kEvery{.entries = 100'000, .bytes = 10 * kLargeEntry};
  Raft raft(RaftConfig{.id = NodeId(1),
                       .members = {NodeId(1), NodeId(2), NodeId(3)},
                       .max_entries_per_append = 1,
                       .max_inflight = 1,
                       .pre_vote = false});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const auto run = [&](std::initializer_list<std::uint32_t> followers) {
    queue.take(raft, storage, recorder);
    storage.durable = storage.writes.back().seq;
    queue.release(raft, storage, recorder, recorder);
    for (const std::uint32_t follower : followers) {
      raft.step({NodeId(follower), NodeId(1), raft.term(),
                 AppendResponse{true, raft.log().last_index(), Index(0), Term(0), false}});
    }
    queue.take(raft, storage, recorder);
    queue.release(raft, storage, recorder, recorder);
  };
  run({2, 3});
  std::uint64_t applied = sizeof(Entry);
  const std::vector<std::byte> payload(kLarge);
  for (bool cut = false; !cut;) {
    ASSERT_TRUE(raft.propose(payload));
    run({2});
    applied += kLargeEntry;
    cut = queue.compact(raft, storage, raft.applied(), kEvery,
                        [] { return std::vector<std::byte>{}; });
    ASSERT_EQ(cut, applied >= 2 * kEvery.bytes) << applied;
  }
}

// The write of entries another leader replaced meanwhile completes after this node leads again.
TEST(ReadyQueueTest, ReplacedEntriesDoNotCountTowardTheLeadersOwnMatch) {
  Raft raft = leader_of_three();
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const std::array command{std::byte{1}};
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(raft.propose(command));
    queue.take(raft, storage, recorder);
  }
  const Index before = raft.commit();
  const std::uint64_t replaced = storage.writes.size();
  const Term next = raft.term() + Term(1);
  const std::vector<Entry> other = {Entry{next, before + Index(1), EntryType::kNoop, {}}};
  raft.step({NodeId(2), NodeId(1), next,
             AppendRequest{before, raft.log().at(before).term, other, before, Incarnation(0)}});
  queue.take(raft, storage, recorder);
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  ASSERT_EQ(raft.role(), Role::kLeader);
  ASSERT_TRUE(raft.propose(command));
  queue.take(raft, storage, recorder);
  raft.step({NodeId(2), NodeId(1), raft.term(),
             AppendResponse{true, before + Index(2), Index(0), Term(0)}});
  storage.durable = replaced;
  queue.release(raft, storage, recorder, recorder);
  EXPECT_EQ(raft.commit(), before);
  storage.durable = storage.writes.size();
  queue.release(raft, storage, recorder, recorder);
  EXPECT_EQ(raft.commit(), before + Index(2));
}

// Entries 3 and 4 were synced, then a snapshot replaced them, so the disk holds nothing past 2.
TEST(ReadyQueueTest, EntriesDroppedByASnapshotDoNotCountTowardTheLeadersOwnMatch) {
  std::vector<Entry> synced;
  for (std::uint64_t i = 1; i <= 4; ++i) {
    synced.push_back(Entry{Term(1), Index(i), EntryType::kCommand, {}});
  }
  Raft raft(
      RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false},
      HardState{Term(1), std::nullopt}, synced);
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  const auto sync = [&] {
    storage.durable = storage.writes.size();
    queue.release(raft, storage, recorder, recorder);
  };
  raft.step({NodeId(2), NodeId(1), Term(2),
             InstallSnapshot{Snapshot{Index(2), Term(2), {}}, Incarnation(0)}});
  queue.take(raft, storage, recorder);
  sync();
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  queue.take(raft, storage, recorder);
  sync();
  raft.step({NodeId(3), NodeId(1), raft.term(), VoteResponse{true, false}});
  ASSERT_EQ(raft.role(), Role::kLeader);
  queue.take(raft, storage, recorder);
  raft.step({NodeId(3), NodeId(1), raft.term(), AppendResponse{true, Index(3), Index(0), Term(0)}});
  EXPECT_EQ(raft.commit(), Index(2));
  sync();
  EXPECT_EQ(raft.commit(), Index(3));
}

// Node 3 was away and has nothing. It returns once the leader has cut its log, when the leader's
// disk hangs with a command still to write. Node 2 has everything.
struct ReturningFollower {
  Raft leader{config(1)};
  Raft follower{config(3)};
  ManualStorage storage{};
  Recorder recorder{};
  Recorder follower_disk{};
  ReadyQueue queue{};
  bool back = false;
  int copies = 0;

  ReturningFollower() {
    while (leader.role() != Role::kCandidate) {
      leader.tick();
    }
    leader.step({NodeId(2), NodeId(1), leader.term(), VoteResponse{true, false}});
    for (int i = 0; i < 3; ++i) {
      run();
      storage.durable = storage.writes.size();
    }
    EXPECT_EQ(leader.applied(), leader.log().last_index());
    EXPECT_TRUE(queue.compact(leader, storage, leader.applied(), {.entries = 1, .bytes = 1},
                              [] { return std::vector<std::byte>{}; }));
    EXPECT_TRUE(leader.propose(std::array{std::byte{1}}));
    back = true;
  }

  static RaftConfig config(std::uint32_t id) {
    return {.id = NodeId(id), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false};
  }

  void run() {
    while (leader.has_ready()) {
      queue.take(leader, storage, recorder);
    }
    queue.release(leader, storage, recorder, recorder);
    for (const Message& message : std::exchange(recorder.sent, {})) {
      copies += std::holds_alternative<InstallSnapshot>(message.body) ? 1 : 0;
      if (back && message.to == follower.id()) {
        follower.step(message);
      }
    }
    process_ready(follower, follower_disk, follower_disk, follower_disk);
    for (const Message& message : std::exchange(follower_disk.sent, {})) {
      leader.step(message);
    }
    leader.step({NodeId(2), NodeId(1), leader.term(),
                 AppendResponse{true, leader.log().last_index(), Index(0), Term(0)}});
  }
};

// For 30 seconds of 10 ms ticks.
TEST(ReadyQueueTest, AFollowerGetsOneSnapshotWhileTheLeadersDiskHangs) {
  ReturningFollower nodes;
  const Index cut = nodes.leader.log().snapshot_index();
  const std::uint64_t durable = nodes.storage.durable;
  for (int tick = 0; tick < 3000; ++tick) {
    nodes.leader.tick();
    nodes.run();
  }
  EXPECT_EQ(nodes.leader.role(), Role::kLeader);
  EXPECT_LT(durable, nodes.storage.writes.size());
  EXPECT_EQ(nodes.storage.durable, durable);
  EXPECT_EQ(nodes.follower.log().snapshot_index(), cut);
  EXPECT_EQ(nodes.follower.log().last_index(), nodes.leader.log().last_index());
  EXPECT_EQ(nodes.copies, 1);
  // Nor does a copy leave once the disk is back, so none was kept.
  nodes.storage.durable = nodes.storage.writes.size();
  nodes.run();
  EXPECT_EQ(nodes.copies, 1);
}

// What lets a leader send its snapshot before the disk has it: one it was sent itself is durable
// before anybody can vote for it.
TEST(ReadyQueueTest, AnInstalledSnapshotIsDurableBeforeTheNodeAsksForVotes) {
  for (const bool pre_vote : {true, false}) {
    Raft raft(RaftConfig{
        .id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = pre_vote});
    ManualStorage storage;
    Recorder recorder;
    ReadyQueue queue;
    raft.step({NodeId(2), NodeId(1), Term(1),
               InstallSnapshot{Snapshot{Index(50), Term(1), {}}, Incarnation(0)}});
    const auto run = [&] {
      while (raft.has_ready()) {
        queue.take(raft, storage, recorder);
      }
      queue.release(raft, storage, recorder, recorder);
    };
    run();
    const std::uint64_t installed = storage.writes.size();
    while (raft.role() == Role::kFollower) {
      raft.tick();
    }
    run();
    EXPECT_TRUE(recorder.sent.empty()) << "PreVote " << pre_vote;
    storage.durable = installed;
    run();
    // A real request also waits for the term and the vote it is made in.
    EXPECT_EQ(recorder.sent.empty(), !pre_vote);
    storage.durable = storage.writes.size();
    run();
    EXPECT_EQ(std::ranges::count_if(recorder.sent,
                                    [&](const Message& message) {
                                      const auto* request = std::get_if<VoteRequest>(&message.body);
                                      return request != nullptr && request->pre_vote == pre_vote;
                                    }),
              2);
  }
}

TEST(SelfAckTest, FollowersAloneFormAMajorityBeforeLeaderFsync) {
  Raft raft = leader_of_three();
  const std::array command{std::byte{1}};
  ASSERT_TRUE(raft.propose(command));
  const Index index = raft.ready().entries.back().index;
  for (const std::uint32_t follower : {2U, 3U}) {
    raft.step({NodeId(follower), NodeId(1), raft.term(),
               AppendResponse{true, index, Index(0), Term(0), false}});
  }
  EXPECT_EQ(raft.commit(), index);
}

}  // namespace
}  // namespace rme::consensus
