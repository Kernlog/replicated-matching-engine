#include "io/disk_storage.hpp"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "codec/crc32c.hpp"
#include "core/rng.hpp"
#include "io/fs.hpp"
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

// The default is 64 MB, and every open reads all of it.
constexpr WalOptions kSmall{.segment_bytes = std::uint64_t{1} << 16U};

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

// Each kill must open as one of the two models, and the open that repairs it must be repeatable.
void expect_either(const std::vector<Disk>& points, const MemoryStorage& before,
                   const MemoryStorage& after) {
  for (const Disk& point : points) {
    const MemoryDir dir;
    point.write_to(dir.path());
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
    const MemoryDir dir;
    Rng rng(seed);
    MemoryStorage memory;
    std::optional<DiskStorage> disk(std::in_place, dir.path(), WalOptions{.segment_bytes = 8192});
    std::uint64_t term = 1;
    std::uint64_t base = 0;
    std::uint64_t last = 0;
    std::vector<std::uint64_t> terms{0};
    const auto save = [&](const HardState& state) {
      memory.save(state);
      disk->save(state);
    };
    save(HardState{.term = Term(term), .vote = {}});
    for (int step = 0; step < 300; ++step) {
      const std::uint64_t roll = rng.below(10);
      if (roll < 2) {
        term += rng.below(2);
        const HardState state{
            .term = Term(term),
            .vote = rng.below(2) == 0
                        ? std::nullopt
                        : std::optional(NodeId(static_cast<std::uint32_t>(1 + rng.below(3))))};
        save(state);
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
        if (!matches) {
          save(HardState{.term = Term(++term), .vote = {}});
        }
        const Snapshot snapshot{.index = Index(at),
                                .term = Term(matches ? terms[at] : term),
                                .data = std::vector<std::byte>(rng.below(64), std::byte{7})};
        memory.sync();
        disk->sync();
        const MemoryStorage before = memory;
        memory.save_snapshot(snapshot);
        memory.sync();
        const std::vector<Disk> points = crash_points(dir.path(), Disk::of(dir.path()), [&] {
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

// At least as new as any entry here, as a node's hard state always is.
const HardState kState{.term = Term(9), .vote = std::nullopt};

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
  return {
      .index = Index(index), .term = Term(term), .data = std::vector<std::byte>(900, std::byte{7})};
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

std::unique_ptr<DiskStorage> open(const std::filesystem::path& root, WalOptions options) {
  std::unique_ptr<DiskStorage> disk;
  EXPECT_NO_THROW(disk = std::make_unique<DiskStorage>(root / "data", options));
  return disk;
}

Durable reopened(const Disk& crashed, WalOptions options) {
  const MemoryDir root;
  crashed.write_to(root.path());
  const std::unique_ptr<DiskStorage> disk = open(root.path(), options);
  return disk ? disk->take_recovered() : Durable{};
}

// Opens a crashed directory, crashing that open at each of its own write points too, then appends
// to it. Whatever an open returned or a sync finished has to survive losing power right after.
void expect_usable(const Disk& crashed, const SnapshotSync& sync, WalOptions options) {
  const MemoryDir root;
  crashed.write_to(root.path());
  std::unique_ptr<DiskStorage> disk;
  const std::vector<Disk> opening =
      crash_points(root.path(), crashed, [&] { disk = open(root.path(), options); });
  ASSERT_NE(disk, nullptr);
  Durable found = disk->take_recovered();
  ASSERT_NO_FATAL_FAILURE(expect_before_or_after(found, sync));
  Rng rng(3);
  for (const Disk& point : opening) {
    expect_equal(reopened(point, options), found);
    ASSERT_NO_FATAL_FAILURE(expect_before_or_after(reopened(point.power_loss(rng), options), sync));
  }
  expect_equal(reopened(opening.back().worst_power_loss(), options), found);

  const std::uint64_t last = last_of(found);
  // A record this small fits wherever a larger one did not.
  const std::vector<Entry> more = run(9, last + 1, last + 2, 0);
  const std::vector<Disk> appending = crash_points(root.path(), opening.back(), [&] {
    disk->append(more);
    disk->sync();
  });
  found.log = concat(std::move(found.log), more);
  expect_equal(reopened(appending.back(), options), found);
  expect_equal(reopened(appending.back().worst_power_loss(), options), found);
}

std::vector<Disk> crash_everywhere(const std::filesystem::path& root, const SnapshotSync& sync,
                                   WalOptions options, Rng& rng) {
  const SkipSyncs skip;
  DiskStorage disk(root / "data", options);
  const std::vector<Disk> points = crash_points(root, Disk::of(root), [&] {
    if (sync.state) {
      disk.save(*sync.state);
    }
    disk.save_snapshot(sync.snapshot);
    disk.append(sync.appended);
    disk.sync();
  });
  for (std::size_t i = 0; i < points.size(); ++i) {
    SCOPED_TRACE("write point " + std::to_string(i));
    expect_usable(points[i], sync, options);
    expect_usable(points[i].power_loss(rng), sync, options);
    expect_usable(points[i].worst_power_loss(), sync, options);
    if (testing::Test::HasFailure()) {
      break;
    }
  }
  return points;
}

void fill(const std::filesystem::path& root, const std::vector<Entry>& log, WalOptions options) {
  DiskStorage disk(root / "data", options);
  disk.save(kState);
  disk.append(log);
  disk.sync();
}

TEST(DiskStorageCrash, InstalledSnapshotAheadOfTheLog) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 4096};
  fill(dir.path(), run(1, 1, 3), options);
  Rng rng(1);
  const SnapshotSync sync{.before = {.state = kState, .log = run(1, 1, 3), .snapshot = {}},
                          .state = HardState{.term = Term(10), .vote = std::nullopt},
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
  const SnapshotSync sync{.before = {.state = kState, .log = run(1, 1, 20), .snapshot = {}},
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
  const SnapshotSync sync{.before = {.state = kState, .log = run(1, 1, 20), .snapshot = {}},
                          .state = {},
                          .snapshot = snapshot_at(12, 2),
                          .kept = {},
                          .appended = run(2, 13, 15)};
  EXPECT_GT(crash_everywhere(dir.path(), sync, options, rng).size(), 5U);
}

// Nothing rolls after the mark here, so only the sync before the release makes it durable.
TEST(DiskStorageCrash, SegmentsOutliveAMarkThatIsNotSyncedYet) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  fill(dir.path(), run(1, 1, 40), options);
  Rng rng(5);
  const SnapshotSync sync{.before = {.state = kState, .log = run(1, 1, 40), .snapshot = {}},
                          .state = {},
                          .snapshot = snapshot_at(39, 1),
                          .kept = run(1, 40, 40),
                          .appended = {}};
  const std::vector<Disk> points = crash_everywhere(dir.path(), sync, options, rng);
  EXPECT_LT(points.back().segments(), points.front().segments());
}

// The old segment is filled to every distance from its end, so the mark itself rolls, entries
// after it roll, and releasing the old segments is a crash point as well.
TEST(DiskStorageCrash, SegmentRollsAnywhereAroundTheMark) {
  const WalOptions options{.segment_bytes = 1024};
  Rng rng(3);
  std::size_t rolls = 0;
  std::size_t releases = 0;
  for (std::size_t size = 0; size <= 96; size += 16) {
    for (const std::uint64_t at : {8U, 12U, 40U}) {
      SCOPED_TRACE("tail " + std::to_string(size) + " snapshot " + std::to_string(at));
      const std::vector<Entry> log = concat(run(1, 1, 11), run(1, 12, 12, size));
      const MemoryDir dir;
      fill(dir.path(), log, options);
      const std::uint64_t next = std::max<std::uint64_t>(at, 12) + 1;
      const SnapshotSync sync{
          .before = {.state = kState, .log = log, .snapshot = {}},
          .state = {},
          .snapshot = snapshot_at(at, 1),
          .kept = {log.begin() + static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(at, 12)),
                   log.end()},
          .appended = run(1, next, next + 14, 72)};
      const std::vector<Disk> points = crash_everywhere(dir.path(), sync, options, rng);
      for (std::size_t i = 1; i < points.size(); ++i) {
        rolls += points[i].segments() > points[i - 1].segments() ? 1U : 0U;
        releases += points[i].segments() < points[i - 1].segments() ? 1U : 0U;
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
      storage.save(kState);
      storage.save_snapshot(snapshot_at(index, term));
      storage.sync();
    }
    for (const char* const file : {"snapshot", "hard_state"}) {
      std::filesystem::copy_file(other.path() / file, dir_.path() / file,
                                 std::filesystem::copy_options::overwrite_existing);
    }
  }

  void expect_opens_with(const Snapshot& snapshot, std::vector<Entry> log) const {
    for (int reopen = 0; reopen < 3; ++reopen) {
      DiskStorage disk(dir_.path(), options_);
      expect_equal(disk.take_recovered(), {.state = kState, .log = log, .snapshot = snapshot});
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

// Opens a directory that must be refused, with advice on what to do about it.
void expect_refused(const std::filesystem::path& dir, WalOptions options,
                    const std::string& reason = "") {
  try {
    DiskStorage disk(dir, options);
    const Durable found = disk.take_recovered();
    ADD_FAILURE() << "opened with a log of " << found.log.size() << " entries";
  } catch (const std::runtime_error& error) {
    const std::string what = error.what();
    EXPECT_NE(what.find(reason), std::string::npos) << what;
    EXPECT_NE(what.find("start the node with --lost-state"), std::string::npos) << what;
    // Every other test here keeps its hard state current, so that it is refused for its own damage.
    EXPECT_EQ(what.find("hard_state") != std::string::npos, !reason.empty()) << what;
  }
}

std::vector<std::filesystem::path> segments_in(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> paths;
  for (const auto& item : std::filesystem::directory_iterator(dir / "wal")) {
    paths.push_back(item.path());
  }
  std::ranges::sort(paths);
  return paths;
}

// Killed between renaming the hard state and syncing its directory, the node finds its vote again
// and acts on it. A power loss after that must not give the vote back.
TEST(DiskStorageCrash, AVoteTheNodeActsOnOutlivesALaterPowerLoss) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 4096};
  const TempDir root;
  const HardState vote{.term = Term(5), .vote = NodeId(2)};
  DiskStorage disk(root.path() / "data", options);
  disk.save(HardState{.term = Term(4), .vote = {}});
  disk.sync();
  std::size_t unsynced_votes = 0;
  for (const Disk& point : crash_points(root.path(), Disk::of(root.path()), [&] {
         disk.save(vote);
         disk.sync();
       })) {
    if (reopened(point, options).state != vote ||
        reopened(point.worst_power_loss(), options).state == vote) {
      continue;
    }
    ++unsynced_votes;
    const TempDir again;
    point.write_to(again.path());
    const std::vector<Disk> opening =
        crash_points(again.path(), point, [&] { open(again.path(), options); });
    EXPECT_EQ(reopened(opening.back().worst_power_loss(), options).state, vote);
  }
  EXPECT_GT(unsynced_votes, 0U);
}

// A node rebuilding a lost disk is killed with entries written but not synced. The next open finds
// them, so recovery can finish without another WAL write and remove the marker that kept the node
// out of quorums. From then on it counts as holding those entries.
TEST(DiskStorageCrash, EntriesOutliveTheMarkerOfAFinishedRecovery) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 1024};
  const TempDir root;
  std::filesystem::create_directory(root.path() / "data");
  std::ofstream(root.path() / "data" / "LOST_STATE").flush();
  const std::vector<Entry> log = run(1, 1, 20);
  std::size_t unsynced = 0;
  for (const Disk& point : crash_points(root.path(), Disk::of(root.path()), [&] {
         DiskStorage disk(root.path() / "data", options);
         disk.save(kState);
         disk.append(log);
         disk.sync();
       })) {
    const TempDir again;
    point.write_to(again.path());
    const std::filesystem::path marker = again.path() / "data" / "LOST_STATE";
    Durable found;
    const std::vector<Disk> points = crash_points(again.path(), point, [&] {
      DiskStorage disk(again.path() / "data", options);
      found = disk.take_recovered();
      disk.sync();
      std::filesystem::remove(marker);
      sync_dir(marker.parent_path());
    });
    unsynced += found.log.size() > reopened(point.worst_power_loss(), options).log.size() ? 1U : 0U;
    EXPECT_EQ(reopened(points.back().worst_power_loss(), options).log, found.log);
  }
  EXPECT_GT(unsynced, 0U);
}

// The kernel reports a failed write once and keeps its pages as if they had reached the disk, so
// after a restart they read back and sync without an error. They still are not on the disk.
TEST(DiskStorageCrash, EntriesOfAFailedSyncAreWrittenAgainAfterARestart) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 4096};
  const TempDir root;
  fill(root.path(), run(1, 1, 5), options);
  DiskStorage disk(root.path() / "data", options);
  const Disk failed = crash_points(root.path(), Disk::of(root.path()), [&] {
                        const FailSync bad_disk(1);
                        disk.append(run(1, 6, 8));
                        EXPECT_THROW(disk.sync(), std::system_error);
                      }).back();
  EXPECT_EQ(reopened(failed.worst_power_loss(), options).log, run(1, 1, 5));

  const TempDir again;
  failed.write_to(again.path());
  Durable found;
  const std::vector<Disk> opening = crash_points(again.path(), failed, [&] {
    found = DiskStorage(again.path() / "data", options).take_recovered();
  });
  EXPECT_EQ(found.log, run(1, 1, 8));
  EXPECT_EQ(reopened(opening.back().worst_power_loss(), options).log, found.log);
}

// The zeroes over a torn tail can be lost the same way, which leaves old records on the disk right
// behind the new ones that the next life syncs.
TEST(DiskStorageCrash, TornTailWhoseZeroesFailedToSyncStaysGone) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 8192};
  const TempDir root;
  // Records of 64 bytes, so entry 65 starts a page. The unwritten sector ends the log at 32.
  fill(root.path(), run(1, 1, 100, 32), options);
  const std::filesystem::path segment = segment_path(root.path() / "data" / "wal", 1);
  const std::vector<char> zeros(512);
  std::fstream(segment, std::ios::in | std::ios::out | std::ios::binary)
      .seekp(2048)
      .write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
  ASSERT_EQ(reopened(Disk::of(root.path()), options).log, run(1, 1, 32, 32));

  for (int nth = 1; nth <= 6; ++nth) {
    SCOPED_TRACE(nth);
    const TempDir second;
    Disk::of(root.path()).write_to(second.path());
    const Disk failed = crash_points(second.path(), Disk::of(second.path()), [&] {
                          const FailSync bad_disk(nth);
                          try {
                            const DiskStorage disk(second.path() / "data", options);
                          } catch (const std::system_error& error) {
                            EXPECT_EQ(error.code(), std::errc::io_error);
                          }
                        }).back();
    const TempDir third;
    failed.write_to(third.path());
    const std::vector<Disk> points = crash_points(third.path(), failed, [&] {
      DiskStorage disk(third.path() / "data", options);
      disk.append(run(1, 33, 64, 32));
      disk.sync();
    });
    EXPECT_EQ(reopened(points.back().worst_power_loss(), options).log, run(1, 1, 64, 32));
  }
}

