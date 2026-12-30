#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/raft.hpp"
#include "consensus/raft_log.hpp"
#include "tests/consensus/cluster.hpp"

namespace rme::consensus {
namespace {

std::vector<Entry> entries(std::uint64_t first, std::initializer_list<std::uint64_t> terms) {
  std::vector<Entry> out;
  for (const std::uint64_t term : terms) {
    out.push_back(Entry{Term(term), Index(first + out.size()), EntryType::kCommand, {}});
  }
  return out;
}

Raft follower_with(std::initializer_list<std::uint64_t> terms) {
  return Raft(RaftConfig{.id = NodeId(2), .members = {NodeId(1), NodeId(2), NodeId(3)}},
              HardState{Term(5), std::nullopt}, entries(1, terms));
}

TEST(InstallSnapshotTest, LogKeepsSuffixThatAgreesWithTheSnapshot) {
  RaftLog log(entries(1, {1, 1, 2, 2}));
  log.install(Index(3), Term(2));
  EXPECT_EQ(log.snapshot_index(), Index(3));
  EXPECT_EQ(log.last_index(), Index(4));
  EXPECT_EQ(log.at(Index(4)).term, Term(2));
}

TEST(InstallSnapshotTest, LogDropsSuffixThatConflictsWithTheSnapshot) {
  RaftLog log(entries(1, {1, 1, 2, 2}));
  log.install(Index(3), Term(4));
  EXPECT_EQ(log.last_index(), Index(3));
  EXPECT_EQ(log.last_term(), Term(4));
  RaftLog shorter(entries(1, {1}));
  shorter.install(Index(9), Term(3));
  EXPECT_EQ(shorter.last_index(), Index(9));
}

TEST(InstallSnapshotTest, ANodeSharesTheBytesOfASnapshotItMakesOrInstalls) {
  Cluster cluster(3);
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  cluster.tick_all();
  std::vector<std::byte> image(100, std::byte{7});
  const std::byte* const bytes = image.data();
  const Snapshot made = cluster.node(cluster.leader_id()).compact(std::move(image));
  EXPECT_EQ(made.data.size(), 100U);
  EXPECT_EQ(made.data.data(), bytes);

  Raft follower = follower_with({});
  follower.step({NodeId(1), NodeId(2), Term(5), InstallSnapshot{made, Incarnation(0)}});
  const Ready ready = follower.ready();
  EXPECT_EQ(ready.snapshot.value_or(Snapshot{}).data.data(), bytes);
}

TEST(InstallSnapshotTest, ALeaderSendsTheBytesOfTheSnapshotItKeeps) {
  const Snapshot snapshot{Index(10), Term(4), std::vector{std::byte{7}}};
  Raft leader(RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2)}, .pre_vote = false},
              HardState{Term(4), std::nullopt}, {}, snapshot);
  while (leader.role() != Role::kCandidate) {
    leader.tick();
  }
  leader.step({NodeId(2), NodeId(1), leader.term(), VoteResponse{true, false, Incarnation(0)}});
  static_cast<void>(leader.ready());
  leader.step(
      {NodeId(2), NodeId(1), leader.term(), AppendResponse{false, Index(10), Index(1), Term(0)}});
  const Ready ready = leader.ready();
  ASSERT_EQ(ready.messages.size(), 1U);
  const auto& install = std::get<InstallSnapshot>(ready.messages[0].body);
  EXPECT_EQ(install.snapshot.data.data(), snapshot.data.data());
}

TEST(InstallSnapshotTest, FollowerInstallsAndHandsTheSnapshotToTheStateMachine) {
  Raft raft = follower_with({1, 1});
  const Snapshot snapshot{Index(10), Term(4), std::vector{std::byte{7}}};
  raft.step({NodeId(1), NodeId(2), Term(5), InstallSnapshot{snapshot, Incarnation(0)}});
  EXPECT_EQ(raft.commit(), Index(10));
  EXPECT_EQ(raft.applied(), Index(10));
  const Ready ready = raft.ready();
  EXPECT_EQ(ready.snapshot, std::optional(snapshot));
  EXPECT_TRUE(ready.committed.empty());
  ASSERT_EQ(ready.messages.size(), 1U);
  const auto& reply = std::get<AppendResponse>(ready.messages[0].body);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.match, Index(10));

  raft.step({NodeId(1), NodeId(2), Term(5),
             AppendRequest{Index(10), Term(4), entries(11, {5}), Index(11), Incarnation(0)}});
  EXPECT_EQ(raft.log().last_index(), Index(11));
  EXPECT_EQ(raft.ready().committed.size(), 1U);
}

