#include "consensus/raft_log.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace rme::consensus {
namespace {

Entry entry(std::uint64_t index, std::uint64_t term) {
  return Entry{Term(term), Index(index), EntryType::kCommand, {std::byte{0x01}}};
}

std::vector<std::uint64_t> terms(const RaftLog& log) {
  std::vector<std::uint64_t> out;
  for (Index i(1); i <= log.last_index(); i += Index(1)) {
    out.push_back(log.at(i).term.value());
  }
  return out;
}

RaftLog log_of(std::initializer_list<std::uint64_t> entry_terms) {
  std::vector<Entry> entries;
  std::uint64_t index = 0;
  for (const std::uint64_t term : entry_terms) {
    entries.push_back(entry(++index, term));
  }
  return RaftLog(std::move(entries));
}

TEST(RaftLogTest, EmptyLogHasSentinelAtZero) {
  const RaftLog log;
  EXPECT_EQ(log.last_index(), Index(0));
  EXPECT_EQ(log.last_term(), Term(0));
  EXPECT_EQ(log.term_at(Index(0)), Term(0));
  EXPECT_EQ(log.term_at(Index(1)), std::nullopt);
  EXPECT_TRUE(log.matches(Index(0), Term(0)));
}

TEST(RaftLogTest, AppendAssignsIndexesAndStaysUnstableUntilMarked) {
  RaftLog log;
  EXPECT_EQ(log.append(Term(1), EntryType::kNoop, {}), Index(1));
  EXPECT_EQ(log.append(Term(1), EntryType::kCommand, {std::byte{7}}), Index(2));
  EXPECT_EQ(log.unstable().size(), 2U);
  log.mark_stable(Index(1));
  ASSERT_EQ(log.unstable().size(), 1U);
  EXPECT_EQ(log.unstable().front().index, Index(2));
  EXPECT_EQ(log.last_term(), Term(1));
}

TEST(RaftLogTest, RestoredLogIsStable) {
  const RaftLog log = log_of({1, 1, 2});
  EXPECT_TRUE(log.unstable().empty());
  EXPECT_EQ(log.last_term(), Term(2));
}

TEST(RaftLogTest, MergeSkipsEntriesAlreadyPresent) {
  RaftLog log = log_of({1, 1, 2});
  const std::vector<Entry> request = {entry(2, 1), entry(3, 2)};
  EXPECT_EQ(log.merge(Index(1), request), Index(3));
  EXPECT_EQ(terms(log), (std::vector<std::uint64_t>{1, 1, 2}));
  EXPECT_TRUE(log.unstable().empty());
}

TEST(RaftLogTest, MergeKeepsSuffixBeyondAStaleShorterRequest) {
  RaftLog log = log_of({1, 1, 2});
  const std::vector<Entry> request = {entry(2, 1)};
  EXPECT_EQ(log.merge(Index(1), request), Index(2));
  EXPECT_EQ(terms(log), (std::vector<std::uint64_t>{1, 1, 2}));
}

TEST(RaftLogTest, MergeTruncatesAtFirstConflict) {
  RaftLog log = log_of({1, 1, 2, 2});
  const std::vector<Entry> request = {entry(2, 1), entry(3, 3)};
  EXPECT_EQ(log.merge(Index(1), request), Index(3));
  EXPECT_EQ(terms(log), (std::vector<std::uint64_t>{1, 1, 3}));
  EXPECT_EQ(log.stable_index(), Index(2));
  ASSERT_EQ(log.unstable().size(), 1U);
  EXPECT_EQ(log.unstable().front().term, Term(3));
}

TEST(RaftLogTest, MergeAppendsPastEnd) {
  RaftLog log = log_of({1});
  const std::vector<Entry> request = {entry(2, 1), entry(3, 1)};
  EXPECT_EQ(log.merge(Index(1), request), Index(3));
  EXPECT_EQ(terms(log), (std::vector<std::uint64_t>{1, 1, 1}));
}

TEST(RaftLogTest, SliceClampsToLogAndLimit) {
  const RaftLog log = log_of({1, 1, 2, 3});
  EXPECT_EQ(log.slice(Index(2), 2).size(), 2U);
  EXPECT_EQ(log.slice(Index(3), 10).size(), 2U);
  EXPECT_TRUE(log.slice(Index(5), 10).empty());
  EXPECT_TRUE(log.slice(Index(0), 10).empty());
}

TEST(RaftLogTest, ACutFreesItsEntriesOverTheAppendsThatFollow) {
  RaftLog log;
  for (int cut = 0; cut < 3; ++cut) {
    for (int i = 0; i < 1000; ++i) {
      const std::size_t before = log.unfreed();
      log.append(Term(1), EntryType::kCommand, std::vector<std::byte>(64));
      EXPECT_EQ(log.unfreed(), before < 2 ? 0 : before - 2);
    }
    EXPECT_EQ(log.unfreed(), 0U);
    const std::uint64_t held = (log.last_index() - log.snapshot_index()).value();
    log.mark_stable(log.last_index());
    log.compact(log.last_index() - Index(10));
    EXPECT_EQ(log.unfreed(), held - 10);
    EXPECT_EQ(log.slice(log.snapshot_index() + Index(1), 100).size(), 10U);
  }
}

// Large entries lie under small ones, so freeing two for each one added would let bytes pile up.
TEST(RaftLogTest, DroppedEntriesAreFreedFasterThanBytesAreAdded) {
  RaftLog log;
  const auto append = [&log](int count, std::size_t bytes) {
    for (int i = 0; i < count; ++i) {
      log.append(Term(1), EntryType::kCommand, std::vector<std::byte>(bytes));
    }
  };
  append(100, 64'000);
  append(6400, 1000);
  log.mark_stable(log.last_index());
  log.compact(log.last_index());
  append(50, 64'000);
  EXPECT_EQ(log.unfreed(), 100U);
  append(50, 64'000);
  EXPECT_EQ(log.unfreed(), 0U);
}

TEST(RaftLogTest, AFollowersLogFreesWhatACutDropped) {
  RaftLog log = log_of({1, 1, 1, 1, 1, 1});
  log.compact(Index(5));
  EXPECT_EQ(log.unfreed(), 5U);
  log.merge(Index(6), std::vector<Entry>{entry(7, 1), entry(8, 1)});
  EXPECT_EQ(log.unfreed(), 1U);
}

TEST(RaftLogDeathTest, MergeRequiresContiguousEntries) {
  RaftLog log = log_of({1});
  const std::vector<Entry> gap = {entry(3, 1)};
  EXPECT_DEATH(log.merge(Index(1), gap), "assertion");
}

}  // namespace
}  // namespace rme::consensus