// Kills the very first open at each of its writes. What the next one syncs must outlive a power
// loss, along with every directory and file it is in.
TEST(DiskStorageCrash, TheFirstOpenMakesTheDirectoryItselfDurable) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 4096};
  const HardState vote{.term = Term(3), .vote = NodeId(1)};
  const TempDir root;
  for (const Disk& point : crash_points(root.path(), Disk::empty(), [&] {
         const DiskStorage disk(root.path() / "deep" / "data", options);
       })) {
    const TempDir again;
    point.write_to(again.path());
    const std::vector<Disk> points = crash_points(again.path(), point, [&] {
      DiskStorage disk(again.path() / "deep" / "data", options);
      disk.save(vote);
      disk.append(run(3, 1, 2));
      disk.sync();
    });
    const TempDir after;
    points.back().worst_power_loss().write_to(after.path());
    DiskStorage disk(after.path() / "deep" / "data", options);
    expect_equal(disk.take_recovered(), {.state = vote, .log = run(3, 1, 2), .snapshot = {}});
  }
}

// An operator may move a node by copying its directory, which syncs nothing.
TEST(DiskStorageCrash, OpenMakesACopiedDirectoryDurable) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 1024};
  const TempDir original;
  const HardState vote{.term = Term(3), .vote = NodeId(1)};
  {
    DiskStorage disk(original.path(), options);
    disk.save(vote);
    disk.append(run(1, 1, 30));
    disk.sync();
    disk.save_snapshot(snapshot_at(20, 1));
    disk.sync();
  }
  const TempDir root;
  const std::vector<Disk> points = crash_points(root.path(), Disk::empty(), [&] {
    std::filesystem::copy(original.path(), root.path() / "data",
                          std::filesystem::copy_options::recursive);
    const DiskStorage disk(root.path() / "data", options);
  });
  expect_equal(reopened(points.back().worst_power_loss(), options),
               {.state = vote, .log = run(1, 21, 30), .snapshot = snapshot_at(20, 1)});
}

