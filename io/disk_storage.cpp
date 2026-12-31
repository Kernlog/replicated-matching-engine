#include "io/disk_storage.hpp"

#include <fcntl.h>
#include <sys/file.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "codec/crc32c.hpp"
#include "core/assert.hpp"
#include "io/atomic_file.hpp"
#include "io/fs.hpp"
#include "log/command_log.hpp"

namespace rme::io {

namespace {

struct HardStateRecord {
  std::uint64_t term = 0;
  std::uint32_t vote = 0;
  std::uint32_t crc = 0;
};

struct SnapshotHeader {
  std::uint64_t index = 0;
  std::uint64_t term = 0;
  std::uint64_t length = 0;
  std::uint32_t crc = 0;
  std::uint32_t reserved = 0;
};

static_assert(std::has_unique_object_representations_v<HardStateRecord>);
static_assert(std::has_unique_object_representations_v<SnapshotHeader>);

template <typename T>
std::uint32_t crc_of(T header, std::span<const std::byte> body = {}) noexcept {
  header.crc = 0;
  return codec::crc32c(body, codec::crc32c(std::as_bytes(std::span(&header, 1))));
}

template <typename T>
T read_header(std::span<const std::byte> bytes, const std::filesystem::path& path) {
  if (bytes.size() < sizeof(T)) {
    refuse_damaged("short file " + path.string());
  }
  T header;
  std::memcpy(&header, bytes.data(), sizeof header);
  return header;
}

consensus::HardState load_hard_state(const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) {
    return {};
  }
  const std::vector<std::byte> bytes = read_file(path);
  const auto record = read_header<HardStateRecord>(bytes, path);
  if (record.crc != crc_of(record)) {
    refuse_damaged("corrupt " + path.string());
  }
  consensus::HardState state{.term = consensus::Term(record.term), .vote = std::nullopt};
  if (record.vote != 0) {
    state.vote = consensus::NodeId(record.vote);
  }
  return state;
}

std::optional<consensus::Snapshot> load_snapshot(const std::filesystem::path& path) {
  if (!std::filesystem::exists(path)) {
    return std::nullopt;
  }
  const std::vector<std::byte> bytes = read_file(path);
  const auto header = read_header<SnapshotHeader>(bytes, path);
  const auto body = std::span(bytes).subspan(sizeof header);
  if (header.length != body.size() || header.crc != crc_of(header, body)) {
    refuse_damaged("corrupt " + path.string());
  }
  return consensus::Snapshot{.index = consensus::Index(header.index),
                             .term = consensus::Term(header.term),
                             .data = std::vector<std::byte>(body.begin(), body.end())};
}

consensus::Index index_of(const std::optional<consensus::Snapshot>& snapshot) noexcept {
  return snapshot ? snapshot->index : consensus::Index(0);
}

std::filesystem::path data_dir(const std::filesystem::path& given) {
  // A trailing slash would make the directory its own parent.
  std::filesystem::path dir = std::filesystem::absolute(given / "wal").parent_path();
  create_directories_durably(dir);
  return dir;
}

// Opening repairs files in place, so a second process would undo what the first one writes.
log::File lock(const std::filesystem::path& dir) {
  log::File file(dir, O_RDONLY | O_DIRECTORY);
  if (::flock(file.fd(), LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK) {
      throw std::runtime_error(dir.string() + " is in use by another process");
    }
    throw_errno("lock " + dir.string());
  }
  return file;
}

// Makes durable what a killed process may have left in the page cache alone, a rename included,
// before any of it is read: once the node has acted on a vote, a power loss must not take it back.
log::File take_over(const std::filesystem::path& dir) {
  log::File held = lock(dir);
  const std::filesystem::path wal = dir / "wal";
  const bool used =
      std::filesystem::exists(dir / "hard_state") || std::filesystem::exists(dir / "snapshot");
  if (used && (!std::filesystem::exists(wal) || std::filesystem::is_empty(wal))) {
    refuse_damaged("no wal segments in " + wal.string());
  }
  for (const auto& item : std::filesystem::directory_iterator(dir)) {
    if (item.is_regular_file()) {
      sync_file(log::File(item.path(), O_RDONLY).fd());
    }
  }
  sync_dir(dir);
  return held;
}

// Applies a snapshot the log was never marked with: the snapshot replaces the entries it covers,
// and the rest too unless they follow its index at its term.
void cover(std::vector<consensus::Entry>& log, const consensus::Snapshot& snapshot) {
  const auto held = std::ranges::find_if(log, [&](const consensus::Entry& entry) {
    return entry.index == snapshot.index && entry.term == snapshot.term;
  });
  if (held == log.end()) {
    // Entries appended on top of the snapshot have at least its term. A stale log can look the same
    // only if a later leader lacked the snapshot's entry, so rarely that a rebuild is the better
    // price than dropping entries that were synced.
    if (std::ranges::any_of(log, [&](const consensus::Entry& entry) {
          return entry.index > snapshot.index && entry.term >= snapshot.term;
        })) {
      refuse_damaged("wal entries follow a snapshot at " + std::to_string(snapshot.index.value()) +
                     " that the wal does not mark");
    }
    log.clear();
  } else {
    log.erase(log.begin(), held + 1);
  }
}

}  // namespace

