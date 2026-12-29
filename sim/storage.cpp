#include "sim/storage.hpp"

#include <cstddef>

namespace rme::sim {

bool Storage::start_sync() {
  if (queued_.empty() || !syncing_.empty()) {
    return false;
  }
  syncing_ = std::exchange(queued_, {});
  return true;
}

bool Storage::finish_sync() {
  for (const consensus::Write& write : syncing_) {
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

void Storage::stage(const consensus::Write& write) {
  if (write.state) {
    disk_.save(*write.state);
  }
  if (write.snapshot) {
    disk_.save_snapshot(*write.snapshot);
  }
  if (!write.entries.empty()) {
    disk_.append(write.entries);
  }
}

}  // namespace rme::sim
