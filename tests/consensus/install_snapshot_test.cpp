#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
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

TEST(InstallSnapshotTest, FollowerInstallsAndHandsTheSnapshotToTheStateMachine) {
  Raft raft = follower_with({1, 1});
  const Snapshot snapshot{Index(10), Term(4), {std::byte{7}}};
  raft.step({NodeId(1), NodeId(2), Term(5), InstallSnapshot{snapshot}});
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
             AppendRequest{Index(10), Term(4), entries(11, {5}), Index(11)}});
  EXPECT_EQ(raft.log().last_index(), Index(11));
  EXPECT_EQ(raft.ready().committed.size(), 1U);
}

TEST(InstallSnapshotTest, SnapshotBehindCommitIsAcknowledgedButIgnored) {
  Raft raft = follower_with({1, 1, 1, 1});
  raft.step({NodeId(1), NodeId(2), Term(5), AppendRequest{Index(4), Term(1), {}, Index(4)}});
  raft.ready();
  raft.step({NodeId(1), NodeId(2), Term(5), InstallSnapshot{Snapshot{Index(2), Term(1), {}}}});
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

constexpr int kResendTicks = 100;

// Leader 1 has compacted past everything follower 3 holds. Snapshots to 3 stay in flight until the
// test lands or loses them; every other message between the two arrives at once. Node 2 votes and
// acks only inside commit_and_compact, so CheckQuorum depends on node 3 alone.
struct SnapshotTransfer {
  Raft leader{config(1)};
  Raft follower{config(3)};
  std::vector<Message> in_flight;
  int sent = 0;
  bool drop_replies = false;

  SnapshotTransfer() {
    while (leader.role() != Role::kCandidate) {
      leader.tick();
    }
    leader.step({NodeId(2), NodeId(1), leader.term(), VoteResponse{true, false}});
    commit_and_compact();
  }

  static RaftConfig config(std::uint32_t id) {
    return {.id = NodeId(id), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false};
  }

  [[nodiscard]] Message reply(std::uint32_t from, AppendResponse response) const {
    return {NodeId(from), leader.id(), leader.term(), response};
  }

  void commit_and_compact() {
    leader.propose(std::array{std::byte{1}});
    leader.ready();
    const Index last = leader.log().last_index();
    leader.persisted(last);
    leader.step(reply(2, {true, last, Index(0), Term(0)}));
    leader.ready();
    leader.compact({std::byte{7}});
  }

  void exchange() {
    while (leader.has_ready() || follower.has_ready()) {
      for (const Message& message : leader.ready().messages) {
        if (message.to != follower.id()) {
          continue;
        }
        if (std::holds_alternative<InstallSnapshot>(message.body)) {
          in_flight.push_back(message);
          ++sent;
        } else {
          follower.step(message);
        }
      }
      for (const Message& message : follower.ready().messages) {
        if (message.to == leader.id() && !drop_replies) {
          leader.step(message);
        }
      }
    }
  }

  void run(int ticks) {
    for (int i = 0; i < ticks; ++i) {
      leader.tick();
      follower.tick();
      exchange();
    }
  }

  void land() {
    const std::vector<Message> landing = std::exchange(in_flight, {});
    for (const Message& message : landing) {
      follower.step(message);
    }
    exchange();
  }

  [[nodiscard]] bool caught_up() const {
    return follower.log().last_index() == leader.log().last_index() &&
           follower.commit() == leader.commit();
  }
};

TEST(SnapshotTransferTest, OneSnapshotIsInFlightWhileHeartbeatsHoldBothRoles) {
  SnapshotTransfer transfer;
  transfer.run(kResendTicks);
  EXPECT_EQ(transfer.sent, 1);
  EXPECT_EQ(transfer.leader.role(), Role::kLeader);
  EXPECT_EQ(transfer.follower.leader(), transfer.leader.id());
  EXPECT_EQ(transfer.follower.term(), transfer.leader.term());
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
  transfer.run(2 * kResendTicks);
  EXPECT_EQ(transfer.sent, 1);
}

TEST(SnapshotTransferTest, LateRepliesDoNotResendTheSnapshotInFlight) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.leader.step(transfer.reply(3, {false, Index(0), Index(1), Term(0)}));
  transfer.leader.step(transfer.reply(3, {true, Index(0), Index(0), Term(0)}));
  transfer.exchange();
  EXPECT_EQ(transfer.sent, 1);
}

TEST(SnapshotTransferTest, LostSnapshotIsResentOncePerInterval) {
  SnapshotTransfer transfer;
  transfer.run(3 * kResendTicks);
  EXPECT_EQ(transfer.sent, 3);
  transfer.in_flight.erase(transfer.in_flight.begin(), transfer.in_flight.end() - 1);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
}

TEST(SnapshotTransferTest, LostAckIsRecoveredByTheResend) {
  SnapshotTransfer transfer;
  transfer.run(1);
  transfer.drop_replies = true;
  transfer.land();
  transfer.drop_replies = false;
  transfer.run(kResendTicks);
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
  transfer.follower = Raft(config);
  transfer.run(kResendTicks);
  EXPECT_EQ(transfer.sent, 2);
  transfer.land();
  transfer.run(1);
  EXPECT_TRUE(transfer.caught_up());
  EXPECT_TRUE(transfer.follower.recovering());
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

}  // namespace
}  // namespace rme::consensus