DiskStorage::DiskStorage(const std::filesystem::path& dir, WalOptions wal)
    : hard_state_path_(data_dir(dir) / "hard_state"),
      lock_(take_over(hard_state_path_.parent_path())),
      snapshot_path_(hard_state_path_.parent_path() / "snapshot"),
      recovered_{.state = load_hard_state(hard_state_path_),
                 .log = {},
                 .snapshot = load_snapshot(snapshot_path_)},
      wal_(hard_state_path_.parent_path() / "wal", wal, index_of(recovered_.snapshot)) {
  recovered_.log = wal_.take_entries();
  if (index_of(recovered_.snapshot) < wal_.mark_index()) {
    refuse_damaged("wal marks a snapshot newer than " + snapshot_path_.string());
  }
  if (recovered_.snapshot && recovered_.snapshot->index > wal_.mark_index()) {
    adopt(*recovered_.snapshot);
  }
  // The hard state is durable before any record of its term, so a newer record means that file was
  // lost or put back, and with it possibly a vote.
  const consensus::Term newest = std::max(
      wal_.newest_term(), recovered_.snapshot ? recovered_.snapshot->term : consensus::Term(0));
  if (recovered_.state.term < newest) {
    refuse_damaged(hard_state_path_.string() + " is at term " +
                   std::to_string(recovered_.state.term.value()) + " but the log reached term " +
                   std::to_string(newest.value()));
  }
  state_ = recovered_.state;
}

// A crash between replacing the snapshot file and syncing its mark leaves a snapshot the WAL does
// not know of. The mark goes in ahead of anything appended from here on, or those entries would be
// read as following the old log. A log that already starts right after the snapshot was written by
// a node that went on without the mark; marking it now would drop those entries.
void DiskStorage::adopt(const consensus::Snapshot& snapshot) {
  std::vector<consensus::Entry>& log = recovered_.log;
  if (!log.empty() && log.front().index == snapshot.index + consensus::Index(1)) {
    return;
  }
  cover(log, snapshot);
  wal_.mark_snapshot(snapshot.index, snapshot.term);
}

void DiskStorage::save(const consensus::HardState& state) {
  pending_state_ = state;
}

void DiskStorage::save_snapshot(const consensus::Snapshot& snapshot) {
  RME_ASSERT(pending_entries_.empty());
  pending_snapshot_ = snapshot;
}

void DiskStorage::append(std::span<const consensus::Entry> entries) {
  pending_entries_.insert(pending_entries_.end(), entries.begin(), entries.end());
}

void DiskStorage::sync() {
  if (pending_state_ && *pending_state_ != state_) {
    HardStateRecord record{.term = pending_state_->term.value(),
                           .vote = pending_state_->vote.value_or(consensus::NodeId(0)).value(),
                           .crc = 0};
    record.crc = crc_of(record);
    write_atomic(hard_state_path_, std::as_bytes(std::span(&record, 1)));
    state_ = *pending_state_;
  }
  pending_state_.reset();
  bool wrote = false;
  if (pending_snapshot_) {
    const consensus::Snapshot& snapshot = *pending_snapshot_;
    SnapshotHeader header{.index = snapshot.index.value(),
                          .term = snapshot.term.value(),
                          .length = snapshot.data.size(),
                          .crc = 0,
                          .reserved = 0};
    header.crc = crc_of(header, snapshot.data);
    std::vector<std::byte> bytes(sizeof header + snapshot.data.size());
    std::memcpy(bytes.data(), &header, sizeof header);
    std::ranges::copy(snapshot.data, bytes.begin() + static_cast<std::ptrdiff_t>(sizeof header));
    write_atomic(snapshot_path_, bytes);
    wal_.mark_snapshot(snapshot.index, snapshot.term);
    pending_snapshot_.reset();
    wrote = true;
  }
  if (!pending_entries_.empty()) {
    wal_.append(pending_entries_);
    pending_entries_.clear();
    wrote = true;
  }
  if (wrote) {
    wal_.sync();
  }
}

}  // namespace rme::io
