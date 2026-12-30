#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "consensus/types.hpp"
#include "core/hash.hpp"
#include "engine/replica.hpp"

namespace rme::sim {

// The replicated state machine: every entry is a batch of client records applied to the replica
// (book plus sessions). Outcomes of the latest entry stay readable for the client model, without
// their events.
class EngineMachine {
 public:
  explicit EngineMachine(engine::ReplicaConfig config = replica_config());

  // Smaller than production, so that a run is quick and sessions expire within it.
  [[nodiscard]] static engine::ReplicaConfig replica_config();

  void apply(const consensus::Entry& entry);
  void restore(const consensus::Snapshot& snapshot);
  [[nodiscard]] std::vector<std::byte> snapshot() const { return replica_.snapshot(); }

  [[nodiscard]] consensus::Index applied() const noexcept { return applied_; }
  [[nodiscard]] std::uint64_t book_hash() const;
  // Hash of the latest entry's outcomes, folded with the full replica hash every 64th index; equal
  // on every replica at the same index whether it got there by applying or by a snapshot.
  [[nodiscard]] std::uint64_t state_hash() const;
  [[nodiscard]] std::uint64_t events_hash() const noexcept { return outcomes_hash_.digest(); }
  [[nodiscard]] std::uint64_t commands() const noexcept { return commands_; }
  // Commands of sessions no longer known, and resends whose result was dropped.
  [[nodiscard]] std::uint64_t forgotten() const noexcept { return forgotten_; }
  [[nodiscard]] std::uint64_t without_result() const noexcept { return without_result_; }
  [[nodiscard]] std::span<const engine::Outcome> last_outcomes() const noexcept {
    return outcomes_;
  }

 private:
  engine::ReplicaConfig config_;
  engine::Replica replica_;
  std::vector<engine::Outcome> outcomes_;
  Hasher outcomes_hash_;
  std::uint64_t entry_hash_ = 0;
  consensus::Index applied_;
  std::uint64_t commands_ = 0;
  std::uint64_t forgotten_ = 0;
  std::uint64_t without_result_ = 0;
};

}  // namespace rme::sim
