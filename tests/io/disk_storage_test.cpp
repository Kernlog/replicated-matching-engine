#include "io/disk_storage.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/rng.hpp"
#include "tests/consensus/memory_storage.hpp"
#include "tests/io/crash_points.hpp"
#include "tests/io/temp_dir.hpp"

namespace rme::io {
namespace {

using consensus::Entry;
using consensus::EntryType;
using consensus::HardState;
using consensus::Index;
using consensus::MemoryStorage;
using consensus::NodeId;
using consensus::Snapshot;
using consensus::Term;

void expect_same(const Durable& disk, const MemoryStorage& memory) {
  EXPECT_EQ(disk.state, memory.state());
  EXPECT_EQ(disk.snapshot, memory.snapshot());
  EXPECT_EQ(disk.log, memory.log());
}

TEST(DiskStorage, FreshDirectoryIsEmpty) {
  const TempDir dir;
  DiskStorage storage(dir.path());
  const Durable durable = storage.take_recovered();
  EXPECT_EQ(durable.state, HardState{});
  EXPECT_FALSE(durable.snapshot.has_value());
  EXPECT_TRUE(durable.log.empty());
}

TEST(DiskStorage, UnsyncedSavesAreLostOnReopen) {
  const TempDir dir;
  {
    DiskStorage storage(dir.path());
    storage.save(HardState{.term = Term(2), .vote = NodeId(3)});
    storage.append(std::vector{Entry{Term(2), Index(1), EntryType::kNoop, {}}});
    storage.sync();
    storage.save(HardState{.term = Term(5), .vote = std::nullopt});
    storage.append(std::vector{Entry{Term(5), Index(2), EntryType::kNoop, {}}});
  }
  DiskStorage storage(dir.path());
  const Durable durable = storage.take_recovered();
  EXPECT_EQ(durable.state, (HardState{.term = Term(2), .vote = NodeId(3)}));
  EXPECT_EQ(durable.log.size(), 1U);
}

TEST(DiskStorage, SyncWithoutChangesWritesNothing) {
  const TempDir dir;
  DiskStorage storage(dir.path());
  storage.save(HardState{});
  storage.sync();
  EXPECT_EQ(storage.wal_stats().syncs, 0U);
}

// Each image must open as one of the two models, and the open that repairs it must be repeatable.
void expect_either(const std::vector<CrashPoint>& points, const MemoryStorage& before,
                   const MemoryStorage& after) {
  for (const CrashPoint& point : points) {
    const TempDir dir;
    write_image(dir.path(), point.killed);
    for (int open = 0; open < 2; ++open) {
      DiskStorage disk(dir.path(), WalOptions{.segment_bytes = 8192});
      const Durable found = disk.take_recovered();
      expect_same(found, found.snapshot == before.snapshot() ? before : after);
    }
  }
}

// Random save, save_snapshot, append and sync sequences reopen to exactly what MemoryStorage holds,
// also when killed at any write of a snapshot's sync.
TEST(DiskStorage, MatchesMemoryStorageAcrossRandomReopens) {
  const SkipSyncs skip;
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    SCOPED_TRACE(seed);
    const TempDir dir;
    Rng rng(seed);
    MemoryStorage memory;
    std::optional<DiskStorage> disk(std::in_place, dir.path(), WalOptions{.segment_bytes = 8192});
    std::uint64_t term = 1;
    std::uint64_t base = 0;
    std::uint64_t last = 0;
    std::vector<std::uint64_t> terms{0};
    for (int step = 0; step < 300; ++step) {
      const std::uint64_t roll = rng.below(10);
      if (roll < 2) {
        term += rng.below(2);
        const HardState state{
            .term = Term(term),
            .vote = rng.below(2) == 0
                        ? std::nullopt
                        : std::optional(NodeId(static_cast<std::uint32_t>(1 + rng.below(3))))};
        memory.save(state);
        disk->save(state);
      } else if (roll < 7) {
        const std::uint64_t from = base + 1 + rng.below(last - base + 1);
        std::vector<Entry> entries;
        terms.resize(from);
        for (std::uint64_t i = from; i < from + 1 + rng.below(8); ++i) {
          std::vector<std::byte> data(rng.below(40), static_cast<std::byte>(i));
          entries.push_back(Entry{Term(term), Index(i), EntryType::kCommand, std::move(data)});
          terms.push_back(term);
        }
        last = entries.back().index.value();
        memory.append(entries);
        disk->append(entries);
      } else if (roll < 8) {
        const std::uint64_t at = base + 1 + rng.below(last - base + 3);
        const bool matches = at <= last && rng.below(2) == 0;
        const Snapshot snapshot{.index = Index(at),
                                .term = Term(matches ? terms[at] : term + 1),
                                .data = std::vector<std::byte>(rng.below(64), std::byte{7})};
        memory.sync();
        disk->sync();
        const MemoryStorage before = memory;
        memory.save_snapshot(snapshot);
        memory.sync();
        const std::vector<CrashPoint> points = crash_points(dir.path(), [&] {
          disk->save_snapshot(snapshot);
          disk->sync();
        });
        expect_either(points, before, memory);
        base = at;
        if (!matches || at > last) {
          last = at;
          terms.assign(at + 1, 0);
        }
      } else {
        memory.sync();
        disk->sync();
        if (rng.below(3) == 0) {
          disk.emplace(dir.path(), WalOptions{.segment_bytes = 8192});
          expect_same(disk->take_recovered(), memory);
        }
      }
    }
    memory.sync();
    disk->sync();
    disk.emplace(dir.path(), WalOptions{.segment_bytes = 8192});
    expect_same(disk->take_recovered(), memory);
  }
}

std::vector<Entry> run(std::uint64_t term, std::uint64_t from, std::uint64_t to,
                       std::size_t size = 48) {
  std::vector<Entry> out;
  for (std::uint64_t i = from; i <= to; ++i) {
    out.push_back(Entry{Term(term), Index(i), EntryType::kCommand,
                        std::vector<std::byte>(size, static_cast<std::byte>(i | 1U))});
  }
  return out;
}

std::vector<Entry> concat(std::vector<Entry> a, const std::vector<Entry>& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

Snapshot snapshot_at(std::uint64_t index, std::uint64_t term) {
  return {.index = Index(index), .term = Term(term), .data = std::vector<std::byte>(900)};
}

std::uint64_t last_of(const Durable& durable) {
  if (!durable.log.empty()) {
    return durable.log.back().index.value();
  }
  return durable.snapshot ? durable.snapshot->index.value() : 0;
}

void expect_equal(const Durable& actual, const Durable& expected) {
  EXPECT_EQ(actual.state, expected.state);
  EXPECT_EQ(actual.snapshot, expected.snapshot);
  EXPECT_EQ(actual.log, expected.log);
}

// One sync that carries a snapshot, on top of what was already durable.
struct SnapshotSync {
  Durable before;
  std::optional<HardState> state;
  Snapshot snapshot;
  // The part of the old log that outlives the snapshot.
  std::vector<Entry> kept;
  std::vector<Entry> appended;
};

// The disk holds the old state, or the snapshot with what it kept and some of the new entries.
void expect_before_or_after(const Durable& found, const SnapshotSync& sync) {
  EXPECT_TRUE(found.state == sync.before.state || (sync.state && found.state == *sync.state));
  if (found.snapshot == sync.before.snapshot) {
    EXPECT_EQ(found.log, sync.before.log);
    return;
  }
  EXPECT_EQ(found.snapshot, sync.snapshot);
  const std::vector<Entry> all = concat(sync.kept, sync.appended);
  ASSERT_GE(found.log.size(), sync.kept.size());
  ASSERT_LE(found.log.size(), all.size());
  EXPECT_TRUE(std::equal(found.log.begin(), found.log.end(), all.begin()));
}

// Opens a crashed directory, killing that open at each of its own write points too, then appends
// to it and reopens twice.
void expect_usable(const Image& image, const SnapshotSync& sync, WalOptions options) {
  const TempDir dir;
  write_image(dir.path(), image);
  std::unique_ptr<DiskStorage> disk;
  const std::vector<CrashPoint> opening = crash_points(dir.path(), [&] {
    ASSERT_NO_THROW(disk = std::make_unique<DiskStorage>(dir.path(), options));
  });
  ASSERT_NE(disk, nullptr);
  Durable found = disk->take_recovered();
  ASSERT_NO_FATAL_FAILURE(expect_before_or_after(found, sync));
  Rng rng(3);
  for (const CrashPoint& point : opening) {
    for (const Image& again : {point.killed, lose_power(point, rng)}) {
      const TempDir second;
      write_image(second.path(), again);
      std::unique_ptr<DiskStorage> reopened;
      ASSERT_NO_THROW(reopened = std::make_unique<DiskStorage>(second.path(), options));
      expect_equal(reopened->take_recovered(), found);
    }
  }
  const std::uint64_t last = last_of(found);
  // A record this small fits wherever a larger one did not.
  const std::vector<Entry> more = run(9, last + 1, last + 2, 0);
  disk->append(more);
  disk->sync();
  disk.reset();
  found.log = concat(std::move(found.log), more);
  for (int reopen = 0; reopen < 2; ++reopen) {
    ASSERT_NO_THROW(disk = std::make_unique<DiskStorage>(dir.path(), options));
    expect_equal(disk->take_recovered(), found);
    disk.reset();
  }
}

std::vector<CrashPoint> crash_everywhere(const std::filesystem::path& dir, const SnapshotSync& sync,
                                         WalOptions options, Rng& rng) {
  const SkipSyncs skip;
  DiskStorage disk(dir, options);
  const std::vector<CrashPoint> points = crash_points(dir, [&] {
    if (sync.state) {
      disk.save(*sync.state);
    }
    disk.save_snapshot(sync.snapshot);
    disk.append(sync.appended);
    disk.sync();
  });
  for (std::size_t i = 0; i < points.size(); ++i) {
    SCOPED_TRACE("write point " + std::to_string(i));
    expect_usable(points[i].killed, sync, options);
    for (int trial = 0; trial < 3; ++trial) {
      expect_usable(lose_power(points[i], rng), sync, options);
    }
    if (testing::Test::HasFailure()) {
      break;
    }
  }
  return points;
}

void fill(const std::filesystem::path& dir, const std::vector<Entry>& log, WalOptions options) {
  DiskStorage disk(dir, options);
  disk.append(log);
  disk.sync();
}

TEST(DiskStorageCrash, InstalledSnapshotAheadOfTheLog) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 4096};
  fill(dir.path(), run(1, 1, 3), options);
  Rng rng(1);
  const SnapshotSync sync{.before = {.state = {}, .log = run(1, 1, 3), .snapshot = {}},
                          .state = HardState{.term = Term(2), .vote = std::nullopt},
                          .snapshot = snapshot_at(10, 2),
                          .kept = {},
                          .appended = run(2, 11, 13)};
  EXPECT_GT(crash_everywhere(dir.path(), sync, options, rng).size(), 8U);
}

