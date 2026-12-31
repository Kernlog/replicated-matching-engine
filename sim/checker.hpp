#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "consensus/raft.hpp"
#include "consensus/raft_log.hpp"
#include "consensus/types.hpp"
#include "engine/replica.hpp"
#include "sim/disk.hpp"

namespace rme::sim {

// Raft safety invariants checked against observations from every node, as in spec/Raft.tla:
// election safety, log matching, leader completeness, state machine safety (same entry and same
// book hash at every applied index) and per-node commit monotonicity.
class Checker {
 public:
  explicit Checker(std::size_t nodes)
      : commit_floor_(nodes), committed_at_wipe_(nodes), recovered_at_(nodes) {}

  void on_leader(consensus::NodeId node, consensus::Term term, const consensus::RaftLog& log);
  void on_leader_commit(consensus::Term term, consensus::Index commit,
                        const consensus::RaftLog& log);
  void on_commit(consensus::NodeId node, consensus::Index commit);
  void on_restart(consensus::NodeId node);
  // The node lost its disk; it must not vote again before it holds what was committed by now.
  void on_wipe(consensus::NodeId node);
  void on_recovered(consensus::NodeId node, consensus::Term term, consensus::Index commit);
  // The node would now restart as a voter, so its disk must hold what let it leave recovery.
  void on_unmarked(consensus::NodeId node, const Disk& disk);
  // The bytes a node counted towards its next cut must be what the cut takes from its log.
  void on_cut(const consensus::Raft& raft, consensus::Index applied, std::uint64_t counted);
  // A commit needs a majority of voters holding the entry, however the acks for it were counted.
  void on_quorum(consensus::Index commit, std::size_t holders);
  // Whatever a message says a node did must be on its disk by then.
  void on_send(const consensus::Message& message, const consensus::Raft& raft, const Disk& disk);
  // A snapshot replaces the state at once, so like an applied entry it has to be committed.
  void on_restored(consensus::NodeId node, consensus::Index index, consensus::Term term);
  void on_applied(consensus::NodeId node, const consensus::Entry& entry, std::uint64_t state_hash);
  void check_log_matching(const std::vector<const consensus::RaftLog*>& logs);
  // Exactly-once (I7): a (session, seq) takes effect at one log index only, on every replica.
  void on_outcomes(consensus::Index index, std::span<const engine::Outcome> outcomes);
  // Durability (I6): every acknowledged (session, seq) took effect, and a majority still holds
  // that entry with its committed term (in the log or under a snapshot).
  void check_acked(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& acked,
                   const std::vector<const consensus::RaftLog*>& logs);

  [[nodiscard]] bool ok() const noexcept { return violations_.empty(); }
  [[nodiscard]] const std::vector<std::string>& violations() const noexcept { return violations_; }
  [[nodiscard]] std::size_t committed() const noexcept { return ledger_.size(); }

 private:
  struct Committed {
    consensus::Term term;
    std::uint64_t digest = 0;
    consensus::Term committed_in;
    std::uint64_t state_hash = 0;
    bool hashed = false;
  };

  using Effect = std::pair<std::uint64_t, consensus::Index>;

  void fail(std::string what);

  std::map<consensus::Term, consensus::NodeId> leaders_;
  std::vector<Committed> ledger_;
  std::vector<consensus::Index> commit_floor_;
  std::vector<consensus::Index> committed_at_wipe_;
  // Term and commit index at which each node left recovery in its current run.
  std::vector<std::optional<std::pair<consensus::Term, consensus::Index>>> recovered_at_;
  std::vector<std::string> violations_;
  // The seqs of each session that took effect, in order, and where.
  std::map<std::uint64_t, std::vector<Effect>> took_effect_;
};

[[nodiscard]] std::uint64_t entry_digest(const consensus::Entry& entry);

}  // namespace rme::sim
