#pragma once

#include <cstdint>
#include <utility>

#include "consensus/node.hpp"

namespace rme::consensus {

// A ReadyQueue over storage that syncs every write before the next step.
template <Storage S, Transport T, StateMachine M>
void process_ready(Raft& raft, S& storage, T& transport, M& machine) {
  struct SyncAtOnce {
    S* storage;
    std::uint64_t done = 0;

    void submit(Write write) {
      if (write.state) {
        storage->save(*write.state);
      }
      if (write.snapshot) {
        storage->save_snapshot(*write.snapshot);
      }
      if (!write.entries.empty()) {
        storage->append(write.entries);
      }
      storage->sync();
      done = write.seq;
    }
    [[nodiscard]] std::uint64_t synced() const { return done; }
  };
  if (!raft.has_ready()) {
    return;
  }
  SyncAtOnce disk{&storage};
  ReadyQueue queue;
  queue.take(raft, disk, transport, machine);
  queue.release(raft, disk, transport);
}

}  // namespace rme::consensus