// The second compaction releases the segment with the first one's entry while the first mark is
// still in a later segment, which happens whenever the log runs ahead of both.
TEST(DiskStorage, KeepsEntriesAfterAMarkWhoseOwnEntryWasReleased) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 1024};
  for (std::uint64_t last = 13; last <= 28; ++last) {
    for (std::uint64_t first = 1; first < last; ++first) {
      for (std::uint64_t second = first + 1; second <= last; ++second) {
        SCOPED_TRACE(std::to_string(last) + " entries, snapshots at " + std::to_string(first) +
                     " and " + std::to_string(second));
        const MemoryDir dir;
        {
          DiskStorage disk(dir.path(), options);
          disk.save(kState);
          disk.append(run(1, 1, last));
          disk.sync();
          for (const std::uint64_t at : {first, second}) {
            disk.save_snapshot(snapshot_at(at, 1));
            disk.sync();
          }
          disk.append(run(1, last + 1, last + 3));
          disk.sync();
        }
        DiskStorage disk(dir.path(), options);
        ASSERT_EQ(disk.take_recovered().log, run(1, second + 1, last + 3));
      }
    }
  }
}

// A snapshot over a conflicting log clears it even when an old mark in the same log can no longer
// be checked.
TEST(DiskStorage, AnInstalledSnapshotStillClearsTheLogAfterReleases) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  {
    DiskStorage disk(dir.path(), options);
    disk.save(kState);
    disk.append(run(1, 1, 40));
    disk.sync();
    for (const std::uint64_t at : {2U, 20U}) {
      disk.save_snapshot(snapshot_at(at, 1));
      disk.sync();
    }
    disk.save_snapshot(snapshot_at(30, 2));
    disk.append(run(2, 31, 33));
    disk.sync();
  }
  DiskStorage disk(dir.path(), options);
  EXPECT_EQ(disk.take_recovered().log, run(2, 31, 33));
}

