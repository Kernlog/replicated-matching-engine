#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/node.hpp"
#include "consensus/raft.hpp"

namespace rme::consensus {
namespace {

constexpr std::size_t kEntryBytes = 1000;
constexpr int kElectionTicks = 10;
constexpr NodeId kLeader(1);
constexpr NodeId kOther(2);
constexpr NodeId kFollower(3);

struct InstantStorage {
  std::uint64_t last = 0;
  void submit(const Write& write) { last = write.seq; }
  [[nodiscard]] std::uint64_t synced() const { return last; }
};

struct Outbox {
  std::vector<Message> messages;
  void send(Message&& message) { messages.push_back(std::move(message)); }
};

struct Applied {
  Index index;
  void apply(const Entry& entry) { index = entry.index; }
  void restore(const Snapshot& snapshot) { index = snapshot.index; }
};

struct Host {
  Raft raft;
  SnapshotEvery every;
  std::size_t image_bytes = 0;
  ReadyQueue queue{};
  InstantStorage storage{};
  Outbox outbox{};
  Applied applied{};

  std::vector<Message> run() {
    while (raft.has_ready()) {
      queue.take(raft, storage, outbox);
      queue.release(raft, storage, outbox, applied);
    }
    queue.compact(raft, storage, applied.index, every,
                  [&] { return std::vector<std::byte>(image_bytes); });
    return std::exchange(outbox.messages, {});
  }
};

std::size_t size_of(const Message& message) {
  constexpr std::size_t kHeader = 64;
  if (const auto* install = std::get_if<InstallSnapshot>(&message.body)) {
    return kHeader + install->snapshot.data.size();
  }
  const auto* append = std::get_if<AppendRequest>(&message.body);
  return kHeader + (append == nullptr ? 0 : append->entries.size() * kEntryBytes);
}

RaftConfig config(NodeId id) {
  return {.id = id,
          .members = {kLeader, kOther, kFollower},
          .election_ticks = kElectionTicks,
          .pre_vote = false,
          .check_quorum = false,
          .incarnation = Incarnation(id.value())};
}

// The leader commits an entry a tick with node 2, which answers at once. Follower 3 is behind one
// stream that keeps order and delivers bytes_per_tick, like the TCP connection each peer gets.
struct SlowLink {
  Host leader;
  Host follower;
  std::size_t bytes_per_tick;
  std::deque<Message> link;
  std::size_t credit = 0;
  bool connected = false;
  // Answers take this long to come back.
  int reply_ticks = 0;
  std::deque<std::pair<int, Message>> replies;
  int now = 0;
  int repeats = 0;
  int snapshots = 0;

  SlowLink(SnapshotEvery every, std::size_t image, std::size_t rate)
      : leader{Raft(config(kLeader)), every, image},
        follower{Raft(config(kFollower)), every, image},
        bytes_per_tick(rate) {
    while (leader.raft.role() != Role::kCandidate) {
      leader.raft.tick();
    }
    leader.raft.step(
        {kOther, kLeader, leader.raft.term(), VoteResponse{true, false, leader_incarnation()}});
    leader.raft.step({kOther, kLeader, leader.raft.term(),
                      AppendResponse{true, Index(0), Index(0), Term(0), false, Incarnation(2)}});
  }

  static Incarnation leader_incarnation() { return Incarnation(kLeader.value()); }

  void pump_leader() {
    for (int round = 0; round < 2; ++round) {
      for (Message& message : leader.run()) {
        if (message.to == kFollower && connected) {
          snapshots += std::holds_alternative<InstallSnapshot>(message.body) ? 1 : 0;
          link.push_back(std::move(message));
        }
      }
      leader.raft.step({kOther, kLeader, leader.raft.term(),
                        AppendResponse{true, leader.raft.log().last_index(), Index(0), Term(0),
                                       false, Incarnation(2), Incarnation(2)}});
    }
  }

