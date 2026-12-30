#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

#include "consensus/concepts.hpp"
#include "consensus/types.hpp"
#include "core/rng.hpp"

namespace rme::sim {

enum class Crash : std::uint8_t { kClean, kTornTail };

// Writes land in a volatile image; sync makes the whole image durable. A clean crash keeps only
// what was synced. A torn crash also keeps a seeded prefix of the unsynced writes, maybe all, taken
// in the order storage issues them: the saved state, the snapshot, then the appended entries.
class Disk {
 public:
  explicit Disk(std::uint64_t seed) : rng_(seed) {}

  void save(const consensus::HardState& state);
  void save_snapshot(consensus::Snapshot snapshot);
  void append(std::vector<consensus::Entry> entries);
  void append(std::span<const consensus::Entry> entries) {
    append(std::vector<consensus::Entry>(entries.begin(), entries.end()));
  }
  void sync();
  void crash(Crash mode);
  // The next sync crashes instead of completing, as power loss during fsync would.
  void crash_on_next_sync(Crash mode) noexcept { armed_ = mode; }
  [[nodiscard]] bool crashed() const noexcept { return crashed_; }
  void restarted() noexcept { crashed_ = false; }
  // Flips a bit in a synced entry without updating its checksum.
  void corrupt(consensus::Index index);
  // The first synced entry whose checksum no longer matches.
  [[nodiscard]] std::optional<consensus::Index> corrupted() const;

  [[nodiscard]] const consensus::HardState& state() const noexcept { return durable_.state; }
  [[nodiscard]] const std::vector<consensus::Entry>& entries() const noexcept {
    return durable_.entries;
  }
  [[nodiscard]] const std::optional<consensus::Snapshot>& snapshot() const noexcept {
    return durable_.snapshot;
  }
  [[nodiscard]] bool holds(consensus::Index index, consensus::Term term) const;
  // The last index the disk holds, under the snapshot or in the log.
  [[nodiscard]] consensus::Index last_index() const;
  // The durable entries after the snapshot point, as a restart reads them.
  [[nodiscard]] std::vector<consensus::Entry> log() const;
  [[nodiscard]] bool dirty() const noexcept { return state_ || snapshot_ || tail_from_; }

 private:
  // Entries keep absolute positions; compacted ones remain as placeholders below the snapshot.
  struct Image {
    consensus::HardState state;
    std::optional<consensus::Snapshot> snapshot;
    std::vector<consensus::Entry> entries;
  };

  [[nodiscard]] std::size_t written_size() const;
  [[nodiscard]] consensus::Term written_term(std::size_t at) const;
  // Drops every written entry from here on.
  void cut(std::size_t from);
  // Adds placeholders up to here.
  void pad(std::size_t end);
  void forget_unsynced();
  void tear();
  // Makes the first count entries of the tail durable, in place of all that were from there on.
  void persist(std::size_t from, std::size_t count);

  Rng rng_;
  Image durable_;
  // Writes since the last sync. The tail replaces the durable entries from tail_from_ on.
  std::optional<consensus::HardState> state_;
  std::optional<consensus::Snapshot> snapshot_;
  std::optional<std::size_t> tail_from_;
  std::vector<consensus::Entry> tail_;
  // Corrupted entries, with the checksum each was written with.
  std::map<std::size_t, std::uint64_t> sums_;
  std::optional<Crash> armed_;
  bool crashed_ = false;
};

static_assert(consensus::Storage<Disk>);

}  // namespace rme::sim
