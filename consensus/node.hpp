#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <deque>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/concepts.hpp"
#include "consensus/raft.hpp"

namespace rme::consensus {

// Durable state one Ready (or one compaction) needs, numbered in the order it was handed out.
struct Write {
  std::uint64_t seq = 0;
  std::optional<HardState> state;
  std::optional<Snapshot> snapshot;
  std::vector<Entry> entries;
};

// When to cut the log: once this many entries, or this many bytes of them, were applied since the
// last cut. Entries differ in size a thousandfold, so only the bytes bound memory and replay. No
// cuts at all without an entry limit; no byte limit if that is 0.
struct SnapshotEvery {
  std::uint64_t entries = 0;
  std::uint64_t bytes = 0;
};

// Completes writes later, in order and possibly many at once. Everything up to synced() is durable.
template <typename S>
concept AsyncStorage = requires(S& storage, const S& reader, Write write) {
  storage.submit(std::move(write));
  { reader.synced() } -> std::convertible_to<std::uint64_t>;
};

// Carries what Raft hands out through storage that completes later. A vote or an acknowledged entry
// must be durable before any message that depends on it leaves, so replies are held until the
// writes of their Ready and all earlier ones are. Nothing else depends on this node's disk. What a
// leader replicates does not, since its term was durable before it won, so the write overlaps the
// network round trip (Raft thesis 10.2.1). Nor does what is committed: a majority has it on disk,
// and the state machine is in memory, to be built again from the log after a restart.
class ReadyQueue {
 public:
  template <AsyncStorage S, Transport T, StateMachine M>
  void take(Raft& raft, S& storage, T& transport, M& machine) {
    Ready ready = raft.ready();
    Held held;
    for (Message& message : ready.messages) {
      if (std::holds_alternative<AppendRequest>(message.body) ||
          std::holds_alternative<InstallSnapshot>(message.body)) {
        transport.send(std::move(message));
      } else {
        held.replies.push_back(std::move(message));
      }
    }
    if (ready.hard_state || ready.snapshot || !ready.entries.empty()) {
      if (!ready.entries.empty()) {
        held.last = {ready.entries.back().index, ready.entries.back().term};
      }
      storage.submit(Write{++seq_, ready.hard_state, ready.snapshot, std::move(ready.entries)});
    }
    if (!raft.recovering() && !recovery_seq_) {
      recovery_seq_ = seq_;
    }
    if (held.last || !held.replies.empty()) {
      held.seq = seq_;
      held_.push_back(std::move(held));
    }
    if (ready.snapshot) {
      machine.restore(*ready.snapshot);
      bytes_ = 0;
    }
    for (const Entry& entry : ready.committed) {
      machine.apply(entry);
      bytes_ += sizeof(Entry) + entry.data.size();
    }
  }

  // Lets go of everything whose writes are durable by now; false if there was nothing.
  template <AsyncStorage S, Transport T>
  bool release(Raft& raft, const S& storage, T& transport) {
    const std::uint64_t synced = storage.synced();
    bool released = false;
    while (!held_.empty() && held_.front().seq <= synced) {
      Held& held = held_.front();
      // Log Matching: the same index and term mean the same prefix, so a batch whose entries were
      // since replaced reports nothing.
      if (held.last && raft.log().matches(held.last->first, held.last->second)) {
        raft.persisted(held.last->first);
      }
      for (Message& message : held.replies) {
        transport.send(std::move(message));
      }
      held_.pop_front();
      released = true;
    }
    return released;
  }

  // Cuts the log behind the state machine. The entries it drops may still wait for the disk, but
  // their writes are queued before the snapshot, so a crash finds them or what replaces them.
  template <AsyncStorage S, typename Image>
  bool compact(Raft& raft, S& storage, SnapshotEvery every, Image image) {
    // Nothing to cut, though bytes_ still counts what an installed snapshot replaces until it is
    // taken.
    if (every.entries == 0 || raft.applied() == raft.log().snapshot_index()) {
      return false;
    }
    // Behind a disk that hangs, images of up to 38 MB would pile up.
    if (storage.synced() < snapshot_seq_) {
      return false;
    }
    const std::uint64_t entries = (raft.applied() - raft.log().snapshot_index()).value();
    const auto due = [&](std::uint64_t intervals) {
      return entries >= intervals * every.entries ||
             (every.bytes != 0 && bytes_ >= intervals * every.bytes);
    };
    // Cutting entries a live follower is about to be sent would cost it a snapshot; one that is
    // down or slow holds the cut back for one more interval at most.
    if (!due(1) || (!raft.sent_to_all(raft.applied()) && !due(2))) {
      return false;
    }
    snapshot_seq_ = ++seq_;
    storage.submit(Write{seq_, std::nullopt, raft.compact(image()), {}});
    bytes_ = 0;
    return true;
  }

  // Raft leaves recovery as soon as it has stepped the entries and the vote that complete it, which
  // may still wait to be taken or be queued for the disk. A crash before they are durable must
  // still find the node marked as recovering.
  template <AsyncStorage S>
  [[nodiscard]] bool recovery_durable(const S& storage) const {
    return recovery_seq_ && storage.synced() >= *recovery_seq_;
  }

  // Whether something handed to storage is not durable yet.
  template <AsyncStorage S>
  [[nodiscard]] bool writing(const S& storage) const {
    return storage.synced() < seq_;
  }

  // Size of the entries applied since the last cut.
  [[nodiscard]] std::uint64_t applied_bytes() const { return bytes_; }

 private:
  struct Held {
    std::uint64_t seq = 0;
    std::optional<std::pair<Index, Term>> last;
    std::vector<Message> replies;
  };

  std::deque<Held> held_;
  std::uint64_t seq_ = 0;
  // The last cut's.
  std::uint64_t snapshot_seq_ = 0;
  std::uint64_t bytes_ = 0;
  // The last write recovery depended on, once what ended it was taken.
  std::optional<std::uint64_t> recovery_seq_;
};

}  // namespace rme::consensus
