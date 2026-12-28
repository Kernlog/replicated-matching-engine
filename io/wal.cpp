#include "io/wal.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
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

// A segment ends early only when the next record did not fit, so a next segment whose first
// record would have fit means this one lost its tail. Rolling syncs a segment before opening the
// next, so only directories written before it did can be in this state.
bool next_would_fit(const std::filesystem::path& next, std::uint64_t space) {
  const log::File file(next, O_RDONLY);
  RecordHeader header;
  if (::pread(file.fd(), &header, sizeof header, 0) != static_cast<ssize_t>(sizeof header)) {
    return false;
  }
  return !all_zero(std::as_bytes(std::span(&header, 1))) && record_bytes(header.length) <= space;
}

void zero_from(const std::filesystem::path& path, std::uint64_t from, std::uint64_t to) {
  const log::File file(path, O_RDWR);
  const std::vector<std::byte> zeros(std::min<std::uint64_t>(to - from, std::uint64_t{1} << 20U));
  while (from < to) {
    std::array<iovec, 1> iov{{{const_cast<std::byte*>(zeros.data()),  // NOLINT(*-const-cast)
                               std::min<std::size_t>(zeros.size(), to - from)}}};
    const std::size_t bytes = iov[0].iov_len;
    pwritev_all(file.fd(), iov, static_cast<off_t>(from));
    from += bytes;
  }
  sync_data(file.fd());
}

[[noreturn]] void corrupt(const std::filesystem::path& path, std::uint64_t offset) {
  throw std::runtime_error("corrupt wal record in " + path.string() + " at " +
                           std::to_string(offset));
}

}  // namespace

std::filesystem::path segment_path(const std::filesystem::path& dir, std::uint64_t sequence) {
  std::string name = std::to_string(sequence);
  name.insert(0, 20 - std::min<std::size_t>(20, name.size()), '0');
  return dir / (name + std::string(kSuffix));
}

Wal::Wal(std::filesystem::path dir, WalOptions options, consensus::Index covered)
    : dir_(std::move(dir)), options_(options), covered_(covered) {
  headers_.reserve(kMaxStaged);
  iov_.reserve(3 * kMaxStaged);
  std::filesystem::create_directories(dir_);
  replay();
  if (!current_) {
    roll();
  }
}

void Wal::replay() {
  std::vector<std::filesystem::path> paths;
  for (const auto& item : std::filesystem::directory_iterator(dir_)) {
    if (item.path().extension() == kSuffix) {
      paths.push_back(item.path());
    }
  }
  std::ranges::sort(paths);
  released_ = !paths.empty() && std::stoull(paths.front().stem().string()) > 1;
  std::vector<std::uint64_t> ends;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    if (i != 0) {
      closed_.push_back({.sequence = sequence_, .last_index = last_index_});
    }
    sequence_ = std::stoull(paths[i].stem().string());
    last_index_ = 0;
    const std::vector<std::byte> data = read_file(paths[i]);
    const auto [end, torn] = replay_segment(paths[i], data);
    const bool rest_written = !all_zero(std::span(data).subspan(end));
    const bool next_fits = i + 1 < paths.size() && next_would_fit(paths[i + 1], data.size() - end);
    if (torn || rest_written || next_fits) {
      // Everything after a torn write is unsynced, so it is dropped and zeroed so that later
      // appends cannot run into stale bytes.
      zero_from(paths[i], end, data.size());
      for (std::size_t j = i + 1; j < paths.size(); ++j) {
        std::filesystem::remove(paths[j]);
      }
      sync_dir(dir_);
      truncated_ += data.size() - end;
      paths.resize(i + 1);
    }
    offset_ = end;
    ends.push_back(end);
  }
  drop_empty_segments(paths, ends);
  if (released_ && !entries_.empty() &&
      entries_.front().index > std::max(mark_index_, covered_) + consensus::Index(1)) {
    throw std::runtime_error("wal does not continue its snapshot mark at " +
                             std::to_string(mark_index_.value()));
  }
  if (!paths.empty()) {
    current_.emplace(paths.back(), O_RDWR);
    if (std::filesystem::file_size(paths.back()) < options_.segment_bytes) {
      preallocate(current_->fd(), options_.segment_bytes);
      sync_file(current_->fd());
    }
  }
}