TEST(InstallSnapshotTest, SnapshotBehindCommitIsAcknowledgedButIgnored) {
  Raft raft = follower_with({1, 1, 1, 1});
  raft.step({NodeId(1), NodeId(2), Term(5),
             AppendRequest{Index(4), Term(1), {}, Index(4), Incarnation(0)}});
  raft.ready();
  raft.step({NodeId(1), NodeId(2), Term(5),
             InstallSnapshot{Snapshot{Index(2), Term(1), {}}, Incarnation(0)}});
  const Ready ready = raft.ready();
  EXPECT_FALSE(ready.snapshot.has_value());
  EXPECT_EQ(raft.log().snapshot_index(), Index(0));
  ASSERT_EQ(ready.messages.size(), 1U);
  EXPECT_EQ(std::get<AppendResponse>(ready.messages[0].body).match, Index(4));
}

TEST(InstallSnapshotTest, FollowerBehindCompactionCatchesUp) {
  Cluster cluster(3);
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  const std::uint32_t leader = cluster.leader_id();
  const std::uint32_t lagging = leader == 1 ? 2 : 1;
  const std::uint32_t other = 6 - leader - lagging;
  cluster.isolate(lagging);
  cluster.propose(leader, 40);
  cluster.tick_all();
  cluster.compact(leader);
  cluster.compact(other);
  cluster.propose(leader, 5);
  cluster.heal();
  ASSERT_TRUE(cluster.run_until([&] { return cluster.logs_converged(); }, 100));
  cluster.tick_all();

  const auto& snapshot = cluster.storage(lagging).snapshot();
  ASSERT_TRUE(snapshot.has_value());
  EXPECT_EQ(snapshot.value_or(Snapshot{}).index, cluster.node(leader).log().snapshot_index());
  EXPECT_EQ(cluster.applied_digest(lagging), cluster.applied_digest(leader));
  EXPECT_EQ(cluster.applied_count(lagging), cluster.applied_count(leader));

  cluster.restart(lagging);
  cluster.propose(leader, 3);
  cluster.tick_all();
  EXPECT_EQ(cluster.applied_digest(lagging), cluster.applied_digest(leader));
}

// The harmless reading of a heartbeat at index 0 depends on the follower capping commit at what
// the request itself proves.
TEST(InstallSnapshotTest, HeartbeatAtIndexZeroDoesNotCommitADivergentLog) {
  Raft raft = follower_with({1, 1, 1, 1, 1});
  raft.step({NodeId(1), NodeId(2), Term(5),
             AppendRequest{Index(0), Term(0), {}, Index(5), Incarnation(0)}});
  EXPECT_EQ(raft.commit(), Index(0));
  const Ready ready = raft.ready();
  EXPECT_TRUE(ready.committed.empty());
  ASSERT_EQ(ready.messages.size(), 1U);
  const auto& reply = std::get<AppendResponse>(ready.messages[0].body);
  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.match, Index(0));
}

constexpr int kElectionTicks = 10;

// Leader 1 has compacted past everything follower 3 holds. A snapshot to 3 stays in flight until
// the test lands or loses it. Later messages overtake it, or queue behind it when fifo is set, as
// on the one stream each peer gets. Node 2 answers the leader only when other_alive is set.
struct SnapshotTransfer {
  Raft leader{config(1)};
  Raft follower{config(3)};
  std::deque<Message> in_flight;
  int sent = 0;
  int rejections = 0;
  Index highest_heartbeat;
  Index last_prev = Index(0);
  bool fifo = false;
  bool drop_replies = false;
  bool other_alive = false;

  SnapshotTransfer() {
    const Incarnation leader_run = config(1).incarnation;
    while (leader.role() == Role::kFollower) {
      leader.tick();
    }
    leader.step(
        {NodeId(2), NodeId(1), leader.term() + Term(1), VoteResponse{true, true, leader_run}});
    leader.step({NodeId(2), NodeId(1), leader.term(), VoteResponse{true, false, leader_run}});
    leader.step({NodeId(2), NodeId(1), leader.term(),
                 AppendResponse{true, Index(0), Index(0), Term(0), false, Incarnation(2)}});
    commit_and_compact();
  }

