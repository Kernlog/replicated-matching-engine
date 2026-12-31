#include "io/wal.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#include "codec/crc32c.hpp"
#include "core/assert.hpp"
#include "io/frame.hpp"
#include "io/fs.hpp"

namespace rme::io {

namespace {

constexpr std::size_t kMaxStaged = 512;
constexpr std::array<std::byte, 8> kZeros{};
constexpr std::uint64_t kBlock = 4096;
constexpr std::array<std::byte, std::size_t{256} << 10U> kAhead{};
constexpr std::string_view kSuffix = ".wal";

std::uint32_t record_crc(RecordHeader header, std::span<const std::byte> body) noexcept {
  header.crc = 0;
  return codec::crc32c(body, codec::crc32c(std::as_bytes(std::span(&header, 1))));
}

RecordHeader make_header(RecordKind kind, consensus::Term term, consensus::Index index,
                         consensus::EntryType type, std::size_t length) noexcept {
  RecordHeader header;
  header.length = static_cast<std::uint32_t>(length);
  header.term = term.value();
  header.index = index.value();
  header.kind = kind;
  header.entry_type = type;
  return header;
}

constexpr std::uint64_t record_bytes(std::size_t length) noexcept {
  return sizeof(RecordHeader) + padded(length);
}

constexpr std::size_t kSector = 512;

bool all_zero(std::span<const std::byte> bytes) noexcept {
  return std::ranges::all_of(bytes, [](std::byte b) { return b == std::byte{0}; });
}

// True when some sector the record overlaps still holds only zeros over the record's bytes.
bool has_unwritten_sector(std::span<const std::byte> record, std::uint64_t offset) noexcept {
  std::uint64_t at = 0;
  while (at < record.size()) {
    const std::uint64_t sector_end = ((offset + at) / kSector + 1) * kSector - offset;
    const std::uint64_t until = std::min<std::uint64_t>(sector_end, record.size());
    if (all_zero(record.subspan(at, until - at))) {
      return true;
    }
    at = until;
  }
  return false;
}

// A segment ends early only when the next record did not fit.
bool next_would_fit(const std::filesystem::path& next, std::uint64_t space) {
  const log::File file(next, O_RDONLY);
  RecordHeader header;
  if (::pread(file.fd(), &header, sizeof header, 0) != static_cast<ssize_t>(sizeof header)) {
    return false;
  }
  return !all_zero(std::as_bytes(std::span(&header, 1))) && record_bytes(header.length) <= space;
}

// Writes a whole segment over itself. After a failed fsync the kernel keeps the pages that never
// reached the disk as if they had, so a later fsync succeeds without writing them.
void write_over(const std::filesystem::path& path, std::vector<std::byte>& data) {
  const log::File file(path, O_RDWR);
  std::array<iovec, 1> iov{{{data.data(), data.size()}}};
  pwritev_all(file.fd(), iov, 0);
  sync_file(file.fd());
}

std::uint64_t sequence_of(const std::filesystem::path& segment) {
  return std::stoull(segment.stem().string());
}

// Every segment in order. Segments are only ever added at the end and released from the front, so a
// missing one is damage, and which entries it held is unknown.
std::vector<std::filesystem::path> list_segments(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> paths;
  for (const auto& item : std::filesystem::directory_iterator(dir)) {
    if (item.path().extension() == kSuffix) {
      paths.push_back(item.path());
    }
  }
  std::ranges::sort(paths);
  for (std::size_t i = 1; i < paths.size(); ++i) {
    if (sequence_of(paths[i]) != sequence_of(paths[i - 1]) + 1) {
      refuse_damaged("wal segment missing before " + paths[i].string());
    }
  }
  return paths;
}

struct Record {
  RecordHeader header;
  std::span<const std::byte> body;
};

// The record at offset, or nothing where the intact ones end: at zeros, or at a torn write, which
// still has an unwritten (zero) sector. Anything else that fails its CRC is corruption.
std::optional<Record> record_at(const std::filesystem::path& path, std::span<const std::byte> data,
                                std::uint64_t offset) {
  if (offset + sizeof(RecordHeader) > data.size()) {
    return std::nullopt;
  }
  const auto head = data.subspan(offset, sizeof(RecordHeader));
  if (all_zero(head)) {
    return std::nullopt;
  }
  RecordHeader header;
  std::memcpy(&header, head.data(), sizeof header);
  const bool known = header.kind == RecordKind::kEntry || header.kind == RecordKind::kSnapshot;
  const std::uint64_t size = std::min(record_bytes(header.length), data.size() - offset);
  const auto record = data.subspan(offset, size);
  if (known && size == record_bytes(header.length)) {
    const auto body = record.subspan(sizeof header, header.length);
    if (record_crc(header, body) == header.crc) {
      return Record{.header = header, .body = body};
    }
  }
  if (!has_unwritten_sector(record, offset)) {
    refuse_damaged("corrupt wal record in " + path.string() + " at " + std::to_string(offset));
  }
  return std::nullopt;
}

// The tail past end is dropped as a write that a crash tore. That is wrong if a record in it was
// written after end had been synced: then this is damage, and what it took may have been acted on.
// Longer records than a node writes are passed over, to bound what a hostile tail can cost. Up to
// 0.1.1 an option let entries grow past that, so in a log from then this can miss damage.
void check_unsynced(const std::filesystem::path& path, std::span<const std::byte> data,
                    std::uint64_t end) {
  for (std::uint64_t at = end; at + sizeof(RecordHeader) <= data.size(); at += kZeros.size()) {
    RecordHeader header;
    std::memcpy(&header, data.subspan(at).data(), sizeof header);
    if (header.synced <= end || header.synced > at || header.length > consensus::kMaxEntryBytes ||
        record_bytes(header.length) > data.size() - at) {
      continue;
    }
    if (record_crc(header, data.subspan(at + sizeof header, header.length)) == header.crc) {
      refuse_damaged("wal segment " + path.string() + " is damaged at " + std::to_string(end) +
                     ", which was synced");
    }
  }
}

}  // namespace

void refuse_damaged(const std::string& what) {
  throw std::runtime_error(
      what +
      "; synced entries may be missing, so clear this data directory and start "
      "the node with --lost-state");
}

std::filesystem::path segment_path(const std::filesystem::path& dir, std::uint64_t sequence) {
  std::string name = std::to_string(sequence);
  name.insert(0, 20 - std::min<std::size_t>(20, name.size()), '0');
  return dir / (name + std::string(kSuffix));
}

Wal::Wal(std::filesystem::path dir, WalOptions options, consensus::Index covered)
    : dir_(std::move(dir)), options_(options), covered_(covered) {
  headers_.reserve(kMaxStaged);
  iov_.reserve(3 * kMaxStaged);
  create_directories_durably(dir_);
  replay();
  if (!current_) {
    roll();
  }
}

void Wal::replay() {
  std::vector<std::filesystem::path> paths = list_segments(dir_);
  // A killed process can leave its last writes in the page cache alone. Raft takes everything read
  // here for durable, so it is made durable before it is read.
  for (const std::filesystem::path& path : paths) {
    sync_file(log::File(path, O_RDONLY).fd());
  }
  sync_dir(dir_);
  released_ = !paths.empty() && sequence_of(paths.front()) > 1;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    const bool last = i + 1 == paths.size();
    std::vector<std::byte> data = read_file(paths[i]);
    if (i != 0) {
      // A crash right after a roll leaves a segment without a whole record. The next record may be
      // smaller than the one that caused the roll and belong in the segment before.
      if (last && !record_at(paths[i], data, 0)) {
        check_unsynced(paths[i], data, 0);
        std::filesystem::remove(paths[i]);
        sync_dir(dir_);
        paths.pop_back();
        break;
      }
      closed_.push_back({.sequence = sequence_, .last_index = last_index_});
    }
    sequence_ = sequence_of(paths[i]);
    last_index_ = 0;
    offset_ = replay_segment(paths[i], data);
    const auto rest = std::span(data).subspan(offset_);
    const bool torn = !all_zero(rest);
    // Only the last segment can end in a torn write, since a full one is synced before the next is
    // created. What follows the damage here may have been synced, so it is not dropped.
    if (!last && (torn || next_would_fit(paths[i + 1], rest.size()))) {
      refuse_damaged("wal segment " + paths[i].string() + " lost its tail");
    }
    if (torn) {
      check_unsynced(paths[i], data, offset_);
      // Unsynced, so dropped, and zeroed so that later appends cannot run into stale bytes.
      truncated_ += rest.size();
      std::ranges::fill(rest, std::byte{0});
    }
    if (last && !data.empty()) {
      write_over(paths[i], data);
    }
  }
  if ((released_ && mark_index_ == consensus::Index(0)) ||
      (!entries_.empty() &&
       entries_.front().index > std::max(mark_index_, covered_) + consensus::Index(1))) {
    refuse_damaged("wal in " + dir_.string() + " does not continue its snapshot mark at " +
                   std::to_string(mark_index_.value()));
  }
  if (!paths.empty()) {
    synced_ = offset_;
    current_.emplace(paths.back(), O_RDWR);
    capacity_ = std::filesystem::file_size(paths.back());
    written_ = capacity_;
    if (capacity_ < options_.segment_bytes) {
      capacity_ = options_.segment_bytes;
      preallocate(current_->fd(), capacity_);
      sync_file(current_->fd());
    }
  }
}

