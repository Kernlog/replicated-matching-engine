#include "sim/storage.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace rme::sim {
namespace {

using consensus::Entry;
using consensus::EntryType;
using consensus::HardState;
using consensus::Index;
using consensus::Term;
using consensus::Write;

Write entries(std::uint64_t seq, std::uint64_t first, std::uint64_t count, std::uint64_t term) {
  Write write{seq, HardState{Term(term), std::nullopt}, std::nullopt, {}};
  for (std::uint64_t i = first; i < first + count; ++i) {
    write.entries.push_back(Entry{Term(term), Index(i), EntryType::kCommand, {}});
  }
  return write;
}

TEST(StorageTest, SyncsTakeQueuedWritesInOrderOneOrMoreAtATime) {
  std::set<std::uint64_t> second_sync;
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    Storage storage(Disk(1));
    Rng rng(seed);
    EXPECT_FALSE(storage.start_sync(rng));
    storage.submit(entries(1, 1, 1, 1));
    ASSERT_TRUE(storage.start_sync(rng));
    for (std::uint64_t seq = 2; seq <= 4; ++seq) {
      storage.submit(entries(seq, seq, 1, 1));
    }
    EXPECT_FALSE(storage.start_sync(rng));
    EXPECT_EQ(storage.synced(), 0U);
    EXPECT_EQ(storage.disk().last_index(), Index(0));
    ASSERT_TRUE(storage.finish_sync());
    EXPECT_EQ(storage.synced(), 1U);
    ASSERT_TRUE(storage.start_sync(rng));
    ASSERT_TRUE(storage.finish_sync());
    second_sync.insert(storage.synced());
    while (storage.start_sync(rng)) {
      ASSERT_TRUE(storage.finish_sync());
      EXPECT_EQ(storage.disk().last_index(), Index(storage.synced()));
    }
    EXPECT_EQ(storage.synced(), 4U);
  }
  EXPECT_EQ(second_sync, (std::set<std::uint64_t>{2, 3, 4}));
}

TEST(StorageTest, CleanCrashLosesTheRunningSyncAndTheQueue) {
  Storage storage(Disk(1));
  Rng rng(1);
  storage.submit(entries(1, 1, 2, 1));
  ASSERT_TRUE(storage.start_sync(rng));
  ASSERT_TRUE(storage.finish_sync());
  storage.submit(entries(2, 3, 2, 2));
  ASSERT_TRUE(storage.start_sync(rng));
  storage.submit(entries(3, 5, 2, 3));
  storage.crash(Crash::kClean, rng);
  storage.restarted();
  EXPECT_EQ(storage.synced(), 0U);
  EXPECT_FALSE(storage.start_sync(rng));
  EXPECT_EQ(storage.disk().state().term, Term(1));
  EXPECT_EQ(storage.disk().last_index(), Index(2));
}

TEST(StorageTest, TornCrashKeepsAPrefixOfTheRunningSyncAndTheNewestStateFirst) {
  std::set<std::uint64_t> kept;
  int state_ahead_of_entries = 0;
  for (std::uint64_t seed = 1; seed <= 400; ++seed) {
    Storage storage(Disk{seed});
    Rng rng(seed + 1000);
    storage.submit(entries(1, 1, 3, 1));
    storage.submit(entries(2, 3, 3, 2));
    ASSERT_TRUE(storage.start_sync(rng));
    storage.submit(entries(3, 6, 1, 3));
    storage.crash(Crash::kTornTail, rng);
    const Disk& disk = storage.disk();
    kept.insert(disk.last_index().value());
    EXPECT_LT(disk.state().term, Term(3)) << seed;
    if (!disk.entries().empty()) {
      EXPECT_GE(disk.state().term, disk.entries().back().term) << seed;
      state_ahead_of_entries += disk.state().term > disk.entries().back().term ? 1 : 0;
    }
  }
  EXPECT_EQ(kept, (std::set<std::uint64_t>{0, 1, 2, 3, 4, 5}));
  EXPECT_GT(state_ahead_of_entries, 0);
}

}  // namespace
}  // namespace rme::sim