  static RaftConfig config(std::uint32_t id) {
    return {.id = NodeId(id),
            .members = {NodeId(1), NodeId(2), NodeId(3)},
            .incarnation = Incarnation(id)};
  }

  static bool is_snapshot(const Message& message) {
    return std::holds_alternative<InstallSnapshot>(message.body);
  }

  [[nodiscard]] Message reply(std::uint32_t from, AppendResponse response) const {
    response.from = Incarnation(from);
    response.asked = response.from;
    return {NodeId(from), leader.id(), leader.term(), response};
  }

  void ack_from_other() {
    leader.step(reply(2, {true, leader.log().last_index(), Index(0), Term(0)}));
  }

  void commit_and_compact() {
    leader.propose(std::array{std::byte{1}});
    leader.ready();
    leader.persisted(leader.log().last_index());
    ack_from_other();
    leader.ready();
    leader.compact({std::byte{7}});
  }

  void send(const Message& message) {
    if (is_snapshot(message)) {
      ++sent;
    } else if (const auto* append = std::get_if<AppendRequest>(&message.body)) {
      last_prev = append->prev_index;
      if (!in_flight.empty()) {
        highest_heartbeat = std::max(highest_heartbeat, append->prev_index);
      }
    }
    if (is_snapshot(message) || (fifo && !in_flight.empty())) {
      in_flight.push_back(message);
    } else {
      follower.step(message);
    }
  }

  void exchange() {
    while (leader.has_ready() || follower.has_ready()) {
      for (const Message& message : leader.ready().messages) {
        if (message.to == follower.id()) {
          send(message);
        }
      }
      for (const Message& message : follower.ready().messages) {
        if (message.to == leader.id() && !drop_replies) {
          const auto* response = std::get_if<AppendResponse>(&message.body);
          rejections += response != nullptr && !response->success ? 1 : 0;
          leader.step(message);
        }
      }
    }
  }

  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) {
      leader.tick();
      follower.tick();
      if (other_alive) {
        ack_from_other();
      }
      exchange();
    }
  }

  // Delivers the oldest snapshot and whatever queued up behind it.
  void land() {
    follower.step(in_flight.front());
    in_flight.pop_front();
    while (!in_flight.empty() && !is_snapshot(in_flight.front())) {
      follower.step(in_flight.front());
      in_flight.pop_front();
    }
    exchange();
  }

  // Follower 3 receives count more entries while its acks do not arrive, then the leader cuts its
  // log above everything it knows 3 to hold.
  void compact_past_unacked(int count) {
    run(1);
    land();
    run(1);
    drop_replies = true;
    for (int i = 0; i < count; ++i) {
      leader.propose(std::array{std::byte{1}});
      exchange();
      leader.persisted(leader.log().last_index());
      ack_from_other();
      exchange();
    }
    leader.compact({std::byte{7}});
    drop_replies = false;
  }

  [[nodiscard]] bool caught_up() const {
    return follower.log().last_index() == leader.log().last_index() &&
           follower.commit() == leader.commit();
  }
};

TEST(SnapshotTransferTest, HeartbeatsThatOvertakeTheSnapshotHoldBothRoles) {
  SnapshotTransfer transfer;
  transfer.run(kElectionTicks);
  EXPECT_EQ(transfer.sent, 1);
  transfer.run(10 * kElectionTicks);
  EXPECT_EQ(transfer.highest_heartbeat, Index(0));
  EXPECT_EQ(transfer.leader.role(), Role::kLeader);
  EXPECT_EQ(transfer.follower.leader(), transfer.leader.id());
  EXPECT_EQ(transfer.follower.term(), transfer.leader.term());
}

TEST(SnapshotTransferTest, SnapshotHoldingUpTheLinkIsNeverResent) {
  SnapshotTransfer transfer;
  transfer.fifo = true;
  transfer.other_alive = true;
  transfer.run(50 * kElectionTicks);
  EXPECT_EQ(transfer.sent, 1);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
  EXPECT_EQ(transfer.last_prev, transfer.leader.log().last_index());
  transfer.run(10 * kElectionTicks);
  EXPECT_EQ(transfer.sent, 1);
}