TEST(DiskStorageCrash, LocalCompactionKeepsTheEntriesAfterIt) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 4096};
  fill(dir.path(), run(1, 1, 20), options);
  Rng rng(2);
  const SnapshotSync sync{.before = {.state = {}, .log = run(1, 1, 20), .snapshot = {}},
                          .state = {},
                          .snapshot = snapshot_at(12, 1),
                          .kept = run(1, 13, 20),
                          .appended = run(1, 21, 23)};
  EXPECT_GT(crash_everywhere(dir.path(), sync, options, rng).size(), 5U);
}

// The log reaches past the snapshot but holds other entries there, so none of it survives, and what
// the node appends next takes the place of entries the WAL still has.
TEST(DiskStorageCrash, InstalledSnapshotOverAConflictingLog) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 4096};
  fill(dir.path(), run(1, 1, 20), options);
  Rng rng(4);
  const SnapshotSync sync{.before = {.state = {}, .log = run(1, 1, 20), .snapshot = {}},
                          .state = {},
                          .snapshot = snapshot_at(12, 2),
                          .kept = {},
                          .appended = run(2, 13, 15)};
  EXPECT_GT(crash_everywhere(dir.path(), sync, options, rng).size(), 5U);
}

// The old segment is filled to every distance from its end, so the mark itself rolls, entries
// after it roll, and releasing the old segments is a crash point as well.
TEST(DiskStorageCrash, SegmentRollsAnywhereAroundTheMark) {
  const WalOptions options{.segment_bytes = 1024};
  Rng rng(3);
  std::size_t rolls = 0;
  std::size_t releases = 0;
  for (std::size_t size = 0; size <= 96; size += 8) {
    for (const std::uint64_t at : {8U, 12U, 40U}) {
      SCOPED_TRACE("tail " + std::to_string(size) + " snapshot " + std::to_string(at));
      const std::vector<Entry> log = concat(run(1, 1, 11), run(1, 12, 12, size));
      const TempDir dir;
      fill(dir.path(), log, options);
      const std::uint64_t next = std::max<std::uint64_t>(at, 12) + 1;
      const SnapshotSync sync{
          .before = {.state = {}, .log = log, .snapshot = {}},
          .state = {},
          .snapshot = snapshot_at(at, 1),
          .kept = {log.begin() + static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(at, 12)),
                   log.end()},
          .appended = run(1, next, next + 14, 72)};
      const std::vector<CrashPoint> points = crash_everywhere(dir.path(), sync, options, rng);
      for (std::size_t i = 1; i < points.size(); ++i) {
        rolls += points[i].killed.size() > points[i - 1].killed.size() ? 1U : 0U;
        releases += points[i].killed.size() < points[i - 1].killed.size() ? 1U : 0U;
      }
      if (HasFailure()) {
        return;
      }
    }
  }
  EXPECT_GT(rolls, 0U);
  EXPECT_GT(releases, 0U);
}

