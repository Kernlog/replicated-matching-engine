#include <fcntl.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "core/rng.hpp"
#include "io/fs.hpp"
#include "io/wal.hpp"
#include "tests/io/crash_points.hpp"
#include "tests/io/temp_dir.hpp"

namespace rme::io {
namespace {

using consensus::Entry;
using consensus::EntryType;
using consensus::Index;
using consensus::Term;

constexpr std::size_t kSector = 512;
// The default is 64 MB, and every open reads all of it.
constexpr WalOptions kSmall{.segment_bytes = std::uint64_t{1} << 16U};

std::vector<Entry> run(std::uint64_t term, std::uint64_t from, std::uint64_t to) {
  std::vector<Entry> out;
  for (std::uint64_t i = from; i <= to; ++i) {
    out.push_back(Entry{Term(term), Index(i), EntryType::kCommand,
                        std::vector<std::byte>(i % 61, static_cast<std::byte>(i | 1U))});
  }
  return out;
}

std::vector<Entry> concat(std::vector<Entry> a, const std::vector<Entry>& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

void write_bytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),  // NOLINT(*-reinterpret-cast)
            static_cast<std::streamsize>(bytes.size()));
}

struct Images {
  std::vector<std::byte> synced;
  std::vector<std::byte> full;
  std::uint64_t synced_end = 0;
  std::uint64_t full_end = 0;
};

// The segment after batch a is synced, and after batch b is written in full.
Images images(const std::vector<Entry>& a, const std::vector<Entry>& b, WalOptions options) {
  const MemoryDir dir;
  Images out;
  Wal wal(dir.path(), options);
  wal.append(a);
  wal.sync();
  out.synced = read_file(segment_path(dir.path(), 1));
  out.synced_end = wal.stats().bytes;
  wal.append(b);
  wal.sync();
  out.full = read_file(segment_path(dir.path(), 1));
  out.full_end = wal.stats().bytes;
  return out;
}

// After recovery the log is the synced batch plus whole records of the unsynced one, and appends
// that follow survive a second reopen without stale bytes coming back.
void expect_recovers(const std::vector<std::byte>& image, const std::vector<Entry>& a,
                     const std::vector<Entry>& b, WalOptions options) {
  const MemoryDir dir;
  write_bytes(segment_path(dir.path(), 1), image);
  std::size_t kept = 0;
  {
    Wal wal(dir.path(), options);
    const std::vector<Entry> entries = wal.take_entries();
    ASSERT_GE(entries.size(), a.size());
    kept = entries.size() - a.size();
    ASSERT_LE(kept, b.size());
    ASSERT_EQ(entries,
              concat(a, std::vector(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(kept))));
    wal.append(run(9, a.size() + kept + 1, a.size() + kept + 3));
    wal.sync();
  }
  Wal wal(dir.path(), options);
  const std::vector<Entry> prefix(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(kept));
  EXPECT_EQ(wal.take_entries(),
            concat(concat(a, prefix), run(9, a.size() + kept + 1, a.size() + kept + 3)));
}

TEST(WalCrash, CrashAfterEverySectorOfAnUnsyncedBatch) {
  const WalOptions options{.segment_bytes = 1U << 16U};
  const std::vector<Entry> a = run(1, 1, 30);
  const std::vector<Entry> b = run(2, 31, 150);
  const Images image = images(a, b, options);
  const std::uint64_t first = image.synced_end / kSector * kSector;
  for (std::uint64_t cut = first; cut <= image.full_end + kSector; cut += kSector) {
    std::vector<std::byte> crashed = image.synced;
    std::copy_n(image.full.begin() + static_cast<std::ptrdiff_t>(first), cut - first,
                crashed.begin() + static_cast<std::ptrdiff_t>(first));
    SCOPED_TRACE(cut);
    expect_recovers(crashed, a, b, options);
  }
}

TEST(WalCrash, CrashPersistingAnySubsetOfSectors) {
  const WalOptions options{.segment_bytes = 1U << 16U};
  const std::vector<Entry> a = run(1, 1, 30);
  const std::vector<Entry> b = run(2, 31, 150);
  const Images image = images(a, b, options);
  Rng rng(7);
  for (int trial = 0; trial < 200; ++trial) {
    std::vector<std::byte> crashed = image.synced;
    for (std::uint64_t at = image.synced_end / kSector * kSector; at < image.full_end;
         at += kSector) {
      if (rng.below(4) != 0) {
        std::copy_n(image.full.begin() + static_cast<std::ptrdiff_t>(at), kSector,
                    crashed.begin() + static_cast<std::ptrdiff_t>(at));
      }
    }
    SCOPED_TRACE(trial);
    expect_recovers(crashed, a, b, options);
  }
}