  void deliver() {
    credit = link.empty() ? 0 : credit + bytes_per_tick;
    while (!link.empty() && credit >= size_of(link.front())) {
      const Message message = std::move(link.front());
      link.pop_front();
      credit -= size_of(message);
      if (const auto* append = std::get_if<AppendRequest>(&message.body)) {
        for (const Entry& entry : append->entries) {
          const RaftLog& log = follower.raft.log();
          repeats +=
              entry.index <= log.snapshot_index() || log.matches(entry.index, entry.term) ? 1 : 0;
        }
      }
      follower.raft.step(message);
      for (const Message& reply : follower.run()) {
        if (reply.to == kLeader) {
          replies.emplace_back(now + reply_ticks, reply);
        }
      }
      answer();
    }
    answer();
  }

  void answer() {
    for (; !replies.empty() && replies.front().first <= now; replies.pop_front()) {
      leader.raft.step(replies.front().second);
      pump_leader();
    }
  }

  // Whatever is on its way in either direction is gone.
  void disconnect() {
    link.clear();
    replies.clear();
    connected = false;
  }

  void run(int ticks, bool commit = true) {
    for (int i = 0; i < ticks; ++i) {
      leader.raft.tick();
      if (commit) {
        leader.raft.propose(std::vector<std::byte>(kEntryBytes - sizeof(Entry)));
      }
      pump_leader();
      deliver();
      ++now;
    }
  }

  [[nodiscard]] bool caught_up() const {
    return follower.applied.index + Index(5) >= leader.applied.index;
  }