TEST(DiskStorage, RefusesAMissingSegment) {
  const WalOptions options{.segment_bytes = 1024};
  for (std::size_t missing = 0; missing < 4; ++missing) {
    SCOPED_TRACE(missing);
    const TempDir dir;
    fill(dir.path(), concat(run(1, 1, 30, 72), run(1, 31, 60, 8)), options);
    const std::vector<std::filesystem::path> segments = segments_in(dir.path() / "data");
    ASSERT_EQ(segments.size(), 5U);
    std::filesystem::remove(segments[missing]);
    expect_refused(dir.path() / "data", options);
    EXPECT_EQ(segments_in(dir.path() / "data").size(), segments.size() - 1);
  }
}

// The missing segment replaced 5 to 12 twice, so the ones around it look like one log.
TEST(DiskStorage, RefusesAMissingSegmentThatLeavesNoGap) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  {
    DiskStorage disk(dir.path(), options);
    disk.save(kState);
    for (const std::vector<Entry>& entries :
         {run(1, 1, 12), run(2, 5, 12), run(3, 9, 12), run(3, 13, 14)}) {
      disk.append(entries);
      disk.sync();
    }
  }
  ASSERT_EQ(segments_in(dir.path()).size(), 3U);
  std::filesystem::remove(segments_in(dir.path()).at(1));
  expect_refused(dir.path(), options);
}

