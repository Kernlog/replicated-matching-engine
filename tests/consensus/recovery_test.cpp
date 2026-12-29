#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/raft.hpp"
#include "tests/consensus/cluster.hpp"

namespace rme::consensus {
namespace {

constexpr Incarnation kEarlierRun(6);
constexpr Incarnation kThisRun(7);

RaftConfig wiped(std::uint32_t id, std::uint32_t members) {
  std::vector<NodeId> ids;
  for (std::uint32_t i = 1; i <= members; ++i) {
    ids.emplace_back(i);
  }
  return RaftConfig{
      .id = NodeId(id), .members = std::move(ids), .lost_state = true, .incarnation = kThisRun};
}

TEST(RecoveryTest, RecoveringNodeNeverCampaignsAndOnlyProbesTerms) {
  Raft raft(wiped(1, 3));
  for (int tick = 0; tick < 500; ++tick) {
    raft.tick();
    for (const Message& message : raft.ready().messages) {
      const auto* request = std::get_if<VoteRequest>(&message.body);
      ASSERT_NE(request, nullptr);
      EXPECT_TRUE(request->pre_vote);
    }
    ASSERT_EQ(raft.role(), Role::kFollower);
  }
  EXPECT_EQ(raft.term(), Term(0));
  EXPECT_TRUE(raft.recovering());
}

TEST(RecoveryTest, RecoveringNodeRefusesVotesAndPreVotes) {
  Raft raft(wiped(1, 3));
  raft.step({NodeId(2), NodeId(1), Term(5), VoteRequest{Index(9), Term(5), false}});
  raft.step({NodeId(3), NodeId(1), Term(6), VoteRequest{Index(9), Term(5), true}});
  const Ready ready = raft.ready();
  ASSERT_EQ(ready.messages.size(), 2U);
  for (const Message& message : ready.messages) {
    EXPECT_FALSE(std::get<VoteResponse>(message.body).granted);
  }
  EXPECT_FALSE(ready.hard_state && ready.hard_state->vote.has_value());
}

TEST(RecoveryTest, StaleLeaderAloneCannotEndRecovery) {
  Raft raft(wiped(1, 3));
  raft.step({NodeId(2), NodeId(1), Term(3),
             AppendRequest{Index(0), Term(0), {}, Index(0), Incarnation(0)}});
  EXPECT_TRUE(raft.recovering());
  raft.step({NodeId(3), NodeId(1), Term(5), VoteRequest{Index(0), Term(0), false}});
  const Ready ready = raft.ready();
  for (const Message& message : ready.messages) {
    if (const auto* vote = std::get_if<VoteResponse>(&message.body)) {
      EXPECT_FALSE(vote->granted);
    }
  }
}

TEST(RecoveryTest, WipedFollowerCatchesUpAndRejoins) {
  Cluster cluster(3);
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  const std::uint32_t leader = cluster.leader_id();
  const std::uint32_t lost = leader == 1 ? 2 : 1;
  cluster.propose(leader, 30);
  cluster.tick_all();
  cluster.wipe(lost);
  EXPECT_TRUE(cluster.node(lost).recovering());
  ASSERT_TRUE(cluster.run_until([&] { return !cluster.node(lost).recovering(); }, 200));
  cluster.tick_all();
  EXPECT_EQ(cluster.leader_id(), leader);
  EXPECT_TRUE(cluster.logs_converged());
  EXPECT_EQ(cluster.applied_digest(lost), cluster.applied_digest(leader));
  EXPECT_EQ(cluster.storage(lost).state().vote, NodeId(leader));
}

// An entry committed on {1, 2, 3} of five survives node 1 losing its disk: a stale candidate
// cannot collect a vote from the recovering node to win without it.
TEST(RecoveryTest, StaleCandidateCannotWinWithAWipedVoter) {
  Cluster cluster(5, kPaperRaft);
  cluster.load(1, 2, {1, 2});
  cluster.load(2, 2, {1, 2});
  cluster.load(3, 2, {1, 2});
  cluster.load(4, 2, {1});
  cluster.load(5, 2, {1});
  cluster.wipe(1);
  cluster.isolate(2);
  cluster.isolate(3);
  for (int attempt = 0; attempt < 20; ++attempt) {
    cluster.campaign(4);
    ASSERT_NE(cluster.node(4).role(), Role::kLeader) << attempt;
    ASSERT_NE(cluster.node(5).role(), Role::kLeader) << attempt;
  }
}

// A new leader's commit can still trail entries an earlier leader committed; recovery must wait
// until the leader's commit point is an entry of its own term, which covers all of them.
TEST(RecoveryTest, RecoveryWaitsForALeaderCommitInItsOwnTerm) {
  Raft raft(wiped(1, 3));
  for (const std::uint32_t peer : {2U, 3U}) {
    raft.step({NodeId(peer), NodeId(1), Term(5), VoteResponse{false, true, kThisRun}});
  }
  const std::vector<Entry> old_entries = {Entry{Term(2), Index(1), EntryType::kCommand, {}},
                                          Entry{Term(2), Index(2), EntryType::kCommand, {}}};
  raft.step({NodeId(2), NodeId(1), Term(5),
             AppendRequest{Index(0), Term(0), old_entries, Index(2), kThisRun}});
  EXPECT_EQ(raft.commit(), Index(2));
  EXPECT_TRUE(raft.recovering());
  const std::vector<Entry> noop = {Entry{Term(5), Index(3), EntryType::kNoop, {}}};
  raft.step(
      {NodeId(2), NodeId(1), Term(5), AppendRequest{Index(2), Term(2), noop, Index(3), kThisRun}});
  EXPECT_FALSE(raft.recovering());
  EXPECT_EQ(raft.ready().hard_state, std::optional(HardState{Term(5), NodeId(2)}));
}

TEST(RecoveryTest, HintlessRejectionLeavesProgressAlone) {
  Raft raft(
      RaftConfig{.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  ASSERT_EQ(raft.role(), Role::kLeader);
  raft.ready();
  raft.step({NodeId(2), NodeId(1), raft.term(), AppendResponse{}});
  EXPECT_TRUE(raft.ready().messages.empty());
  EXPECT_EQ(raft.role(), Role::kLeader);
}

TEST(RecoveryTest, RecoveringFollowerMarksItsAcks) {
  Raft raft(wiped(1, 3));
  raft.step({NodeId(2), NodeId(1), Term(3),
             AppendRequest{Index(0),
                           Term(0),
                           {Entry{Term(3), Index(1), EntryType::kNoop, {}}},
                           Index(0),
                           kThisRun}});
  const Ready ready = raft.ready();
  ASSERT_EQ(ready.messages.size(), 1U);
  const auto& ack = std::get<AppendResponse>(ready.messages.front().body);
  EXPECT_TRUE(ack.success);
  EXPECT_TRUE(ack.recovering);
}

// A stale leader cut off from a newer term must not commit over that term's entries by counting a
// follower that helped commit them and then lost its disk (sim seed 97276).
TEST(RecoveryTest, StaleLeaderCannotCommitThroughARecoveringFollower) {
  Cluster cluster(3, kPaperRaft);
  cluster.campaign(1);
  cluster.propose(1, 3);
  const Index committed = cluster.node(1).commit();
  cluster.isolate(1);
  cluster.propose(1, 2);
  cluster.campaign(2);
  cluster.propose(2, 2);
  ASSERT_GT(cluster.node(2).commit(), cluster.node(1).log().last_index());
  cluster.wipe(3);
  cluster.partition({{1, 3}, {2}});
  ASSERT_TRUE(cluster.run_until(
      [&] { return cluster.node(3).log().last_index() == cluster.node(1).log().last_index(); }));
  EXPECT_TRUE(cluster.node(3).recovering());
  EXPECT_EQ(cluster.node(1).role(), Role::kLeader);
  EXPECT_EQ(cluster.node(1).commit(), committed);
}

// Leader 1 of term 1 with entries 1 to 4 durable, and nothing heard from the others since the vote.
Raft leader_of_four() {
  Raft raft(RaftConfig{.id = NodeId(1),
                       .members = {NodeId(1), NodeId(2), NodeId(3)},
                       .pre_vote = false,
                       .check_quorum = false});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  for (int i = 0; i < 3; ++i) {
    raft.propose(std::array{std::byte{1}});
    raft.ready();
  }
  raft.persisted(raft.log().last_index());
  return raft;
}

AppendResponse ack(std::uint64_t match, bool recovering, Incarnation from, Incarnation asked) {
  return {true, Index(match), Index(0), Term(0), recovering, from, asked};
}

// Follower 3 loses its disk; acks of its earlier run are delivered after those of the new one.
TEST(RecoveryTest, LateAckFromAnEarlierRunDoesNotCountRecoveringAcks) {
  Raft raft = leader_of_four();
  const auto from_three = [&](const AppendResponse& response) {
    raft.step({NodeId(3), NodeId(1), raft.term(), response});
  };
  from_three(ack(4, true, kThisRun, Incarnation(0)));
  from_three(ack(1, false, kEarlierRun, Incarnation(0)));
  EXPECT_EQ(raft.commit(), Index(0));
  from_three(ack(4, false, kThisRun, kThisRun));
  EXPECT_EQ(raft.commit(), Index(4));
}

TEST(RecoveryTest, LateAckFromAnEarlierRunDoesNotCountOnceRecoveryEnded) {
  Raft raft = leader_of_four();
  const auto from_three = [&](const AppendResponse& response) {
    raft.step({NodeId(3), NodeId(1), raft.term(), response});
  };
  from_three(ack(2, false, kEarlierRun, Incarnation(0)));
  EXPECT_EQ(raft.commit(), Index(2));
  from_three(ack(1, true, kThisRun, kEarlierRun));
  from_three(ack(2, false, kThisRun, kThisRun));
  from_three(ack(4, false, kEarlierRun, kEarlierRun));
  EXPECT_EQ(raft.commit(), Index(2));
}

// The earlier run once made the leader move back; that says nothing about what this one refuses.
TEST(RecoveryTest, FirstRejectionOfARestartedFollowerIsAnsweredAtOnce) {
  Raft raft = leader_of_four();
  const auto from_three = [&](const AppendResponse& response) {
    raft.step({NodeId(3), NodeId(1), raft.term(), response});
  };
  const auto refuse = [&](std::uint64_t prev, std::uint64_t hint, Incarnation from) {
    from_three({false, Index(prev), Index(hint), Term(0), false, from, kEarlierRun});
  };
  from_three(ack(1, false, kEarlierRun, Incarnation(0)));
  refuse(4, 2, kEarlierRun);
  from_three(ack(4, false, kEarlierRun, kEarlierRun));
  raft.propose(std::array{std::byte{1}});
  raft.ready();
  raft.propose(std::array{std::byte{1}});
  raft.ready();
  refuse(5, 5, kThisRun);
  const std::vector<Message> messages = raft.ready().messages;
  ASSERT_FALSE(messages.empty());
  const auto& probe = std::get<AppendRequest>(messages.back().body);
  EXPECT_EQ(probe.prev_index, Index(4));
  EXPECT_EQ(probe.entries.size(), 2U);
}

// Before the loss node 3 acknowledged index 6 and the leader committed it. The snapshot at 5 and
// the heartbeat committing 5 were sent before that and arrive after the loss.
TEST(RecoveryTest, TrafficMeantForAnEarlierRunCannotEndRecovery) {
  Raft raft(wiped(3, 3));
  const auto from = [&](std::uint32_t peer, Body body) {
    raft.step({NodeId(peer), NodeId(3), Term(1), std::move(body)});
  };
  from(1, VoteResponse{false, true, kThisRun});
  from(2, VoteResponse{false, true, kThisRun});
  from(1, InstallSnapshot{Snapshot{Index(5), Term(1), {}}, kEarlierRun});
  from(1, AppendRequest{Index(5), Term(1), {}, Index(5), kEarlierRun});
  EXPECT_EQ(raft.commit(), Index(5));
  EXPECT_TRUE(raft.recovering());
  const std::vector<Entry> six = {Entry{Term(1), Index(6), EntryType::kCommand, {}}};
  from(1, AppendRequest{Index(5), Term(1), six, Index(6), kThisRun});
  EXPECT_FALSE(raft.recovering());
}

// The node voted for 2 in term 7 before the loss; a term 2 reported before that proves nothing.
TEST(RecoveryTest, TermsToldToAnEarlierRunCannotEndRecovery) {
  Raft raft(wiped(3, 3));
  const std::vector<Entry> noop = {Entry{Term(6), Index(1), EntryType::kNoop, {}}};
  const Message caught_up{NodeId(1), NodeId(3), Term(6),
                          AppendRequest{Index(0), Term(0), noop, Index(1), kThisRun}};
  raft.step({NodeId(1), NodeId(3), Term(6), VoteResponse{false, true, kThisRun}});
  raft.step({NodeId(2), NodeId(3), Term(6), VoteResponse{false, true, kEarlierRun}});
  raft.step(caught_up);
  EXPECT_TRUE(raft.recovering());
  raft.step({NodeId(2), NodeId(3), Term(6), VoteResponse{false, true, kThisRun}});
  raft.step(caught_up);
  EXPECT_FALSE(raft.recovering());
}

// The vote was given to the log the earlier run asked with, which this run no longer holds.
TEST(RecoveryTest, VoteForAnEarlierRunDoesNotElectThisOne) {
  Raft raft(RaftConfig{.id = NodeId(1),
                       .members = {NodeId(1), NodeId(2), NodeId(3)},
                       .pre_vote = false,
                       .incarnation = kThisRun});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false, kEarlierRun}});
  EXPECT_EQ(raft.role(), Role::kCandidate);
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false, kThisRun}});
  EXPECT_EQ(raft.role(), Role::kLeader);
}