  // Ticks until the follower is level with the leader, or limit.
  int catch_up(int limit) {
    for (int tick = 0; tick < limit; ++tick) {
      if (tick > 0 && caught_up()) {
        return tick;
      }
      run(1);
    }
    return limit;
  }
};

// The send window takes 13 election timeouts to drain, so every ack looks overdue. The follower
// must get each entry once all the same, and a snapshot for each time the log is cut past it.
TEST(SlowLinkTest, ReturningFollowerIsSentNothingTwice) {
  constexpr int kInterval = 1000;
  constexpr int kLimit = 5 * kInterval;
  for (const std::size_t image : {std::size_t{20'000}, std::size_t{500'000}}) {
    for (int away = 700; away <= 4700; away += 500) {
      SlowLink slow({.entries = 100'000'000, .bytes = kInterval * kEntryBytes}, image,
                    4 * kEntryBytes);
      slow.run(away);
      slow.connected = true;
      EXPECT_LT(slow.catch_up(kLimit), kInterval) << "image " << image << " away " << away;
      EXPECT_EQ(slow.repeats, 0) << "image " << image << " away " << away;
      EXPECT_LE(slow.snapshots, 2) << "image " << image << " away " << away;
    }
  }
}

// A dropped connection takes the whole queue with it. Nothing follows that would reveal the gap, so
// the leader has to ask, and then sends the entries again.
TEST(SlowLinkTest, EntriesLostWithTheConnectionAreSentAgain) {
  SlowLink slow({}, 0, 4 * kEntryBytes);
  slow.connected = true;
  slow.run(20);
  ASSERT_TRUE(slow.caught_up());
  slow.connected = false;
  slow.run(100);
  slow.connected = true;
  EXPECT_LT(slow.follower.raft.log().last_index() + Index(90), slow.leader.raft.log().last_index());
  slow.run(100 * kEntryBytes / (4 * kEntryBytes) + std::size_t{2} * kElectionTicks, false);
  EXPECT_EQ(slow.follower.raft.log().last_index(), slow.leader.raft.log().last_index());
}

// Everything sent between the loss and the first refusal is refused too, for the same gap.
TEST(SlowLinkTest, OneGapIsFilledOnce) {
  SlowLink slow({}, 0, 100 * kEntryBytes);
  slow.reply_ticks = 5;
  slow.connected = true;
  slow.run(100);
  slow.disconnect();
  slow.run(5);
  slow.connected = true;
  slow.run(100);
  EXPECT_TRUE(slow.follower.raft.log().last_index() + Index(20) >
              slow.leader.raft.log().last_index());
  EXPECT_LE(slow.repeats, 64);
}

// The connection drops, comes back, and drops again before the follower has caught up; then the
// leader has nothing more to send. What was lost must arrive all the same, by entries or snapshot.
TEST(SlowLinkTest, NothingLostStaysLostOnAnIdleLeader) {
  for (const std::uint64_t interval : {0U, 6U, 7U, 100U}) {
    for (const int reply_ticks : {0, 1, 2, 3, 2 * kElectionTicks}) {
      for (const int away : {1, 2, 3, 4, 60, 700}) {
        SlowLink back({.entries = interval}, 0, 4 * kEntryBytes);
        back.reply_ticks = reply_ticks;
        back.connected = true;
        back.run(20);
        back.disconnect();
        back.run(away);
        back.connected = true;
        for (int second = 1; second <= 30; ++second) {
          back.run(1);
          SlowLink slow = back;
          slow.disconnect();
          slow.connected = true;
          slow.run(60 * kElectionTicks, false);
          EXPECT_EQ(slow.follower.raft.log().last_index(), slow.leader.raft.log().last_index())
              << "interval " << interval << " reply " << reply_ticks << " away " << away
              << " second " << second;
        }
      }
    }
  }
}

// The leader cannot tell what a follower that stopped answering still holds, so it keeps the log
// for one more interval before a snapshot becomes the only way back.
TEST(SlowLinkTest, FollowerThatStoppedAnsweringHoldsTheCutBack) {
  constexpr std::uint64_t kInterval = 100;
  SlowLink slow({.entries = kInterval}, 0, 100 * kEntryBytes);
  slow.connected = true;
  slow.run(20);
  slow.connected = false;
  slow.run(150);
  EXPECT_EQ(slow.leader.raft.log().snapshot_index(), Index(0));
  slow.connected = true;
  EXPECT_LT(slow.catch_up(50), 50);
  EXPECT_EQ(slow.snapshots, 0);
  slow.connected = false;
  slow.run(2 * kInterval + 50);
  EXPECT_GT(slow.leader.raft.log().snapshot_index(), Index(0));
}

// While a probe with entries is on its way the leader only asks again; it does not send them again.
TEST(SlowLinkTest, ProbeCarriesItsEntriesOnce) {
  SlowLink slow({}, 0, kEntryBytes / 2);
  slow.run(64);
  slow.connected = true;
  slow.run(20 * kElectionTicks, false);
  EXPECT_EQ(slow.repeats, 0);
  EXPECT_EQ(slow.follower.raft.log().last_index(), slow.leader.raft.log().last_index());
}

struct Stretch {
  std::uint64_t term;
  std::uint64_t count;
};

std::vector<Entry> log_of(const std::vector<Stretch>& runs) {
  std::vector<Entry> log;
  for (const Stretch& run : runs) {
    for (std::uint64_t i = 0; i < run.count; ++i) {
      log.push_back(Entry{Term(run.term), Index(log.size() + 1), EntryType::kCommand, {}});
    }
  }
  return log;
}

// A leader just elected and follower 3, over a link that takes some ticks each way.
struct NewLeader {
  Raft leader;
  Raft follower;
  int ticks_each_way;
  std::deque<std::pair<int, Message>> to_follower;
  std::deque<std::pair<int, Message>> to_leader;
  int now = 0;
  std::size_t entries_sent = 0;

  NewLeader(const std::vector<Stretch>& leader_holds, const std::vector<Stretch>& follower_holds,
            int ticks)
      : leader(config(kLeader), {Term(100), std::nullopt}, log_of(leader_holds)),
        follower(config(kFollower), {Term(100), std::nullopt}, log_of(follower_holds)),
        ticks_each_way(ticks) {
    while (leader.role() != Role::kCandidate) {
      leader.tick();
    }
    leader.ready();
    leader.step({kOther, kLeader, leader.term(), VoteResponse{true, false, Incarnation(1)}});
  }