TEST(DiskStorage, RefusesAnEmptySegmentThatWasNotTheFirst) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  {
    Wal wal(dir.path() / "wal", options);
    wal.append(run(1, 1, 3));
    wal.sync();
  }
  std::filesystem::remove(segment_path(dir.path() / "wal", 1));
  std::ofstream(segment_path(dir.path() / "wal", 2)).flush();
  std::filesystem::resize_file(segment_path(dir.path() / "wal", 2), options.segment_bytes);
  expect_refused(dir.path(), options);
}

// The first segment left after a release holds the snapshot's own entry and some after it.
TEST(DiskStorage, RefusesALogThatStartsAfterItsSnapshotMark) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  {
    DiskStorage disk(dir.path(), options);
    disk.save(kState);
    disk.append(run(1, 1, 60));
    disk.sync();
    disk.save_snapshot(snapshot_at(40, 1));
    disk.append(run(1, 61, 70));
    disk.sync();
  }
  const std::vector<std::filesystem::path> segments = segments_in(dir.path());
  ASSERT_NE(segments.front(), segment_path(dir.path() / "wal", 1));
  std::filesystem::remove(segments.front());
  expect_refused(dir.path(), options);
}

TEST(DiskStorage, RefusesADirectoryThatLostItsWholeLog) {
  const TempDir dir;
  {
    DiskStorage disk(dir.path(), kSmall);
    disk.save(HardState{.term = Term(2), .vote = {}});
    disk.append(run(2, 1, 3));
    disk.sync();
  }
  std::filesystem::remove_all(dir.path() / "wal");
  expect_refused(dir.path(), kSmall);
}