// One run never loses what it acknowledged, so the leader keeps the match and counts the rejection.
TEST(RecoveryTest, RejectionOfAnAcknowledgedEntryIsCountedAndDoesNotLowerTheMatch) {
  Raft raft = leader_of_four();
  const auto from_three = [&](const AppendResponse& response) {
    raft.step({NodeId(3), NodeId(1), raft.term(), response});
  };
  from_three(ack(3, false, kThisRun, Incarnation(0)));
  raft.ready();
  const auto reject = [](std::uint64_t hint) {
    return AppendResponse{false, Index(0), Index(hint), Term(0), false, kThisRun, kThisRun};
  };
  from_three(reject(4));
  EXPECT_EQ(raft.refused_matches(), 0U);
  from_three(reject(3));
  EXPECT_EQ(raft.refused_matches(), 1U);
  const std::vector<Message> messages = raft.ready().messages;
  ASSERT_FALSE(messages.empty());
  EXPECT_EQ(std::get<AppendRequest>(messages.back().body).prev_index, Index(3));
}

TEST(RecoveryTest, RestartWithTheDiskIntactResumesWhereItLeftOff) {
  Cluster cluster(3);
  ASSERT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  const std::uint32_t leader = cluster.leader_id();
  const std::uint32_t follower = leader == 1 ? 2 : 1;
  cluster.propose(leader, 200);
  cluster.tick_all();
  const std::size_t before = cluster.entries_sent();
  cluster.restart(follower);
  cluster.tick_all();
  cluster.propose(leader, 5);
  cluster.tick_all();
  EXPECT_TRUE(cluster.logs_converged());
  EXPECT_LT(cluster.entries_sent() - before, 20U);
}

TEST(RecoveryDeathTest, LostStateWithoutAnIncarnationAsserts) {
  RaftConfig config = wiped(1, 3);
  config.incarnation = Incarnation(0);
  EXPECT_DEATH(Raft{config}, "assertion");
}

}  // namespace
}  // namespace rme::consensus