  void send() {
    for (Message& message : leader.ready().messages) {
      if (message.to == kFollower) {
        const auto* append = std::get_if<AppendRequest>(&message.body);
        entries_sent += append == nullptr ? 0 : append->entries.size();
        to_follower.emplace_back(now + ticks_each_way, std::move(message));
      }
    }
  }

  void run(int ticks) {
    for (const int end = now + ticks; now < end; ++now) {
      send();
      for (; !to_follower.empty() && to_follower.front().first <= now; to_follower.pop_front()) {
        follower.step(to_follower.front().second);
        for (Message& reply : follower.ready().messages) {
          to_leader.emplace_back(now + ticks_each_way, std::move(reply));
        }
      }
      for (; !to_leader.empty() && to_leader.front().first <= now; to_leader.pop_front()) {
        leader.step(to_leader.front().second);
        send();
      }
      leader.tick();
    }
  }
};

TEST(SlowLinkTest, FollowerThatMissedTheFirstProbeIsNotSentWhatItHolds) {
  NewLeader slow({{1, 200}}, {{1, 200}}, 1);
  slow.leader.ready();
  slow.run(kElectionTicks);
  EXPECT_EQ(slow.follower.log().last_index(), Index(201));
  EXPECT_LE(slow.entries_sent, 2U);
}

// The leader asks about the middle of its log, where the follower may hold more than the request
// proves: here 4..10 are from a deposed leader.
TEST(SlowLinkTest, FollowerClaimsAndCommitsOnlyWhatAnEmptyRequestProves) {
  Raft follower(config(kFollower), {Term(2), std::nullopt}, log_of({{1, 3}, {2, 7}}));
  const auto ask = [&](Index at, Term term) {
    follower.step({kLeader, kFollower, Term(3),
                   AppendRequest{at, term, {}, Index(9), Incarnation(kFollower.value())}});
    return std::get<AppendResponse>(follower.ready().messages.back().body);
  };
  const AppendResponse held = ask(Index(3), Term(1));
  EXPECT_TRUE(held.success);
  EXPECT_EQ(held.match, Index(3));
  EXPECT_EQ(follower.commit(), Index(3));
  EXPECT_FALSE(ask(Index(8), Term(3)).success);
  EXPECT_EQ(follower.commit(), Index(3));
}

// Every heartbeat on its way when the follower first says how far it got is rejected too.
TEST(SlowLinkTest, RejectionsStillOnTheirWayDoNotRepeatEntries) {
  NewLeader slow({{1, 300}}, {{1, 100}}, 5);
  slow.run(10 * kElectionTicks);
  EXPECT_EQ(slow.follower.log().last_index(), Index(301));
  EXPECT_EQ(slow.entries_sent, 1U + 201U);
}

// The logs part at 1101, but the follower first shows a term the leader lacks and then the end of
// one they share. Each step back is refused once per heartbeat already on its way.
TEST(SlowLinkTest, EachStepBackSendsOneBatch) {
  NewLeader slow({{1, 1000}, {2, 100}, {4, 1000}}, {{1, 1000}, {2, 600}, {3, 500}}, 5);
  slow.run(10 * kElectionTicks);
  EXPECT_EQ(slow.follower.log().last_index(), Index(2101));
  EXPECT_EQ(slow.entries_sent, 1U + 64U + 1001U);
}

// Longer than an election timeout each way, so the leader cannot wait for an answer to go by.
TEST(SlowLinkTest, StepsBackThroughManyTermsOverALongLinkSendOneBatchEach) {
  constexpr std::uint64_t kTerms = 20;
  std::vector<Stretch> diverged{{1, 1000}};
  for (std::uint64_t term = 2; term < 2 + kTerms; ++term) {
    diverged.push_back({term, 50});
  }
  NewLeader slow({{1, 1000}, {50, 1000}}, diverged, 2 * kElectionTicks);
  slow.run(100 * kElectionTicks);
  EXPECT_EQ(slow.follower.log().last_index(), slow.leader.log().last_index());
  EXPECT_LE(slow.entries_sent, kTerms * 64 + 1001U);
}

}  // namespace
}  // namespace rme::consensus