// A crash right after a roll leaves a segment without records. The next record may be smaller than
// the one that caused the roll, and in a new segment it would look as if the one before it had lost
// its tail, so the log goes on in the last segment that holds something.
void Wal::drop_empty_segments(std::vector<std::filesystem::path>& paths,
                              const std::vector<std::uint64_t>& ends) {
  bool dropped = false;
  while (paths.size() > 1 && offset_ == 0) {
    std::filesystem::remove(paths.back());
    paths.pop_back();
    offset_ = ends[paths.size() - 1];
    sequence_ = closed_.back().sequence;
    last_index_ = closed_.back().last_index;
    closed_.pop_back();
    dropped = true;
  }
  if (dropped) {
    sync_dir(dir_);
  }
}

// Stops at the first record that is not intact. A record with an unwritten (zero) sector is a torn
// write and ends the log there; anything else that fails its CRC is corruption and fails stop.
Wal::Replayed Wal::replay_segment(const std::filesystem::path& path,
                                  std::span<const std::byte> data) {
  std::uint64_t offset = 0;
  while (offset + sizeof(RecordHeader) <= data.size()) {
    const auto head = data.subspan(offset, sizeof(RecordHeader));
    if (all_zero(head)) {
      return {.end = offset, .torn = false};
    }
    RecordHeader header;
    std::memcpy(&header, head.data(), sizeof header);
    const bool known = header.kind == RecordKind::kEntry || header.kind == RecordKind::kSnapshot;
    const std::uint64_t size = std::min(record_bytes(header.length), data.size() - offset);
    const auto record = data.subspan(offset, size);
    const bool intact =
        known && size == record_bytes(header.length) &&
        record_crc(header, record.subspan(sizeof header, header.length)) == header.crc;
    if (!intact) {
      if (has_unwritten_sector(record, offset)) {
        return {.end = offset, .torn = true};
      }
      corrupt(path, offset);
    }
    apply(header, record.subspan(sizeof header, header.length));
    offset += size;
  }
  return {.end = offset, .torn = false};
}

void Wal::apply(const RecordHeader& header, std::span<const std::byte> body) {
  const consensus::Index index(header.index);
  const consensus::Term term(header.term);
  const consensus::Index first =
      entries_.empty() ? mark_index_ + consensus::Index(1) : entries_.front().index;
  if (header.kind == RecordKind::kSnapshot) {
    mark_sequence_ = sequence_;
    const bool held = !entries_.empty() && first <= index && index <= entries_.back().index &&
                      entries_[(index - first).value()].term == term;
    if (held) {
      entries_.erase(entries_.begin(),
                     entries_.begin() + static_cast<std::ptrdiff_t>((index - first).value() + 1));
    } else {
      entries_.clear();
    }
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
      throw std::runtime_error("wal entry " + std::to_string(index.value()) + " after " +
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
    if (offset_ + staged_bytes_ + bytes > options_.segment_bytes) {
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
  if (offset_ + sizeof(RecordHeader) > options_.segment_bytes) {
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
  preallocate(current().fd(), options_.segment_bytes);
  sync_file(current().fd());
  sync_dir(dir_);
  offset_ = 0;
}

void Wal::sync() {
  flush();
  sync_data(current().fd());
  ++stats_.syncs;
  release();
}

// A closed segment older than the one holding the latest snapshot mark, whose entries all sit
// below that mark, is never needed again. The entry at the mark itself stays: replay checks its
// term to decide whether the entries after the mark survive.
void Wal::release() {
  std::uint64_t removed = 0;
  while (!closed_.empty() && closed_.front().sequence < mark_sequence_ &&
         closed_.front().last_index < mark_index_.value()) {
    std::filesystem::remove(segment_path(dir_, closed_.front().sequence));
    closed_.erase(closed_.begin());
    ++removed;
  }
  if (removed != 0) {
    sync_dir(dir_);
    stats_.segments_removed += removed;
  }
}

}  // namespace rme::io
