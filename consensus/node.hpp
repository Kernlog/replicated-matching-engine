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
#include "core/probe.hpp"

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
// must be durable before any message that depends on it leaves, so everything in a Ready is held
// until its writes and all earlier ones are. Only what a leader replicates depends on neither,
// since its term was durable before it won. AppendEntries leave at once, and the write overlaps the
// network round trip (Raft thesis 10.2.1). So do snapshots: they hold only committed entries, which
// a majority has on disk whether or not the leader's snapshot file is written yet.
class ReadyQueue {
 public:
  template <AsyncStorage S, Transport T>
  void take(Raft& raft, S& storage, T& transport) {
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
    const Index first = ready.entries.empty() ? Index(0) : ready.entries.front().index;
    if (ready.hard_state || ready.snapshot || !ready.entries.empty()) {
      if (!ready.entries.empty()) {
        held.last = {ready.entries.back().index, ready.entries.back().term};
      }
      storage.submit(Write{++seq_, ready.hard_state, ready.snapshot, std::move(ready.entries)});
    }
    if (held.last) {
      probe::mark(probe::kReady, first.value(), held.last->first.value());
    }
    if (!raft.recovering() && !recovery_seq_) {
      recovery_seq_ = seq_;
    }
    held.seq = seq_;
    if (!ready.committed.empty()) {
      probe::mark(probe::kTaken, ready.committed.front().index.value(),
                  ready.committed.back().index.value());
    }
    held.snapshot = std::move(ready.snapshot);
    held.committed = std::move(ready.committed);
    held_.push_back(std::move(held));
  }

  // Lets go of everything whose writes are durable by now; false if there was nothing.
  template <AsyncStorage S, Transport T, StateMachine M>
  bool release(Raft& raft, const S& storage, T& transport, M& machine) {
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
        if (const auto* reply = std::get_if<AppendResponse>(&message.body)) {
          probe::mark(probe::kReplyOut, reply->match.value());
        }
        transport.send(std::move(message));
      }
      if (held.snapshot) {
        machine.restore(*held.snapshot);
        bytes_ = 0;
      }
      if (!held.committed.empty()) {
        probe::mark(probe::kRelease, held.committed.front().index.value(),
                    held.committed.back().index.value());
      }
      for (const Entry& entry : held.committed) {
        machine.apply(entry);
        bytes_ += sizeof(Entry) + entry.data.size();
      }
      if (!held.committed.empty()) {
        probe::mark(probe::kApplied, held.committed.front().index.value(),
                    held.committed.back().index.value());
      }
      held_.pop_front();
      stalled_ticks_ = 0;
      released = true;
    }
    return released;
  }

  // Call after every Raft::tick. A leader's heartbeats do not wait for its disk, so the others stay
  // loyal while a stalled one keeps every client waiting for what they have long committed. Once
  // nothing was let go for this long, it leaves the lead to them. True if it did.
  bool tick(Raft& raft) {
    const bool waiting =
        std::ranges::any_of(held_, [](const Held& held) { return !held.committed.empty(); });
    stalled_ticks_ = waiting ? stalled_ticks_ + 1 : 0;
    return stalled_ticks_ >= kStalledTimeouts * raft.election_ticks() && raft.hand_over();
  }

  // Raft counts an entry as applied once it is handed out, but the machine applies it only when
  // storage has synced everything before it. Under load something is always held, so the log is cut
  // where the machine is: its image matches that index, and every entry dropped is already durable.
  // Until the snapshot is durable too, a restart replays the log it replaces.
  template <AsyncStorage S, typename Image>
  bool compact(Raft& raft, S& storage, Index applied, SnapshotEvery every, Image image) {
    const Index compacted = raft.log().snapshot_index();
    // The machine is behind the log's snapshot point while an installed snapshot is held.
    if (every.entries == 0 || applied <= compacted) {
      return false;
    }
    const std::uint64_t entries = (applied - compacted).value();
    const auto due = [&](std::uint64_t intervals) {
      return entries >= intervals * every.entries ||
             (every.bytes != 0 && bytes_ >= intervals * every.bytes);
    };
    // Cutting entries a live follower is about to be sent would cost it a snapshot; one that is
    // down or slow holds the cut back for one more interval at most.
    if (!due(1) || (!raft.sent_to_all(applied) && !due(2))) {
      return false;
    }
    storage.submit(Write{++seq_, std::nullopt, raft.compact(applied, image()), {}});
    probe::mark(probe::kCompactEnd, applied.value());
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

  // Size of the entries applied since the last cut.
  [[nodiscard]] std::uint64_t applied_bytes() const { return bytes_; }

 private:
  // In election timeouts.
  static constexpr std::uint32_t kStalledTimeouts = 10;

  struct Held {
    std::uint64_t seq = 0;
    std::optional<std::pair<Index, Term>> last;
    std::vector<Message> replies;
    std::optional<Snapshot> snapshot;
    std::vector<Entry> committed;
  };

  std::deque<Held> held_;
  std::uint64_t seq_ = 0;
  std::uint64_t bytes_ = 0;
  std::uint32_t stalled_ticks_ = 0;
  // The last write recovery depended on, once what ended it was taken.
  std::optional<std::uint64_t> recovery_seq_;
};

}  // namespace rme::consensus
