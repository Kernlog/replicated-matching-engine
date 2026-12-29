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
using consensus::Snapshot;
using consensus::Term;
using consensus::Write;

Write entries(std::uint64_t seq, std::uint64_t first, std::uint64_t count, std::uint64_t term) {
  Write write{seq, HardState{Term(term), std::nullopt}, std::nullopt, {}};
  for (std::uint64_t i = first; i < first + count; ++i) {
    write.entries.push_back(Entry{Term(term), Index(i), EntryType::kCommand, {}});
  }
  return write;
}

TEST(StorageTest, WritesThatArriveDuringASyncShareTheNextOne) {
  Storage storage(Disk(1));
  EXPECT_FALSE(storage.start_sync());
  storage.submit(entries(1, 1, 1, 1));
  ASSERT_TRUE(storage.start_sync());
  storage.submit(entries(2, 2, 1, 1));
  storage.submit(entries(3, 3, 1, 1));
  EXPECT_FALSE(storage.start_sync());
  EXPECT_EQ(storage.synced(), 0U);
  EXPECT_EQ(storage.disk().last_index(), Index(0));
  ASSERT_TRUE(storage.finish_sync());
  EXPECT_EQ(storage.synced(), 1U);
  EXPECT_EQ(storage.disk().last_index(), Index(1));
  ASSERT_TRUE(storage.start_sync());
  ASSERT_TRUE(storage.finish_sync());
  EXPECT_EQ(storage.synced(), 3U);
  EXPECT_EQ(storage.disk().last_index(), Index(3));
}

TEST(StorageTest, CleanCrashLosesTheRunningSyncAndTheQueue) {
  Storage storage(Disk(1));
  Rng rng(1);
  storage.submit(entries(1, 1, 2, 1));
  ASSERT_TRUE(storage.start_sync());
  ASSERT_TRUE(storage.finish_sync());
  storage.submit(entries(2, 3, 2, 2));
  ASSERT_TRUE(storage.start_sync());
  storage.submit(entries(3, 5, 2, 3));
  storage.crash(Crash::kClean, rng);
  storage.restarted();
  EXPECT_EQ(storage.synced(), 0U);
  EXPECT_FALSE(storage.start_sync());
  EXPECT_EQ(storage.disk().state().term, Term(1));
  EXPECT_EQ(storage.disk().last_index(), Index(2));
}

TEST(StorageTest, TornCrashKeepsAPrefixOfTheRunningSyncAndTheNewestStateFirst) {
  std::set<std::uint64_t> kept;
  for (std::uint64_t seed = 1; seed <= 200; ++seed) {
    Storage storage(Disk{seed});
    Rng rng(seed + 1000);
    storage.submit(entries(1, 1, 3, 1));
    storage.submit(entries(2, 3, 3, 2));
    ASSERT_TRUE(storage.start_sync());
    storage.submit(entries(3, 6, 1, 3));
    storage.crash(Crash::kTornTail, rng);
    const Disk& disk = storage.disk();
    kept.insert(disk.last_index().value());
    EXPECT_LT(disk.last_index(), Index(5)) << seed;
    if (disk.last_index() > Index(0)) {
      EXPECT_EQ(disk.state().term, Term(2)) << seed;
    }
  }
  EXPECT_EQ(kept, (std::set<std::uint64_t>{0, 1, 2, 3, 4}));
}

}  // namespace
}  // namespace rme::sim