// A node that lost its newer hard state, or got an old one back, may have voted in a term it no
// longer knows of. The log shows it whenever a record of that term was ever written.
TEST(DiskStorage, RefusesAHardStateOlderThanTheLog) {
  const TempDir dir;
  const std::filesystem::path file = dir.path() / "hard_state";
  const std::filesystem::path old = dir.path() / "old_state";
  const HardState vote{.term = Term(5), .vote = NodeId(2)};
  {
    DiskStorage disk(dir.path(), kSmall);
    disk.save(HardState{.term = Term(4), .vote = NodeId(1)});
    disk.append(run(4, 1, 3));
    disk.sync();
    std::filesystem::copy_file(file, old);
    disk.save(vote);
    disk.append(run(5, 4, 4));
    disk.sync();
  }
  EXPECT_EQ(DiskStorage(dir.path(), kSmall).take_recovered().state, vote);
  std::filesystem::rename(old, file);
  expect_refused(dir.path(), kSmall, "hard_state is at term 4 but the log reached term 5");
  std::filesystem::remove(file);
  expect_refused(dir.path(), kSmall, "hard_state is at term 0 but the log reached term 5");
}

// The newest term may be left only in a snapshot, its mark, or an entry that was replaced since.
TEST(DiskStorage, RefusesAHardStateOlderThanWhatTheLogDropped) {
  for (const bool compacted : {true, false}) {
    SCOPED_TRACE(compacted);
    const TempDir dir;
    {
      DiskStorage disk(dir.path(), kSmall);
      disk.save(HardState{.term = Term(5), .vote = NodeId(2)});
      disk.append(run(4, 1, 3));
      disk.append(run(5, 3, 3));
      disk.sync();
      if (compacted) {
        disk.save_snapshot(snapshot_at(3, 5));
      } else {
        disk.append(run(4, 3, 3));
      }
      disk.sync();
    }
    std::filesystem::remove(dir.path() / "hard_state");
    expect_refused(dir.path(), kSmall, "hard_state is at term 0 but the log reached term 5");
  }
}

TEST(DiskStorage, RefusesAHardStateOlderThanAnUnmarkedSnapshot) {
  const TempDir dir;
  fill(dir.path(), run(4, 1, 3), kSmall);
  const TempDir other;
  {
    DiskStorage disk(other.path(), kSmall);
    disk.save(HardState{.term = Term(10), .vote = {}});
    disk.save_snapshot(snapshot_at(8, 10));
    disk.sync();
  }
  std::filesystem::copy_file(other.path() / "snapshot", dir.path() / "data" / "snapshot");
  expect_refused(dir.path() / "data", kSmall,
                 "hard_state is at term 9 but the log reached term 10");
}

// A segment is synced whole before the next one exists, so no crash can take any part of it back.
// The last record here replaced entry 19, so without it the log still looks whole, and the next
// record is too large for the space it frees.
TEST(DiskStorage, RefusesAnUnwrittenSectorInAFullSegment) {
  const WalOptions options{.segment_bytes = 2048};
  const std::vector<char> zeros(512);
  for (std::size_t sector = 0; sector < 4; ++sector) {
    SCOPED_TRACE(sector);
    const TempDir dir;
    {
      DiskStorage disk(dir.path(), options);
      disk.save(kState);
      for (const std::vector<Entry>& entries :
           {run(1, 1, 19), run(2, 19, 19), run(2, 20, 21, 1000)}) {
        disk.append(entries);
        disk.sync();
      }
    }
    std::fstream(segments_in(dir.path()).front(), std::ios::in | std::ios::out | std::ios::binary)
        .seekp(static_cast<std::streamoff>(sector * zeros.size()))
        .write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    expect_refused(dir.path(), options);
  }
}

void zero_sector(const std::filesystem::path& segment, std::uint64_t sector) {
  const std::vector<char> zeros(512);
  std::fstream(segment, std::ios::in | std::ios::out | std::ios::binary)
      .seekp(static_cast<std::streamoff>(sector * zeros.size()))
      .write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
}