TEST(SnapshotTransferTest, RejectionAfterTheSnapshotLandsIsAnsweredAtOnce) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.land();
  const Index held = transfer.follower.log().last_index();
  transfer.leader.propose(std::array{std::byte{1}});
  transfer.leader.ready();
  transfer.leader.step(transfer.reply(3, {false, Index(0), held + Index(1), Term(0)}));
  const std::vector<Message> messages = transfer.leader.ready().messages;
  ASSERT_EQ(messages.size(), 1U);
  const auto* append = std::get_if<AppendRequest>(&messages.front().body);
  ASSERT_NE(append, nullptr);
  EXPECT_EQ(append->prev_index, held);
  EXPECT_EQ(append->entries.size(), 1U);
}

TEST(SnapshotTransferTest, LateRepliesDoNotResendTheSnapshotInFlight) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.leader.step(transfer.reply(3, {false, Index(0), Index(1), Term(0)}));
  for (int i = 0; i < 5 * kElectionTicks; ++i) {
    transfer.leader.step(transfer.reply(3, {true, Index(0), Index(0), Term(0)}));
  }
  transfer.run(1);
  EXPECT_EQ(transfer.sent, 1);
}

TEST(SnapshotTransferTest, LostSnapshotIsResentWithinAnElectionTimeoutOfAnswers) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.in_flight.clear();
  transfer.run(kElectionTicks + 1);
  EXPECT_EQ(transfer.sent, 2);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
}

TEST(SnapshotTransferTest, WaitDoublesUpToABoundAndStartsOverOnceASnapshotLands) {
  SnapshotTransfer transfer;
  const auto expect_resend_after = [&](int wait) {
    const int before = transfer.sent;
    transfer.in_flight.clear();
    transfer.run(wait);
    EXPECT_EQ(transfer.sent, before) << wait;
    transfer.run(1);
    EXPECT_EQ(transfer.sent, before + 1) << wait;
  };
  transfer.run(1);
  for (const int timeouts : {1, 2, 4, 8, 8, 8}) {
    expect_resend_after(timeouts * kElectionTicks);
  }
  // The leader cut its log again, so the snapshot that lands is followed by the next one.
  transfer.commit_and_compact();
  transfer.land();
  ASSERT_EQ(transfer.in_flight.size(), 1U);
  expect_resend_after(kElectionTicks);
}

TEST(SnapshotTransferTest, SilentFollowerGetsNoCopiesUntilItAnswers) {
  SnapshotTransfer transfer;
  transfer.other_alive = true;
  transfer.drop_replies = true;
  transfer.run(5 * kElectionTicks);
  EXPECT_EQ(transfer.sent, 0);
  transfer.drop_replies = false;
  transfer.run(1);
  EXPECT_EQ(transfer.sent, 1);
  transfer.in_flight.clear();
  transfer.drop_replies = true;
  transfer.run(5 * kElectionTicks);
  EXPECT_EQ(transfer.sent, 1);
}

TEST(SnapshotTransferTest, LostAckIsRecoveredByTheResend) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.drop_replies = true;
  transfer.land();
  transfer.drop_replies = false;
  transfer.run(kElectionTicks + 1);
  EXPECT_EQ(transfer.sent, 2);
  transfer.land();
  transfer.leader.propose(std::array{std::byte{2}});
  transfer.exchange();
  EXPECT_EQ(transfer.follower.log().last_index(), transfer.leader.log().last_index());
}

TEST(SnapshotTransferTest, FollowerWipedMidTransferStillGetsTheSnapshot) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.in_flight.clear();
  RaftConfig config = SnapshotTransfer::config(3);
  config.lost_state = true;
  config.incarnation = Incarnation(30);
  transfer.follower = Raft(config);
  transfer.run(kElectionTicks + 1);
  EXPECT_EQ(transfer.sent, 2);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
}

// Its first answer names a new run, so the copy sent to the earlier one is known to be lost.
TEST(SnapshotTransferTest, FollowerRestartedMidTransferGetsTheSnapshotAtOnce) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.in_flight.clear();
  RaftConfig config = SnapshotTransfer::config(3);
  config.incarnation = Incarnation(31);
  transfer.follower = Raft(config, HardState{transfer.leader.term(), std::nullopt});
  transfer.run(1);
  EXPECT_EQ(transfer.sent, 2);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
}

TEST(SnapshotTransferTest, SnapshotTakenMidTransferFollowsTheFirst) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.commit_and_compact();
  transfer.run(1);
  EXPECT_EQ(transfer.sent, 1);
  transfer.land();
  EXPECT_EQ(transfer.sent, 2);
  EXPECT_LT(transfer.follower.commit(), transfer.leader.log().snapshot_index());
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
  EXPECT_EQ(transfer.sent, 2);
}

