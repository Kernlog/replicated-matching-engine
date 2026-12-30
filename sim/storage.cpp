#include "sim/storage.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>

namespace rme::sim {

bool Storage::start_sync(Rng& rng) {
  if (queued_.empty() || !syncing_.empty()) {
    return false;
  }
  const std::size_t taken = queued_.size() == 1 ? 1 : 1 + rng.below(queued_.size());
  const auto end = queued_.begin() + static_cast<std::ptrdiff_t>(taken);
  syncing_.assign(std::make_move_iterator(queued_.begin()), std::make_move_iterator(end));
  queued_.erase(queued_.begin(), end);
  return true;
}

bool Storage::finish_sync() {
  for (consensus::Write& write : syncing_) {
    stage(write);
  }
  disk_.sync();
  if (disk_.crashed()) {
    return false;
  }
  synced_ = syncing_.back().seq;
  syncing_.clear();
  return true;
}

void Storage::crash(Crash mode, Rng& rng) {
  if (mode == Crash::kTornTail && !syncing_.empty()) {
    const std::size_t reached = 1 + rng.below(syncing_.size());
    for (std::size_t i = 0; i < reached; ++i) {
      stage(syncing_[i]);
    }
    // The disk writes the batch's last state before any of its entries.
    for (const consensus::Write& write : syncing_) {
      if (write.state) {
        disk_.save(*write.state);
      }
    }
  }
  queued_.clear();
  syncing_.clear();
  disk_.crash(mode);
}

void Storage::restarted() {
  synced_ = 0;
  disk_.restarted();
}

bool Storage::saving_snapshot() const {
  return std::ranges::any_of(
      syncing_, [](const consensus::Write& write) { return write.snapshot.has_value(); });
}

void Storage::stage(consensus::Write& write) {
  if (write.state) {
    disk_.save(*write.state);
  }
  if (write.snapshot) {
    disk_.save_snapshot(std::move(*write.snapshot));
  }
  if (!write.entries.empty()) {
    disk_.append(std::move(write.entries));
  }
}

}  // namespace rme::sim