std::uint64_t Wal::replay_segment(const std::filesystem::path& path,
                                  std::span<const std::byte> data) {
  std::uint64_t offset = 0;
  while (const std::optional<Record> record = record_at(path, data, offset)) {
    apply(record->header, record->body);
    offset += record_bytes(record->header.length);
  }
  return offset;
}

void Wal::apply(const RecordHeader& header, std::span<const std::byte> body) {
  const consensus::Index index(header.index);
  const consensus::Term term(header.term);
  newest_term_ = std::max(newest_term_, term);
  const consensus::Index first =
      entries_.empty() ? mark_index_ + consensus::Index(1) : entries_.front().index;
  if (header.kind == RecordKind::kSnapshot) {
    mark_sequence_ = sequence_;
    const bool held = !entries_.empty() && first <= index && index <= entries_.back().index &&
                      entries_[(index - first).value()].term == term;
    if (held) {
      entries_.erase(entries_.begin(),
                     entries_.begin() + static_cast<std::ptrdiff_t>((index - first).value() + 1));
    } else if (!released_ || index >= first) {
      entries_.clear();
    }
    // Otherwise the mark's own entry went with a released segment, so nothing here tells whether
    // the log held it. That happens only to marks older than the latest, whose entry is kept, and
    // if the log did not hold this one, the next entry or mark replaces what is left.
    mark_index_ = index;
    mark_term_ = term;
    return;
  }
  const bool started = !entries_.empty() || mark_index_ != consensus::Index(0);
  if (started) {
    const consensus::Index last = entries_.empty() ? mark_index_ : entries_.back().index;
    // Once early segments are released, a kept segment can open with records that follow entries
    // released with them; a later mark covers every such entry, so the gap starts the log over.
    // Whatever a snapshot covers may be missing too.
    const bool gap = index > last + consensus::Index(1);
    const bool harmless = released_ || index <= covered_ + consensus::Index(1);
    if (index <= mark_index_ || (gap && !harmless)) {
      refuse_damaged("wal entry " + std::to_string(index.value()) + " after " +
                     std::to_string(last.value()));
    }
    entries_.resize(gap || index < first ? 0 : (index - first).value());
  }
  last_index_ = std::max(last_index_, index.value());
  entries_.push_back(consensus::Entry{
      .term = term, .index = index, .type = header.entry_type, .data = {body.begin(), body.end()}});
}