// What a crash between the two writes left behind before the mark was repaired on open: the node
// went on from the snapshot, so the WAL jumps from the old log to the entry after the snapshot.
class UnmarkedSnapshot : public ::testing::Test {
 protected:
  void install(std::uint64_t index, std::uint64_t term) const {
    const TempDir other;
    {
      DiskStorage storage(other.path());
      storage.save_snapshot(snapshot_at(index, term));
      storage.sync();
    }
    std::filesystem::copy_file(other.path() / "snapshot", dir_.path() / "snapshot",
                               std::filesystem::copy_options::overwrite_existing);
  }

  void expect_opens_with(const Snapshot& snapshot, std::vector<Entry> log) const {
    for (int reopen = 0; reopen < 3; ++reopen) {
      DiskStorage disk(dir_.path(), options_);
      expect_equal(disk.take_recovered(), {.state = {}, .log = log, .snapshot = snapshot});
      const std::uint64_t next = log.back().index.value() + 1;
      disk.append(run(3, next, next));
      disk.sync();
      log = concat(std::move(log), run(3, next, next));
    }
  }

  TempDir dir_;
  WalOptions options_{.segment_bytes = 1024};
};

TEST_F(UnmarkedSnapshot, OpensWithTheEntriesAfterTheSnapshot) {
  {
    Wal wal(dir_.path() / "wal", options_);
    wal.append(run(1, 1, 3));
    wal.append(run(2, 11, 14));
    wal.sync();
  }
  install(10, 2);
  expect_opens_with(snapshot_at(10, 2), run(2, 11, 14));
}