TEST(SnapshotTransferTest, HeartbeatFindsWhatAFollowerHoldsWhenItsAcksTrailTheCut) {
  SnapshotTransfer transfer;
  transfer.compact_past_unacked(20);
  const int before = transfer.sent;
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
  EXPECT_EQ(transfer.rejections, 0);
  transfer.leader.propose(std::array{std::byte{2}});
  transfer.exchange();
  EXPECT_EQ(transfer.follower.log().last_index(), transfer.leader.log().last_index());
  EXPECT_EQ(transfer.sent, before);
}

TEST(SnapshotTransferTest, StalledAcksBelowTheCutAreProbedBeforeASnapshotIsSent) {
  SnapshotTransfer transfer;
  transfer.other_alive = true;
  transfer.compact_past_unacked(20);
  const int before = transfer.sent;
  transfer.drop_replies = true;
  transfer.run(3 * kElectionTicks);
  transfer.drop_replies = false;
  transfer.run(2);
  EXPECT_EQ(transfer.sent, before);
  EXPECT_TRUE(transfer.caught_up());
}

// The acks of a hundred entries sat behind one sync, and a rejection had pulled the leader's next
// entry back to the first of them when it cut its log above them all.
TEST(SnapshotTransferTest, QueuedAcksBelowTheCutSendOneSnapshotAtMost) {
  SnapshotTransfer transfer;
  transfer.compact_past_unacked(100);
  const int before = transfer.sent;
  const Index last = transfer.leader.log().last_index();
  const Index first = last - Index(99);
  transfer.leader.step(transfer.reply(3, {false, Index(0), first, Term(0)}));
  for (Index match = first; match < last; match += Index(1)) {
    transfer.leader.step(transfer.reply(3, {true, match, Index(0), Term(0)}));
    transfer.exchange();
  }
  EXPECT_LE(transfer.sent, before + 1);
}

// Every transfer outlasts an election timeout many times over and the leader compacts again during
// most of them; the follower must still get out of snapshot mode.
TEST(SnapshotTransferTest, SlowTransfersCatchUpWhileTheLeaderKeepsCompacting) {
  constexpr int kTransferTicks = 15 * kElectionTicks;
  constexpr int kCompactEvery = 16 * kElectionTicks;
  SnapshotTransfer transfer;
  transfer.fifo = true;
  transfer.other_alive = true;
  std::size_t queued = 0;
  int busy = 0;
  for (int tick = kTransferTicks / 2; tick < 200 * kElectionTicks; ++tick) {
    if (tick % kCompactEvery == 0) {
      transfer.commit_and_compact();
    }
    transfer.run(1);
    queued = std::max(queued, static_cast<std::size_t>(std::ranges::count_if(
                                  transfer.in_flight, SnapshotTransfer::is_snapshot)));
    if (!transfer.in_flight.empty() && ++busy == kTransferTicks) {
      busy = 0;
      transfer.land();
    }
    if (transfer.caught_up()) {
      break;
    }
  }
  EXPECT_TRUE(transfer.caught_up());
  EXPECT_EQ(queued, 1U);
}

// The leader compacts past a follower that is away; the follower returns just as the other one
// leaves, so commits need it at once, whatever the length of the outage.
TEST(SnapshotTransferTest, ReturningFollowerNeededForQuorumDoesNotStallCommits) {
  for (const bool check_quorum : {true, false}) {
    for (int away = 1; away <= 130; ++away) {
      Cluster cluster(3, {.check_quorum = check_quorum});
      ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
      const std::uint32_t leader = cluster.leader_id();
      const std::uint32_t lagging = leader == 1 ? 2 : 1;
      cluster.tick_all();
      cluster.isolate(lagging);
      cluster.propose(leader, 30);
      cluster.tick_all();
      cluster.compact(leader);
      for (int i = 0; i < away; ++i) {
        cluster.tick_all();
      }
      cluster.heal();
      cluster.isolate(6 - leader - lagging);
      cluster.propose(leader, 1);
      const Index target = cluster.node(leader).log().last_index();
      EXPECT_TRUE(cluster.run_until([&] { return cluster.node(leader).commit() >= target; },
                                    check_quorum ? 2 : kElectionTicks + 2))
          << "away " << away << " check_quorum " << check_quorum;
    }
  }
}

}  // namespace
}  // namespace rme::consensus
