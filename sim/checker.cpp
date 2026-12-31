#include "sim/checker.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <variant>

#include "codec/crc32c.hpp"
#include "core/assert.hpp"
#include "core/hash.hpp"

namespace rme::sim {

namespace {

constexpr std::size_t kMaxViolations = 16;
// Committed entries are checked on every apply and by leader completeness; log matching covers
// the uncommitted suffix plus this overlap below it.
constexpr std::size_t kVerifiedWindow = 64;

std::string at(consensus::Index index) {
  return " at index " + std::to_string(index.value());
}

std::string node_name(consensus::NodeId node) {
  return "node " + std::to_string(node.value());
}

// Where seq is in a list sorted by seq, or belongs. Unless one is missing, that is seq - 1.
auto place_of(const auto& effects, std::uint64_t seq) {
  if (seq > 0 && seq <= effects.size() && effects[seq - 1].first == seq) {
    return effects.begin() + static_cast<std::ptrdiff_t>(seq - 1);
  }
  return std::ranges::lower_bound(effects, seq, {}, [](const auto& e) { return e.first; });
}

}  // namespace

std::uint64_t entry_digest(const consensus::Entry& entry) {
  Hasher hasher;
  hasher.add(entry.term.value());
  hasher.add(entry.index.value());
  hasher.add(static_cast<std::uint64_t>(entry.type));
  hasher.add(entry.data.size());
  hasher.add(codec::crc32c(entry.data));
  return hasher.digest();
}

void Checker::on_leader(consensus::NodeId node, consensus::Term term,
                        const consensus::RaftLog& log) {
  const auto [it, inserted] = leaders_.try_emplace(term, node);
  if (!inserted && it->second != node) {
    fail("election safety: " + node_name(it->second) + " and " + node_name(node) +
         " both lead term " + std::to_string(term.value()));
  }
  for (std::size_t i = 0; i < ledger_.size(); ++i) {
    const Committed& entry = ledger_[i];
    const consensus::Index index(i + 1);
    if (entry.committed_in < term && index > log.snapshot_index() &&
        !log.matches(index, entry.term)) {
      fail("leader completeness: " + node_name(node) + " leads term " +
           std::to_string(term.value()) + " without the entry committed in term " +
           std::to_string(entry.committed_in.value()) + at(index));
      return;
    }
  }
}

void Checker::on_leader_commit(consensus::Term term, consensus::Index commit,
                               const consensus::RaftLog& log) {
  if (commit.value() <= ledger_.size()) {
    if (commit > log.snapshot_index() &&
        ledger_[commit.value() - 1].digest != entry_digest(log.at(commit))) {
      fail("state machine safety: a term " + std::to_string(term.value()) +
           " leader committed a different entry" + at(commit));
    }
    return;
  }
  RME_ASSERT(ledger_.size() >= log.snapshot_index().value());
  for (consensus::Index index(ledger_.size() + 1); index <= commit; index += consensus::Index(1)) {
    const consensus::Entry& entry = log.at(index);
    ledger_.push_back(Committed{entry.term, entry_digest(entry), term, 0, false});
  }
}

void Checker::on_commit(consensus::NodeId node, consensus::Index commit) {
  consensus::Index& floor = commit_floor_.at(node.value() - 1);
  if (commit < floor) {
    fail("commit monotonicity: " + node_name(node) + " moved commit from " +
         std::to_string(floor.value()) + " to " + std::to_string(commit.value()));
  }
  floor = std::max(floor, commit);
}

void Checker::on_restart(consensus::NodeId node) {
  commit_floor_.at(node.value() - 1) = consensus::Index(0);
  recovered_at_.at(node.value() - 1).reset();
}

void Checker::on_wipe(consensus::NodeId node) {
  committed_at_wipe_.at(node.value() - 1) = consensus::Index(ledger_.size());
}

void Checker::on_recovered(consensus::NodeId node, consensus::Term term, consensus::Index commit) {
  auto& recovered_at = recovered_at_.at(node.value() - 1);
  if (recovered_at) {
    return;
  }
  recovered_at = {term, commit};
  const consensus::Index needed = committed_at_wipe_.at(node.value() - 1);
  if (commit < needed) {
    fail("recovery: node " + std::to_string(node.value()) + " votes again at commit " +
         std::to_string(commit.value()) + " but index " + std::to_string(needed.value()) +
         " was committed before it lost its disk");
  }
}

void Checker::on_unmarked(consensus::NodeId node, const Disk& disk) {
  const auto [term, commit] =
      recovered_at_.at(node.value() - 1).value_or(std::pair<consensus::Term, consensus::Index>{});
  const consensus::HardState& state = disk.state();
  if (disk.last_index() < commit || state.term < term || (state.term == term && !state.vote)) {
    fail("recovery: " + node_name(node) + " would restart as a voter without the state of term " +
         std::to_string(term.value()) + at(commit) + " that ended its recovery");
  }
}

void Checker::on_cut(const consensus::Raft& raft, consensus::Index applied, std::uint64_t counted) {
  std::uint64_t held = 0;
  for (consensus::Index i = raft.log().snapshot_index() + consensus::Index(1); i <= applied;
       i += consensus::Index(1)) {
    held += sizeof(consensus::Entry) + raft.log().at(i).data.size();
  }
  if (counted != held) {
    fail("compaction: " + node_name(raft.id()) + " counted " + std::to_string(counted) +
         " bytes for a cut of " + std::to_string(held) + at(applied));
  }
}

void Checker::on_quorum(consensus::Index commit, std::size_t holders) {
  if (holders * 2 <= commit_floor_.size()) {
    fail("commit quorum: index " + std::to_string(commit.value()) + " committed with " +
         std::to_string(holders) + " of " + std::to_string(commit_floor_.size()) +
         " voters holding it");
  }
}

void Checker::on_send(const consensus::Message& message, const consensus::Raft& raft,
                      const Disk& disk) {
  const auto* request = std::get_if<consensus::VoteRequest>(&message.body);
  const auto* vote = std::get_if<consensus::VoteResponse>(&message.body);
  const auto* ack = std::get_if<consensus::AppendResponse>(&message.body);
  const consensus::HardState& state = disk.state();
  // A pre-vote names a term nobody has entered, and a later durable term implies this one was.
  if ((request != nullptr && request->pre_vote) || (vote != nullptr && vote->pre_vote) ||
      state.term > message.term) {
    return;
  }
  const char* missing = nullptr;
  if (state.term < message.term) {
    missing = "its term";
  } else if ((request != nullptr && state.vote != message.from) ||
             (vote != nullptr && vote->granted && state.vote != message.to)) {
    missing = "its vote";
  } else if (ack != nullptr && ack->success) {
    // Within its term a follower never replaces what it acknowledged, so its log still tells which
    // entry that was, unless it has been compacted.
    const auto term = raft.term() == message.term && ack->match > consensus::Index(0)
                          ? raft.log().term_at(ack->match)
                          : std::nullopt;
    if (term ? !disk.holds(ack->match, *term) : disk.last_index() < ack->match) {
      missing = "the entries it acknowledges";
    }
  }
  if (missing != nullptr) {
    fail("durability order: " + node_name(message.from) + " sent a message of term " +
         std::to_string(message.term.value()) + " before its disk held " + missing);
  }
}

void Checker::on_restored(consensus::NodeId node, consensus::Index index, consensus::Term term) {
  if (index.value() > ledger_.size() || ledger_[index.value() - 1].term != term) {
    fail("state machine safety: " + node_name(node) + " restored a snapshot nobody committed" +
         at(index));
  }
}

void Checker::on_applied(consensus::NodeId node, const consensus::Entry& entry,
                         std::uint64_t state_hash) {
  if (entry.index.value() > ledger_.size()) {
    fail("state machine safety: " + node_name(node) + " applied an uncommitted entry" +
         at(entry.index));
    return;
  }
  Committed& committed = ledger_[entry.index.value() - 1];
  if (committed.digest != entry_digest(entry)) {
    fail("state machine safety: " + node_name(node) + " applied a different entry" +
         at(entry.index));
    return;
  }
  if (!committed.hashed) {
    committed.state_hash = state_hash;
    committed.hashed = true;
  } else if (committed.state_hash != state_hash) {
    fail("state machine safety: " + node_name(node) + " has a different engine state" +
         at(entry.index));
  }
}

void Checker::check_log_matching(const std::vector<const consensus::RaftLog*>& logs) {
  for (std::size_t a = 0; a < logs.size(); ++a) {
    for (std::size_t b = a + 1; b < logs.size(); ++b) {
      const consensus::RaftLog& left = *logs[a];
      const consensus::RaftLog& right = *logs[b];
      const consensus::Index shared = std::min(left.last_index(), right.last_index());
      const consensus::Index floor =
          std::max({consensus::Index(
                        ledger_.size() > kVerifiedWindow ? ledger_.size() - kVerifiedWindow : 0),
                    left.snapshot_index(), right.snapshot_index()});
      bool matched = false;
      for (consensus::Index index = shared; index > floor; index -= consensus::Index(1)) {
        const bool same_term = left.at(index).term == right.at(index).term;
        matched = matched || same_term;
        if (matched && left.at(index) != right.at(index)) {
          fail("log matching: logs " + std::to_string(a + 1) + " and " + std::to_string(b + 1) +
               " agree on a later term but differ" + at(index));
          return;
        }
      }
    }
  }
}

void Checker::on_outcomes(consensus::Index index, std::span<const engine::Outcome> outcomes) {
  for (const engine::Outcome& outcome : outcomes) {
    if (outcome.result != engine::SessionResult::kApplied) {
      continue;
    }
    std::vector<Effect>& effects = took_effect_[outcome.client];
    const auto it = place_of(effects, outcome.seq);
    if (it == effects.end() || it->first != outcome.seq) {
      effects.emplace(it, outcome.seq, index);
    } else if (it->second != index) {
      fail("exactly-once: session " + std::to_string(outcome.client) + " seq " +
           std::to_string(outcome.seq) + " took effect at index " +
           std::to_string(it->second.value()) + " and" + at(index));
    }
  }
}

void Checker::check_acked(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& acked,
                          const std::vector<const consensus::RaftLog*>& logs) {
  for (const auto& [session, seq] : acked) {
    const std::vector<Effect>& effects = took_effect_[session];
    const auto it = place_of(effects, seq);
    if (it == effects.end() || it->first != seq) {
      fail("durability: acked session " + std::to_string(session) + " seq " + std::to_string(seq) +
           " never took effect");
      return;
    }
    const consensus::Index index = it->second;
    const consensus::Term term = ledger_.at(index.value() - 1).term;
    const auto holders = std::ranges::count_if(logs, [&](const consensus::RaftLog* log) {
      return index <= log->snapshot_index() || log->matches(index, term);
    });
    if (static_cast<std::size_t>(holders) * 2 <= logs.size()) {
      fail("durability: acked session " + std::to_string(session) + " seq " + std::to_string(seq) +
           " is held by only " + std::to_string(holders) + " of " + std::to_string(logs.size()) +
           " replicas" + at(index));
      return;
    }
  }
}

void Checker::fail(std::string what) {
  if (violations_.size() < kMaxViolations) {
    violations_.push_back(std::move(what));
  }
}

}  // namespace rme::sim
