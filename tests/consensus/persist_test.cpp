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

// The core may leave a Ready with Raft for as long as the disk has no room for it.
TEST(ReadyQueueTest, RecoveryIsNotDurableBeforeWhatEndedItWasTakenAndSynced) {
  constexpr Incarnation kRun(7);
  Raft raft(RaftConfig{.id = NodeId(1),
                       .members = {NodeId(1), NodeId(2), NodeId(3)},
                       .lost_state = true,
                       .incarnation = kRun});
  ManualStorage storage;
  Recorder recorder;
  ReadyQueue queue;
  for (const std::uint32_t peer : {2U, 3U}) {
    raft.step({NodeId(peer), NodeId(1), Term(5), VoteResponse{false, true, kRun}});
  }
  queue.take(raft, storage, recorder);
  storage.durable = storage.writes.size();
  EXPECT_FALSE(queue.recovery_durable(storage));
  const std::vector<Entry> one = {Entry{Term(5), Index(1), EntryType::kNoop, {}}};
  raft.step({NodeId(2), NodeId(1), Term(5), AppendRequest{Index(0), Term(0), one, Index(1), kRun}});
  ASSERT_FALSE(raft.recovering());
  EXPECT_FALSE(queue.recovery_durable(storage));
  queue.take(raft, storage, recorder);
  EXPECT_FALSE(queue.recovery_durable(storage));
  storage.durable = storage.writes.size();
  EXPECT_TRUE(queue.recovery_durable(storage));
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
    const auto requests = [&] {
      return std::ranges::count_if(recorder.sent, [&](const Message& message) {
        const auto* request = std::get_if<VoteRequest>(&message.body);
        return request != nullptr && request->pre_vote == pre_vote;
      });
    };
    storage.durable = installed;
    run();
    // A real request also waits for its own term and vote.
    EXPECT_EQ(requests(), pre_vote ? 2 : 0);
    storage.durable = storage.writes.size();
    run();
    EXPECT_EQ(requests(), 2) << "PreVote " << pre_vote;
  }
}

constexpr int kElectionTicks = 10;
// Long past any limit on how long a leader waits for its disk.
constexpr int kLongStall = 1000 * kElectionTicks;

// A leader whose followers answer every tick, over a disk that finishes only what the test says.
struct SlowLeader {
  Raft raft;
  ManualStorage storage{};
  Recorder recorder{};
  ReadyQueue queue{};

  explicit SlowLeader(std::uint32_t size)
      : raft({.id = NodeId(1), .members = members(size), .pre_vote = false}) {
    while (raft.role() != Role::kCandidate && raft.role() != Role::kLeader) {
      raft.tick();
    }
    for (std::uint32_t id = 2; id <= size; ++id) {
      raft.step({NodeId(id), NodeId(1), raft.term(), VoteResponse{true, false}});
    }
    EXPECT_EQ(raft.role(), Role::kLeader);
    settle(others(size));
  }

  static std::vector<NodeId> members(std::uint32_t size) {
    std::vector<NodeId> ids;
    for (std::uint32_t id = 1; id <= size; ++id) {
      ids.emplace_back(id);
    }
    return ids;
  }

  static std::vector<std::uint32_t> others(std::uint32_t size) {
    std::vector<std::uint32_t> ids;
    for (std::uint32_t id = 2; id <= size; ++id) {
      ids.push_back(id);
    }
    return ids;
  }

  void run() {
    while (raft.has_ready()) {
      queue.take(raft, storage, recorder);
    }
    queue.release(raft, storage, recorder, recorder);
  }

  void acks(const std::vector<std::uint32_t>& from) {
    for (const std::uint32_t id : from) {
      raft.step({NodeId(id), NodeId(1), raft.term(),
                 AppendResponse{true, raft.log().last_index(), Index(0), Term(0)}});
    }
    run();
  }

  void sync() {
    storage.durable = storage.writes.size();
    run();
  }

  void settle(const std::vector<std::uint32_t>& from) {
    run();
    acks(from);
    sync();
  }

  void propose() {
    ASSERT_TRUE(raft.propose(std::array{std::byte{1}}));
    run();
  }

  void snapshot() {
    ASSERT_TRUE(queue.compact(raft, storage, raft.applied(), {.entries = 1},
                              [] { return std::vector<std::byte>{}; }));
  }

  // Ticks until it hands over, or limit. Those named answer each heartbeat.
  int ticks_until_handed_over(const std::vector<std::uint32_t>& from, int limit) {
    for (int tick = 1; tick <= limit; ++tick) {
      raft.tick();
      if (queue.tick(raft)) {
        return tick;
      }
      acks(from);
    }
    return limit;
  }
};

TEST(StalledDiskTest, LeaderHandsOverToThoseWhoCommittedWithoutIt) {
  SlowLeader slow(3);
  const Term term = slow.raft.term();
  slow.propose();
  slow.acks({2, 3});
  const int ticks = slow.ticks_until_handed_over({2, 3}, kLongStall);
  // One more than that: a quorum check fell on the last tick and forgot who had answered.
  EXPECT_EQ(ticks, 10 * kElectionTicks + 1);
  EXPECT_EQ(slow.raft.role(), Role::kFollower);
  EXPECT_EQ(slow.raft.term(), term);
  // The heartbeats of its last tick still go out. After them nothing does until its disk is back,
  // not even a request for votes, so it cannot take the lead again.
  slow.run();
  slow.recorder.sent.clear();
  for (int tick = 0; tick < kLongStall; ++tick) {
    slow.raft.tick();
    EXPECT_FALSE(slow.queue.tick(slow.raft));
    slow.run();
  }
  EXPECT_TRUE(slow.recorder.sent.empty());
}