// Only a roll that did not sync the full segment first could leave this.
TEST(WalCrash, LostTailBeforeAPersistedNextSegmentIsRefused) {
  const TempDir dir;
  const WalOptions options{.segment_bytes = 4096};
  const std::vector<Entry> a = run(1, 1, 20);
  {
    Wal wal(dir.path(), options);
    wal.append(a);
    wal.sync();
    wal.append(run(1, 21, 200));
    wal.sync();
  }
  ASSERT_TRUE(std::filesystem::exists(segment_path(dir.path(), 3)));
  std::vector<std::byte> first = read_file(segment_path(dir.path(), 1));
  std::fill(first.begin() + 2048, first.end(), std::byte{0});
  write_bytes(segment_path(dir.path(), 1), first);
  EXPECT_THROW(Wal(dir.path(), options), std::runtime_error);
  EXPECT_TRUE(std::filesystem::exists(segment_path(dir.path(), 3)));
}

TEST(WalCrash, FlippedBitInSyncedDataFailsStop) {
  const TempDir dir;
  {
    Wal wal(dir.path(), kSmall);
    wal.append(run(1, 1, 50));
    wal.sync();
  }
  std::vector<std::byte> bytes = read_file(segment_path(dir.path(), 1));
  bytes[700] ^= std::byte{0x04};
  write_bytes(segment_path(dir.path(), 1), bytes);
  EXPECT_THROW(Wal(dir.path(), kSmall), std::runtime_error);
}

// A crash right after a roll leaves an empty segment. A later, smaller record would have fit in the
// segment before it, which replay reads as that segment having lost its tail.
TEST(WalCrash, CrashAnywhereInARollKeepsWhatIsSyncedAfterwards) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 1024};
  Rng rng(11);
  for (std::uint64_t held = 14; held <= 24; ++held) {
    const MemoryDir dir;
    Wal wal(dir.path(), options);
    wal.append(run(1, 1, held));
    wal.sync();
    const std::vector<Disk> points = crash_points(dir.path(), Disk::of(dir.path()), [&] {
      wal.append(run(1, held + 1, held + 20));
      wal.sync();
    });
    for (std::size_t i = 0; i < points.size(); ++i) {
      for (const Disk& disk : {points[i], points[i].power_loss(rng)}) {
        SCOPED_TRACE("held " + std::to_string(held) + " write point " + std::to_string(i));
        const MemoryDir crashed;
        disk.write_to(crashed.path());
        std::vector<Entry> expected;
        {
          Wal reopened(crashed.path(), options);
          expected = reopened.take_entries();
          ASSERT_GE(expected.size(), held);
          ASSERT_EQ(expected, run(1, 1, expected.size()));
          const Entry noop{Term(2), Index(expected.size() + 1), EntryType::kNoop, {}};
          expected.push_back(noop);
          reopened.append(std::vector{noop});
          reopened.sync();
        }
        Wal reopened(crashed.path(), options);
        ASSERT_EQ(reopened.take_entries(), expected);
      }
    }
  }
}

// The next segment's first record can be too large for the space a lost tail left, so its size does
// not show the loss. Records are whole sectors, or the lost one would be seen to be torn.
TEST(WalCrash, PowerLossDuringARollKeepsAWholePrefix) {
  const SkipSyncs skip;
  const WalOptions options{.segment_bytes = 4096};
  Rng rng(13);
  for (int trial = 0; trial < 100; ++trial) {
    SCOPED_TRACE(trial);
    std::vector<Entry> log;
    for (std::uint64_t i = 1; i <= 30; ++i) {
      log.push_back(Entry{Term(1), Index(i), EntryType::kCommand,
                          std::vector<std::byte>(rng.below(2) == 0 ? 480 : 2016, std::byte{1})});
    }
    const MemoryDir dir;
    Wal wal(dir.path(), options);
    wal.append(std::span(log).first(2));
    wal.sync();
    for (const Disk& point : crash_points(dir.path(), Disk::of(dir.path()), [&] {
           wal.append(std::span(log).subspan(2));
           wal.sync();
         })) {
      const MemoryDir crashed;
      point.power_loss(rng).write_to(crashed.path());
      std::unique_ptr<Wal> reopened;
      ASSERT_NO_THROW(reopened = std::make_unique<Wal>(crashed.path(), options));
      const std::vector<Entry> entries = reopened->take_entries();
      ASSERT_GE(entries.size(), 2U);
      ASSERT_LE(entries.size(), log.size());
      ASSERT_TRUE(std::equal(entries.begin(), entries.end(), log.begin()));
    }
  }
}

}  // namespace
}  // namespace rme::io