TEST_F(UnmarkedSnapshot, OpensAfterEarlierSegmentsWereReleased) {
  {
    Wal wal(dir_.path() / "wal", options_);
    wal.append(run(1, 1, 60));
    wal.mark_snapshot(Index(50), Term(1));
    wal.sync();
    ASSERT_GT(wal.stats().segments_removed, 0U);
    wal.append(run(2, 91, 94));
    wal.sync();
  }
  install(90, 2);
  expect_opens_with(snapshot_at(90, 2), run(2, 91, 94));
}

TEST_F(UnmarkedSnapshot, OpensAfterALaterCompaction) {
  {
    Wal wal(dir_.path() / "wal", options_);
    wal.append(run(1, 1, 3));
    wal.append(run(2, 11, 14));
    wal.mark_snapshot(Index(12), Term(2));
    wal.append(run(2, 15, 15));
    wal.sync();
  }
  install(12, 2);
  expect_opens_with(snapshot_at(12, 2), run(2, 13, 15));
}

// Entries missing above the snapshot are held by nothing else, so this must stay a refusal.
TEST_F(UnmarkedSnapshot, RefusesAGapTheSnapshotDoesNotCover) {
  {
    Wal wal(dir_.path() / "wal", options_);
    wal.append(run(1, 1, 3));
    wal.append(run(2, 12, 14));
    wal.sync();
  }
  install(10, 2);
  EXPECT_THROW(DiskStorage(dir_.path(), options_), std::runtime_error);
}

}  // namespace
}  // namespace rme::io