// The last record tells what was synced before it was written. Only the last batch has nothing
// after it to tell, so there damage still reads as a torn write.
TEST(DiskStorage, RefusesAnUnwrittenSectorInTheSyncedPartOfTheLastSegment) {
  const WalOptions options{.segment_bytes = 8192};
  for (std::uint64_t sector = 0; sector < 6; ++sector) {
    SCOPED_TRACE(sector);
    const TempDir dir;
    {
      DiskStorage disk(dir.path(), options);
      disk.save(HardState{.term = Term(1), .vote = {}});
      for (std::uint64_t index = 1; index <= 40; ++index) {
        disk.append(run(1, index, index));
        disk.sync();
      }
    }
    zero_sector(segments_in(dir.path()).at(0), sector);
    expect_refused(dir.path(), options);
  }
  const TempDir dir;
  fill(dir.path(), run(1, 1, 40), options);
  zero_sector(segments_in(dir.path() / "data").at(0), 4);
  DiskStorage disk(dir.path() / "data", options);
  EXPECT_EQ(disk.take_recovered().log, run(1, 1, 25));
}

// A last segment without a whole first record is what a crash in a roll leaves, unless it holds
// records written after its start was synced.
TEST(DiskStorage, RefusesALastSegmentThatLostItsSyncedStart) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 2048};
  {
    DiskStorage disk(dir.path(), options);
    disk.save(HardState{.term = Term(1), .vote = {}});
    disk.append(run(1, 1, 30));
    disk.sync();
    disk.append(run(1, 31, 40));
    disk.sync();
  }
  ASSERT_EQ(segments_in(dir.path()).size(), 2U);
  zero_sector(segments_in(dir.path()).at(1), 0);
  expect_refused(dir.path(), options);
  EXPECT_EQ(segments_in(dir.path()).size(), 2U);
}

// Records written before they said what was synced have a zero there. They open as they always did,
// torn tail included, and records added to the same segment vouch for them from then on.
TEST(DiskStorage, OpensALogWhoseRecordsDoNotSayWhatWasSynced) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 8192};
  {
    DiskStorage disk(dir.path(), options);
    disk.save(HardState{.term = Term(1), .vote = {}});
    for (std::uint64_t index = 1; index <= 30; ++index) {
      disk.append(run(1, index, index));
      disk.sync();
    }
  }
  const std::filesystem::path segment = segments_in(dir.path()).at(0);
  std::vector<std::byte> bytes = read_file(segment);
  constexpr std::size_t kRecord = sizeof(RecordHeader) + 48;
  for (std::size_t at = 0; at < 30 * kRecord; at += kRecord) {
    RecordHeader header;
    std::memcpy(&header, &bytes[at], sizeof header);
    EXPECT_EQ(header.synced, at);
    header.synced = 0;
    header.crc = 0;
    const auto body = std::span(bytes).subspan(at + sizeof header, header.length);
    header.crc = codec::crc32c(body, codec::crc32c(std::as_bytes(std::span(&header, 1))));
    std::memcpy(&bytes[at], &header, sizeof header);
  }
  std::ofstream(segment, std::ios::binary)
      .write(reinterpret_cast<const char*>(bytes.data()),  // NOLINT(*-reinterpret-cast)
             static_cast<std::streamsize>(bytes.size()));
  zero_sector(segment, 4);
  {
    DiskStorage disk(dir.path(), options);
    EXPECT_EQ(disk.take_recovered().log, run(1, 1, 25));
    disk.append(run(1, 26, 40));
    disk.sync();
  }
  EXPECT_EQ(DiskStorage(dir.path(), options).take_recovered().log, run(1, 1, 40));
  zero_sector(segment, 0);
  expect_refused(dir.path(), options);
}

// What opening without the mark used to leave when the old log reached past the snapshot.
TEST_F(UnmarkedSnapshot, RefusesEntriesThatMayFollowTheSnapshot) {
  for (const std::uint64_t term : {2U, 3U}) {
    SCOPED_TRACE(term);
    const TempDir dir;
    {
      Wal wal(dir.path() / "wal", options_);
      wal.append(run(1, 1, 20));
      wal.append(run(term, 13, 15));
      wal.sync();
    }
    install(12, 2);
    for (const char* const file : {"snapshot", "hard_state"}) {
      std::filesystem::copy_file(dir_.path() / file, dir.path() / file);
    }
    expect_refused(dir.path(), options_);
  }
}