TEST(StalledDiskTest, NothingIsForgottenByHandingOver) {
  SlowLeader slow(3);
  slow.propose();
  slow.acks({2, 3});
  slow.recorder.events.clear();
  ASSERT_LT(slow.ticks_until_handed_over({2, 3}, kLongStall), kLongStall);
  slow.run();
  slow.recorder.sent.clear();
  // It voted for itself in this term.
  slow.raft.step({NodeId(3), NodeId(1), slow.raft.term(), VoteRequest{Index(100), Term(100)}});
  EXPECT_EQ(std::ranges::count(slow.recorder.events, "apply"), 0);
  slow.run();
  slow.sync();
  EXPECT_EQ(std::ranges::count(slow.recorder.events, "apply"), 1);
  ASSERT_EQ(slow.recorder.sent.size(), 1U);
  EXPECT_FALSE(std::get<VoteResponse>(slow.recorder.sent.front().body).granted);
}

// Entry 2 is synced, but it is applied only once the snapshot handed out before it is.
TEST(StalledDiskTest, ASnapshotThatHangsCountsToo) {
  SlowLeader slow(3);
  slow.propose();
  slow.sync();
  slow.snapshot();
  slow.acks({2, 3});
  EXPECT_LT(slow.ticks_until_handed_over({2, 3}, kLongStall), kLongStall);
}

TEST(StalledDiskTest, LeaderStaysWhileItsVoteIsNeeded) {
  SlowLeader slow(3);
  slow.propose();
  slow.sync();
  slow.snapshot();
  slow.acks({2});
  ASSERT_EQ(slow.raft.commit(), slow.raft.log().last_index());
  for (int tick = 0; tick < kLongStall; ++tick) {
    slow.raft.tick();
    ASSERT_FALSE(slow.queue.tick(slow.raft));
    slow.acks({2});
  }
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
}

// Both committed the entry, then one died, and the other cannot win alone.
TEST(StalledDiskTest, LeaderStaysWhileTooFewOfTheOthersAreAlive) {
  SlowLeader slow(3);
  slow.propose();
  slow.acks({2, 3});
  EXPECT_EQ(slow.ticks_until_handed_over({2}, kLongStall), kLongStall);
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
  EXPECT_LT(slow.ticks_until_handed_over({2, 3}, kLongStall), kElectionTicks);
}

TEST(StalledDiskTest, OneNodeDownOfFiveDoesNotKeepTheLeaderThere) {
  SlowLeader slow(5);
  slow.propose();
  slow.acks({2, 3, 4});
  EXPECT_LT(slow.ticks_until_handed_over({2, 3, 4}, kLongStall), 11 * kElectionTicks);
  EXPECT_EQ(slow.raft.role(), Role::kFollower);
}

// They answer, but do not have the entry yet, so its disk is not what clients wait for.
TEST(StalledDiskTest, LeaderStaysWhileItWaitsForTheOthers) {
  SlowLeader slow(3);
  const Index held = slow.raft.log().last_index();
  slow.propose();
  for (int tick = 0; tick < kLongStall; ++tick) {
    slow.raft.tick();
    ASSERT_FALSE(slow.queue.tick(slow.raft));
    for (const std::uint32_t id : {2U, 3U}) {
      slow.raft.step(
          {NodeId(id), NodeId(1), slow.raft.term(), AppendResponse{true, held, Index(0), Term(0)}});
    }
    slow.run();
  }
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
}

// Its followers have it all, but one is rebuilding a lost disk and cannot vote.
TEST(StalledDiskTest, ARecoveringFollowerCannotTakeOver) {
  SlowLeader slow(3);
  slow.propose();
  slow.sync();
  slow.snapshot();
  const Index last = slow.raft.log().last_index();
  for (int tick = 0; tick < kLongStall; ++tick) {
    slow.raft.step({NodeId(3), NodeId(1), slow.raft.term(),
                    AppendResponse{true, last, Index(0), Term(0), true}});
    slow.acks({2});
    slow.raft.tick();
    ASSERT_FALSE(slow.queue.tick(slow.raft));
  }
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
}

// Until it has its snapshot, nothing can be committed without the leader's disk.
TEST(StalledDiskTest, HandsOverOnceAReturningFollowerHasItsSnapshot) {
  ReturningFollower nodes;
  int ticks = 0;
  for (bool left = false; !left && ticks < kLongStall; ++ticks) {
    nodes.leader.tick();
    left = nodes.queue.tick(nodes.leader);
    nodes.run();
  }
  EXPECT_LT(ticks, 11 * kElectionTicks);
  EXPECT_EQ(nodes.leader.role(), Role::kFollower);
  EXPECT_EQ(nodes.follower.log().last_index(), nodes.leader.commit());
  EXPECT_EQ(nodes.copies, 1);
}

TEST(StalledDiskTest, ASingleNodeNeverStepsDown) {
  SlowLeader slow(1);
  slow.propose();
  slow.sync();
  slow.propose();
  slow.storage.durable = slow.storage.writes.size();
  slow.snapshot();
  slow.run();
  EXPECT_EQ(slow.ticks_until_handed_over({}, kLongStall), kLongStall);
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
}

// Every write takes nine election timeouts, and there is always the next.
TEST(StalledDiskTest, ASlowDiskKeepsTheLead) {
  SlowLeader slow(3);
  for (int write = 0; write < 50; ++write) {
    slow.propose();
    slow.acks({2, 3});
    const std::uint64_t handed_out = slow.storage.writes.size();
    ASSERT_EQ(slow.ticks_until_handed_over({2, 3}, 9 * kElectionTicks), 9 * kElectionTicks);
    slow.propose();
    slow.acks({2, 3});
    slow.storage.durable = handed_out;
    slow.run();
  }
  EXPECT_EQ(slow.raft.role(), Role::kLeader);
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
