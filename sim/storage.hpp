#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "consensus/node.hpp"
#include "core/rng.hpp"
#include "sim/disk.hpp"

namespace rme::sim {

// A node's storage thread over a fake disk: writes queue while a sync runs, the next sync takes one
// or more of them at once, and only a finished sync reports them. The cluster decides when it
// finishes.
class Storage {
 public:
  explicit Storage(Disk disk) : disk_(std::move(disk)) {}

  void submit(consensus::Write write) { queued_.push_back(std::move(write)); }
  [[nodiscard]] std::uint64_t synced() const noexcept { return synced_; }
  // Writes that the sync now running does not take.
  [[nodiscard]] std::size_t waiting() const noexcept { return queued_.size(); }

  // Takes a random number of queued writes, since the thread may wake between two submits. False
  // when nothing is queued or a sync is still running.
  bool start_sync(Rng& rng);
  // False when the disk crashed instead.
  bool finish_sync();
  // Loses everything unsynced. A torn crash keeps part of the sync it interrupts.
  void crash(Crash mode, Rng& rng);
  void restarted();

  [[nodiscard]] bool saving_snapshot() const;

  [[nodiscard]] Disk& disk() noexcept { return disk_; }
  [[nodiscard]] const Disk& disk() const noexcept { return disk_; }

 private:
  void stage(consensus::Write& write);

  Disk disk_;
  std::vector<consensus::Write> queued_;
  std::vector<consensus::Write> syncing_;
  std::uint64_t synced_ = 0;
};

static_assert(consensus::AsyncStorage<Storage>);

}  // namespace rme::sim