// What a crash right after a roll used to leave once the node went on: a segment whose first record
// would have fit in the one before.
TEST(DiskStorage, RefusesASegmentThatNeedNotHaveBeenStarted) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 1024};
  const TempDir other;
  {
    Wal first(dir.path() / "wal", options);
    first.append(run(1, 1, 12));
    first.sync();
    Wal second(other.path() / "wal", options);
    second.append(run(2, 13, 14, 0));
    second.sync();
  }
  std::filesystem::copy_file(segment_path(other.path() / "wal", 1),
                             segment_path(dir.path() / "wal", 2));
  fill(other.path(), {}, options);
  std::filesystem::copy_file(other.path() / "data" / "hard_state", dir.path() / "hard_state");
  expect_refused(dir.path(), options);
}

TEST(DiskStorage, KeepsEveryEntryWhenTheSegmentSizeChanges) {
  const TempDir dir;
  std::uint64_t last = 0;
  for (const std::uint64_t bytes : {4096U, 1024U, 2048U, 8192U, 1024U}) {
    SCOPED_TRACE(bytes);
    DiskStorage disk(dir.path(), {.segment_bytes = bytes});
    EXPECT_EQ(disk.take_recovered().log, run(1, 1, last));
    disk.save(kState);
    disk.append(run(1, last + 1, last + 30));
    disk.sync();
    last += 30;
  }
  DiskStorage disk(dir.path(), {.segment_bytes = 1024});
  EXPECT_EQ(disk.take_recovered().log, run(1, 1, last));
}

void expect_in_use(const std::filesystem::path& dir) {
  try {
    const DiskStorage disk(dir);
    ADD_FAILURE() << "opened a directory that is in use";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string(error.what()).find("is in use by another process"), std::string::npos)
        << error.what();
  }
}

TEST(DiskStorage, RefusesADirectoryThatIsOpen) {
  const TempDir dir;
  {
    DiskStorage disk(dir.path(), kSmall);
    disk.save(HardState{.term = Term(1), .vote = {}});
    disk.append(run(1, 1, 5));
    disk.sync();
    expect_in_use(dir.path());
    disk.append(run(1, 6, 9));
    disk.sync();
    expect_in_use(dir.path());
  }
  EXPECT_EQ(DiskStorage(dir.path(), kSmall).take_recovered().log, run(1, 1, 9));
}

TEST(DiskStorage, AKilledOwnerLeavesItsDirectoryFree) {
  const TempDir dir;
  std::array<int, 2> ready{};
  ASSERT_EQ(::pipe(ready.data()), 0);
  const pid_t owner = ::fork();
  if (owner == 0) {
    const DiskStorage disk(dir.path(), kSmall);
    const char byte = 1;
    if (::write(ready[1], &byte, 1) == 1) {
      ::pause();
    }
    ::_exit(1);
  }
  ASSERT_GT(owner, 0);
  char byte = 0;
  EXPECT_EQ(::read(ready[0], &byte, 1), 1);
  expect_in_use(dir.path());
  EXPECT_EQ(::kill(owner, SIGKILL), 0);
  int status = 0;
  EXPECT_EQ(::waitpid(owner, &status, 0), owner);
  EXPECT_TRUE(WIFSIGNALED(status));
  EXPECT_NO_THROW(DiskStorage(dir.path(), kSmall));
  ::close(ready[0]);
  ::close(ready[1]);
}

// An operator may let the node use its own directory without letting it list the one above.
TEST(DiskStorage, OpensUnderAParentItMayNotRead) {
  if (::geteuid() == 0) {
    GTEST_SKIP() << "root may read every directory";
  }
  const TempDir parent;
  const std::filesystem::path dir = parent.path() / "node";
  std::filesystem::create_directory(dir);
  using std::filesystem::perms;
  std::filesystem::permissions(parent.path(), perms::owner_exec);
  {
    DiskStorage disk(dir, kSmall);
    disk.save(kState);
    disk.append(run(1, 1, 3));
    disk.sync();
  }
  EXPECT_EQ(DiskStorage(dir, kSmall).take_recovered().log, run(1, 1, 3));
  std::filesystem::permissions(parent.path(), perms::owner_all);
}

}  // namespace
}  // namespace rme::io
