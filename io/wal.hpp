#pragma once

#include <sys/uio.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "consensus/types.hpp"
#include "log/command_log.hpp"

namespace rme::io {

enum class RecordKind : std::uint8_t { kEntry = 1, kSnapshot = 2 };

struct RecordHeader {
  std::uint32_t length = 0;
  std::uint32_t crc = 0;
  std::uint64_t term = 0;
  std::uint64_t index = 0;
  RecordKind kind = RecordKind::kEntry;
  consensus::EntryType entry_type = consensus::EntryType::kNoop;
  std::uint16_t reserved = 0;
  // How much of the segment was already durable when this was written. Zero in older records.
  std::uint32_t synced = 0;
};

static_assert(sizeof(RecordHeader) == 32);
static_assert(std::has_unique_object_representations_v<RecordHeader>);

// Stops the open of a directory that is not what a crash can leave behind. Going on would mean
// dropping entries that may have been synced, which only a rebuild of the node makes safe.
[[noreturn]] void refuse_damaged(const std::string& what);

struct WalOptions {
  std::uint64_t segment_bytes = std::uint64_t{64} << 20U;
};

struct WalStats {
  std::uint64_t writes = 0;
  std::uint64_t syncs = 0;
  std::uint64_t bytes = 0;
  std::uint64_t segments_removed = 0;
  // Writes of zeros past the end of the log.
  std::uint64_t writes_ahead = 0;
};

// Write-ahead log of Raft entries in preallocated segment files. A record whose index is at or
// below the last one replaces that suffix, so truncation is an append. A snapshot mark drops the
// prefix it covers, and the rest too unless the log holds the mark's index at the mark's term.
class Wal {
 public:
  // Entries at or below covered are held by a snapshot, so the log may be missing them.
  Wal(std::filesystem::path dir, WalOptions options = {},
      consensus::Index covered = consensus::Index(0));

  // The entries after the last snapshot mark, as the log held them when opened.
  [[nodiscard]] std::vector<consensus::Entry> take_entries() noexcept {
    return std::move(entries_);
  }
  [[nodiscard]] consensus::Index mark_index() const noexcept { return mark_index_; }
  [[nodiscard]] consensus::Term mark_term() const noexcept { return mark_term_; }
  // The newest term of any record found on open, replaced and compacted ones included.
  [[nodiscard]] consensus::Term newest_term() const noexcept { return newest_term_; }

  void append(std::span<const consensus::Entry> entries);
  void mark_snapshot(consensus::Index index, consensus::Term term);
  // Makes every earlier append and mark durable.
  void sync();

  [[nodiscard]] const WalStats& stats() const noexcept { return stats_; }
  // Bytes cleared past the last intact record when the log was opened.
  [[nodiscard]] std::uint64_t truncated() const noexcept { return truncated_; }
  [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }

 private:
  void replay();
  // Returns where the intact records end.
  std::uint64_t replay_segment(const std::filesystem::path& path, std::span<const std::byte> data);
  void apply(const RecordHeader& header, std::span<const std::byte> body);
  void stage(const RecordHeader& header, std::span<const std::byte> body);
  void flush();
  void write_ahead();
  void roll();
  void release();
  log::File& current() noexcept;

  std::filesystem::path dir_;
  WalOptions options_;
  consensus::Index covered_;
  std::optional<log::File> current_;
  std::uint64_t sequence_ = 0;
  // Closed segments, oldest first, with the highest entry index each holds.
  struct Closed {
    std::uint64_t sequence = 0;
    std::uint64_t last_index = 0;
  };
  std::vector<Closed> closed_;
  std::uint64_t last_index_ = 0;
  std::uint64_t mark_sequence_ = 0;
  // The first segment was released, so replay starts partway through the history.
  bool released_ = false;
  std::uint64_t offset_ = 0;
  std::uint64_t capacity_ = 0;
  // The segment's blocks before this were written, not only preallocated.
  std::uint64_t written_ = 0;
  std::uint64_t synced_ = 0;
  std::uint64_t staged_bytes_ = 0;
  std::vector<RecordHeader> headers_;
  std::vector<iovec> iov_;
  std::vector<consensus::Entry> entries_;
  consensus::Index mark_index_;
  consensus::Term mark_term_;
  consensus::Term newest_term_;
  WalStats stats_;
  std::uint64_t truncated_ = 0;
};

[[nodiscard]] std::filesystem::path segment_path(const std::filesystem::path& dir,
                                                 std::uint64_t sequence);

}  // namespace rme::io