void Wal::append(std::span<const consensus::Entry> entries) {
  for (const consensus::Entry& entry : entries) {
    const std::uint64_t bytes = record_bytes(entry.data.size());
    RME_ASSERT(bytes <= options_.segment_bytes);
    if (offset_ + staged_bytes_ + bytes > capacity_) {
      flush();
      roll();
    }
    stage(make_header(RecordKind::kEntry, entry.term, entry.index, entry.type, entry.data.size()),
          entry.data);
    last_index_ = std::max(last_index_, entry.index.value());
  }
  flush();
}

void Wal::mark_snapshot(consensus::Index index, consensus::Term term) {
  if (offset_ + sizeof(RecordHeader) > capacity_) {
    roll();
  }
  stage(make_header(RecordKind::kSnapshot, term, index, consensus::EntryType::kNoop, 0), {});
  flush();
  mark_index_ = index;
  mark_term_ = term;
  mark_sequence_ = sequence_;
}

void Wal::stage(const RecordHeader& header, std::span<const std::byte> body) {
  if (headers_.size() == kMaxStaged) {
    flush();
  }
  RecordHeader& staged = headers_.emplace_back(header);
  staged.synced = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(synced_, std::numeric_limits<std::uint32_t>::max()));
  staged.crc = record_crc(staged, body);
  iov_.push_back({&staged, sizeof staged});
  if (!body.empty()) {
    iov_.push_back({const_cast<std::byte*>(body.data()), body.size()});  // NOLINT(*-const-cast)
  }
  if (const std::size_t pad = padded(body.size()) - body.size(); pad != 0) {
    iov_.push_back({const_cast<std::byte*>(kZeros.data()), pad});  // NOLINT(*-const-cast)
  }
  staged_bytes_ += record_bytes(body.size());
}

