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

std::uint32_t elect(Cluster& cluster) {
  EXPECT_TRUE(cluster.run_until([&] { return cluster.leader_id() != 0; }));
  return cluster.leader_id();
}

TEST(CompactionTest, LogDropsPrefixAndAnswersForTheSnapshotPoint) {
  RaftLog log(entries(1, {1, 1, 2, 2, 3}));
  log.compact(Index(3));
  EXPECT_EQ(log.snapshot_index(), Index(3));
  EXPECT_EQ(log.snapshot_term(), Term(2));
  EXPECT_EQ(log.last_index(), Index(5));
  EXPECT_EQ(log.term_at(Index(3)), Term(2));
  EXPECT_EQ(log.term_at(Index(2)), std::nullopt);
  EXPECT_EQ(log.at(Index(4)).term, Term(2));
  EXPECT_TRUE(log.slice(Index(3), 10).empty());
  EXPECT_EQ(log.slice(Index(4), 10).size(), 2U);
  EXPECT_EQ(log.last_index_of(Term(2)), Index(4));
}

TEST(CompactionTest, MergeSkipsEntriesAlreadyCompacted) {
  RaftLog log(entries(1, {1, 1, 1}));
  log.compact(Index(2));
  const std::vector<Entry> request = entries(2, {1, 1, 2});
  EXPECT_EQ(log.merge(Index(1), request), Index(4));
  EXPECT_EQ(log.last_index(), Index(4));
  EXPECT_EQ(log.at(Index(4)).term, Term(2));
}

TEST(CompactionTest, RestoredLogStartsAfterTheSnapshot) {
  const RaftLog log(entries(11, {4, 5}), Index(10), Term(4));
  EXPECT_EQ(log.last_index(), Index(12));
  EXPECT_EQ(log.last_term(), Term(5));
  EXPECT_TRUE(log.matches(Index(10), Term(4)));
  EXPECT_TRUE(log.unstable().empty());
}

TEST(CompactionTest, ClusterKeepsCommittingAfterEveryNodeCompacts) {
  Cluster cluster(3);
  const std::uint32_t leader = elect(cluster);
  cluster.propose(leader, 30);
  cluster.tick_all();
  for (std::uint32_t id = 1; id <= 3; ++id) {
    cluster.compact(id);
    EXPECT_EQ(cluster.node(id).log().snapshot_index(), cluster.node(id).applied()) << id;
  }
  cluster.propose(leader, 20);
  cluster.tick_all();
  EXPECT_TRUE(cluster.logs_converged());
  for (std::uint32_t id = 1; id <= 3; ++id) {
    EXPECT_EQ(cluster.applied_digest(id), cluster.applied_digest(leader)) << id;
    EXPECT_EQ(cluster.applied_count(id), cluster.applied_count(leader)) << id;
  }
}

// The new leader applied every entry as a follower, so it could compact at once, but it has yet
// to learn what node 3 holds.
TEST(CompactionTest, NewLeaderHasNotSentEntriesToAFollowerItNeverHeardFrom) {
  Raft raft({.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .pre_vote = false},
            HardState{Term(1), std::nullopt}, entries(1, {1, 1, 1, 1}));
  raft.step({NodeId(2), NodeId(1), Term(1),
             AppendRequest{Index(4), Term(1), {}, Index(4), Incarnation(0)}});
  raft.ready();
  EXPECT_TRUE(raft.sent_to_all(raft.applied()));
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  raft.step({NodeId(2), NodeId(1), raft.term(), VoteResponse{true, false}});
  ASSERT_EQ(raft.role(), Role::kLeader);
  EXPECT_FALSE(raft.sent_to_all(raft.applied()));
  raft.step({NodeId(2), NodeId(1), raft.term(), AppendResponse{true, Index(5), Index(0), Term(0)}});
  EXPECT_FALSE(raft.sent_to_all(raft.applied()));
  raft.step({NodeId(3), NodeId(1), raft.term(), AppendResponse{true, Index(5), Index(0), Term(0)}});
  EXPECT_TRUE(raft.sent_to_all(raft.applied()));
}

// With a full window and nothing more to send, only the heartbeat finds out that the entries
// follower 3 needs next are gone from the log.
TEST(CompactionTest, IdleLeaderSendsTheSnapshotOnceTheLogIsCutPastNext) {
  Raft raft({.id = NodeId(1),
             .members = {NodeId(1), NodeId(2), NodeId(3)},
             .max_entries_per_append = 1,
             .max_inflight = 1,
             .pre_vote = false,
             .check_quorum = false});
  while (raft.role() != Role::kCandidate) {
    raft.tick();
  }
  const auto from = [&](std::uint32_t id, Body body) {
    raft.step({NodeId(id), NodeId(1), raft.term(), std::move(body)});
  };
  from(2, VoteResponse{true, false});
  from(3, AppendResponse{true, Index(1), Index(0), Term(0)});
  for (std::uint64_t index = 2; index <= 6; ++index) {
    raft.propose(std::array{std::byte{1}});
    raft.ready();
    raft.persisted(Index(index));
    from(2, AppendResponse{true, Index(index), Index(0), Term(0)});
  }
  raft.ready();
  raft.compact(raft.applied(), {});
  ASSERT_EQ(raft.log().snapshot_index(), Index(6));
  raft.tick();
  int snapshots = 0;
  for (const Message& message : raft.ready().messages) {
    snapshots += std::holds_alternative<InstallSnapshot>(message.body) ? 1 : 0;
  }
  EXPECT_EQ(snapshots, 1);
}

TEST(CompactionTest, RestartFromSnapshotAndSuffixRejoins) {
  Cluster cluster(3);
  const std::uint32_t leader = elect(cluster);
  const std::uint32_t follower = leader == 1 ? 2 : 1;
  cluster.propose(leader, 25);
  cluster.tick_all();
  cluster.compact(follower);
  cluster.propose(leader, 5);
  cluster.tick_all();
  ASSERT_TRUE(cluster.storage(follower).snapshot().has_value());
  cluster.restart(follower);
  EXPECT_EQ(cluster.node(follower).applied(),
            cluster.storage(follower).snapshot().value_or(Snapshot{}).index);
  cluster.propose(leader, 5);
  cluster.tick_all();
  EXPECT_EQ(cluster.applied_digest(follower), cluster.applied_digest(leader));
  EXPECT_EQ(cluster.applied_count(follower), cluster.applied_count(leader));
}

TEST(CompactionDeathTest, CompactingNothingNewAsserts) {
  Raft raft(RaftConfig{.id = NodeId(1), .members = {NodeId(1)}});
  EXPECT_DEATH(raft.compact({}), "assertion");
}

}  // namespace
}  // namespace rme::consensus