log::File& Wal::current() noexcept {
  RME_ASSERT(current_.has_value());
  return *current_;  // NOLINT(bugprone-unchecked-optional-access)
}

void Wal::flush() {
  if (staged_bytes_ == 0) {
    return;
  }
  pwritev_all(current().fd(), iov_, static_cast<off_t>(offset_));
  offset_ += staged_bytes_;
  ++stats_.writes;
  stats_.bytes += staged_bytes_;
  staged_bytes_ = 0;
  headers_.clear();
  iov_.clear();
  write_ahead();
}

// The first write to a preallocated block changes metadata, so the sync after it also waits for the
// filesystem's journal. Zeros, which is what such a block reads as anyway, get that over with for
// many syncs at once.
void Wal::write_ahead() {
  if (offset_ <= written_) {
    return;
  }
  const std::uint64_t from = std::min((offset_ + kBlock - 1) / kBlock * kBlock, capacity_);
  const std::uint64_t bytes = std::min<std::uint64_t>(kAhead.size(), capacity_ - from);
  written_ = from + bytes;
  if (bytes != 0) {
    std::array<iovec, 1> iov{{{const_cast<std::byte*>(kAhead.data()),  // NOLINT(*-const-cast)
                               bytes}}};
    pwritev_all(current().fd(), iov, static_cast<off_t>(from));
    ++stats_.writes_ahead;
  }
}

// The full segment is synced before the next one exists, so a power loss can never keep records of
// a later segment without those before them.
void Wal::roll() {
  if (current_) {
    sync_data(current_->fd());
#if defined(__linux__)
    // A closed segment is only read again on restart, so its synced pages need not stay cached.
    ::posix_fadvise(current_->fd(), 0, 0, POSIX_FADV_DONTNEED);
#endif
    closed_.push_back({.sequence = sequence_, .last_index = last_index_});
    last_index_ = 0;
  }
  ++sequence_;
  const std::filesystem::path path = segment_path(dir_, sequence_);
  current_.emplace(path, O_RDWR | O_CREAT | O_EXCL);
  capacity_ = options_.segment_bytes;
  preallocate(current().fd(), capacity_);
  sync_file(current().fd());
  sync_dir(dir_);
  offset_ = 0;
  written_ = 0;
  synced_ = 0;
}

void Wal::sync() {
  flush();
  sync_data(current().fd());
  synced_ = offset_;
  ++stats_.syncs;
  release();
}

// A closed segment older than the one holding the latest snapshot mark, whose entries all sit
// below that mark, is never needed again. The entry at the mark itself stays: replay checks its
// term to decide whether the entries after the mark survive. Each removal is durable before the
// next, so a power loss cannot bring back one segment without those after it.
void Wal::release() {
  while (!closed_.empty() && closed_.front().sequence < mark_sequence_ &&
         closed_.front().last_index < mark_index_.value()) {
    std::filesystem::remove(segment_path(dir_, closed_.front().sequence));
    sync_dir(dir_);
    closed_.erase(closed_.begin());
    ++stats_.segments_removed;
  }
}

}  // namespace rme::io
