#include "consensus/raft.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <utility>
#include <variant>

#include "core/assert.hpp"
#include "core/probe.hpp"

namespace rme::consensus {

namespace {

constexpr std::uint32_t kMaxSnapshotWaitTimeouts = 8;

}  // namespace

Raft::Raft(RaftConfig config, HardState state, std::vector<Entry> log,
           std::optional<Snapshot> snapshot)
    : config_(std::move(config)),
      rng_(config_.seed),
      log_(std::move(log), snapshot ? snapshot->index : Index(0),
           snapshot ? snapshot->term : Term(0)),
      term_(state.term),
      vote_(state.vote),
      saved_(state),
      snapshot_(std::move(snapshot)) {
  commit_ = log_.snapshot_index();
  applied_ = log_.snapshot_index();
  if (config_.lost_state) {
    RME_ASSERT(config_.incarnation != Incarnation(0));
    recovering_ = true;
    peer_terms_.resize(config_.members.size());
  }
  RME_ASSERT(std::ranges::find(config_.members, config_.id) != config_.members.end());
  RME_ASSERT(config_.election_ticks > config_.heartbeat_ticks && config_.heartbeat_ticks > 0);
  persisted_ = log_.last_index();
  reset_election_timer();
}

void Raft::tick() {
  ++elapsed_;
  if (role_ == Role::kLeader) {
    if (config_.check_quorum && ++quorum_elapsed_ >= config_.election_ticks) {
      quorum_elapsed_ = 0;
      check_quorum();
      if (role_ != Role::kLeader) {
        return;
      }
    }
    if (elapsed_ >= config_.heartbeat_ticks) {
      elapsed_ = 0;
      broadcast_heartbeat();
    }
    return;
  }
  if (recovering_) {
    if (++probe_elapsed_ >= config_.election_ticks) {
      probe_elapsed_ = 0;
      probe_terms();
    }
    if (elapsed_ >= timeout_) {
      reset_election_timer();
    }
    return;
  }
  if (elapsed_ >= timeout_) {
    if (config_.pre_vote) {
      pre_campaign();
    } else {
      campaign();
    }
  }
}

void Raft::step(const Message& message) {
  if (message.to != config_.id || message.from == config_.id ||
      std::ranges::find(config_.members, message.from) == config_.members.end()) {
    ++dropped_;
    return;
  }
  const auto* vote_request = std::get_if<VoteRequest>(&message.body);
  const auto* vote_response = std::get_if<VoteResponse>(&message.body);
  const bool pre_vote_request = vote_request != nullptr && vote_request->pre_vote;
  const bool pre_vote_grant =
      vote_response != nullptr && vote_response->pre_vote && vote_response->granted;
  if (recovering_ && vote_response != nullptr && vote_response->to == config_.incarnation) {
    note_term(message.from, pre_vote_grant ? term_ : message.term);
  }
  if (message.term > term_ && vote_request != nullptr && !pre_vote_request &&
      config_.check_quorum && in_leader_lease()) {
    return;
  }
  if (message.term > term_) {
    if (!pre_vote_request && !pre_vote_grant) {
      const bool from_leader = std::holds_alternative<AppendRequest>(message.body) ||
                               std::holds_alternative<InstallSnapshot>(message.body);
      become_follower(message.term, from_leader ? std::optional(message.from) : std::nullopt);
    }
  } else if (message.term < term_) {
    if (std::holds_alternative<AppendRequest>(message.body) ||
        std::holds_alternative<InstallSnapshot>(message.body)) {
      send(message.from, AppendResponse{});
    } else if (pre_vote_request) {
      send(message.from, VoteResponse{false, true, vote_request->from});
    }
    return;
  }
  if (role_ == Role::kLeader) {
    progress_of(message.from).recent_active = true;
  }
  std::visit([&](const auto& body) { on(message, body); }, message.body);
}

// A leader that has not heard from a majority within an election timeout steps down, so a
// partitioned leader stops accepting work it can never commit.
void Raft::check_quorum() {
  std::size_t active = 0;
  for (Progress& peer : progress_) {
    if (peer.id == config_.id || peer.recent_active) {
      ++active;
    }
    peer.recent_active = false;
  }
  if (!is_quorum(active)) {
    become_follower(term_, std::nullopt);
  }
}

bool Raft::hand_over() {
  const auto holders = std::ranges::count_if(progress_, [&](const Progress& peer) {
    return peer.id != config_.id && peer.recent_active && !peer.recovering && peer.match >= commit_;
  });
  if (role_ != Role::kLeader || !is_quorum(static_cast<std::size_t>(holders))) {
    return false;
  }
  become_follower(term_, std::nullopt);
  return true;
}

bool Raft::propose(std::span<const std::byte> command) {
  if (role_ != Role::kLeader) {
    return false;
  }
  const std::uint64_t uncommitted =
      (log_.last_index() - commit_).value() + (pending_.empty() ? 0 : 1);
  if (uncommitted >= config_.max_uncommitted_entries) {
    return false;
  }
  if (!pending_.empty() && pending_.size() + command.size() > config_.max_entry_bytes) {
    flush_proposals();
  }
  pending_.insert(pending_.end(), command.begin(), command.end());
  return true;
}

void Raft::flush_proposals() {
  if (pending_.empty()) {
    return;
  }
  // Copied, so the log keeps no spare capacity and pending_ keeps its own.
  log_.append(term_, EntryType::kCommand, pending_);
  pending_.clear();
  broadcast_append();
}

bool Raft::has_ready() const noexcept {
  return hard_state() != saved_ || !log_.unstable().empty() || !outbox_.empty() ||
         !pending_.empty() || installed_.has_value() || commit_ > applied_;
}

const Snapshot& Raft::compact(Index index, std::vector<std::byte> data) {
  RME_ASSERT(index > log_.snapshot_index() && index <= applied_);
  log_.compact(index);
  probe::mark(probe::kErased, index.value());
  snapshot_ = Snapshot{index, log_.snapshot_term(), std::move(data)};
  return *snapshot_;
}

bool Raft::sent_to_all(Index index) const noexcept {
  return std::ranges::none_of(progress_, [&](const Progress& peer) {
    return peer.id != config_.id &&
           (peer.probing || peer.next <= index || peer.stalled_ticks >= config_.election_ticks);
  });
}

void Raft::persisted(Index index) {
  persisted_ = std::min(std::max(persisted_, index), log_.last_index());
  if (role_ == Role::kLeader) {
    progress_of(config_.id).match = persisted_;
    maybe_commit();
  }
}

Ready Raft::ready() {
  flush_proposals();
  Ready ready;
  if (hard_state() != saved_) {
    saved_ = hard_state();
    ready.hard_state = saved_;
  }
  const auto unstable = log_.unstable();
  ready.entries.assign(unstable.begin(), unstable.end());
  log_.mark_stable(log_.last_index());
  ready.messages = std::exchange(outbox_, {});
  ready.snapshot = std::exchange(installed_, std::nullopt);
  const auto committed = log_.slice(applied_ + Index(1), (commit_ - applied_).value());
  ready.committed.assign(committed.begin(), committed.end());
  applied_ = commit_;
  return ready;
}

void Raft::become_follower(Term term, std::optional<NodeId> leader) {
  if (term != term_) {
    term_ = term;
    vote_.reset();
  }
  role_ = Role::kFollower;
  leader_ = leader;
  granted_.clear();
  progress_.clear();
  pending_.clear();
  reset_election_timer();
}

// A pre-election at term + 1 that changes no state, so a node that cannot reach a quorum (or
// rejoins while the leader is healthy) never bumps the term and deposes a working leader.
void Raft::pre_campaign() {
  role_ = Role::kPreCandidate;
  leader_.reset();
  granted_ = {config_.id};
  reset_election_timer();
  if (is_quorum(granted_.size())) {
    campaign();
    return;
  }
  for (const NodeId peer : config_.members) {
    if (peer != config_.id) {
      send(peer, VoteRequest{log_.last_index(), log_.last_term(), true, config_.incarnation},
           term_ + Term(1));
    }
  }
}

void Raft::campaign() {
  role_ = Role::kCandidate;
  term_ += Term(1);
  vote_ = config_.id;
  leader_.reset();
  granted_ = {config_.id};
  reset_election_timer();
  if (is_quorum(granted_.size())) {
    become_leader();
    return;
  }
  for (const NodeId peer : config_.members) {
    if (peer != config_.id) {
      send(peer, VoteRequest{log_.last_index(), log_.last_term(), false, config_.incarnation});
    }
  }
}

void Raft::become_leader() {
  role_ = Role::kLeader;
  leader_ = config_.id;
  granted_.clear();
  elapsed_ = 0;
  quorum_elapsed_ = 0;
  progress_.clear();
  for (const NodeId member : config_.members) {
    const Index match = member == config_.id ? persisted_ : Index(0);
    progress_.push_back(Progress{member, log_.last_index() + Index(1), match});
  }
  log_.append(term_, EntryType::kNoop, {});
  broadcast_append();
}

void Raft::broadcast_append() {
  for (Progress& peer : progress_) {
    if (peer.id != config_.id) {
      replicate(peer);
    }
  }
}

void Raft::broadcast_heartbeat() {
  for (Progress& peer : progress_) {
    if (peer.id != config_.id) {
      heartbeat(peer);
    }
  }
}

// Probing: one AppendEntries outstanding until the follower's position is known. Replicating:
// next advances optimistically with up to max_inflight batches in flight.
void Raft::replicate(Progress& peer) {
  if (peer.next <= log_.snapshot_index() && !peer.probing) {
    peer.probing = true;
    peer.probe_sent = false;
  }
  if (peer.probing) {
    if (!peer.probe_sent) {
      send_entries(peer);
      peer.probe_sent = true;
    }
    return;
  }
  const Index window(std::uint64_t{config_.max_inflight} * config_.max_entries_per_append);
  while (peer.next <= log_.last_index() && peer.next - peer.match - Index(1) < window) {
    peer.next += Index(send_entries(peer));
  }
}

// Heartbeats carry the commit index from the last known match. While a snapshot is in flight they
// carry index 0, which every log matches: any later index would be rejected by a follower that
// still lacks the prefix. A follower that is being probed, or made no progress for an election
// timeout, is asked instead whether it holds everything sent so far. Links are FIFO, so its answer
// comes after all of that arrived or was lost, however long the queue takes to drain. Entries go
// out again only after a no, but one gap can bring several: each request behind it is rejected too.
void Raft::heartbeat(Progress& peer) {
  if (peer.snapshot > Index(0) && !snapshot_lost(peer)) {
    send(peer.id, AppendRequest{Index(0), Term(0), {}, commit_, peer.incarnation});
    return;
  }
  if (peer.next <= log_.snapshot_index()) {
    peer.probe_sent = false;
    replicate(peer);
    return;
  }
  // Its acks may trail a log cut since; whether it holds the cut decides if it needs the snapshot.
  const Index known = std::max(peer.match, log_.snapshot_index());
  const bool stalled =
      peer.next > peer.match + Index(1) && ++peer.stalled_ticks % config_.election_ticks == 0;
  const Index at = peer.probing || stalled ? peer.next - Index(1) : known;
  send(peer.id,
       AppendRequest{at, log_.term_at(at).value_or(Term(0)), {}, commit_, peer.incarnation});
}

void Raft::probe_from(Progress& peer, Index next) {
  peer.next = next;
  peer.rewound = next;
  peer.probing = true;
  peer.probe_sent = false;
  peer.stalled_ticks = 0;
  replicate(peer);
}

// Links are FIFO, so a follower that keeps answering heartbeats without acknowledging the snapshot
// sent before them has lost it, while one still receiving it answers nothing. A tick counts once
// however many answers it brings: a backlog of earlier heartbeats is answered in one burst. The
// wait doubles because the answers to those heartbeats keep coming for a round trip, which can take
// longer than an election timeout, up to a bound, so a run of losses never puts off the next copy
// for long. Over a round trip longer than that bound some copies are sent for nothing.
bool Raft::snapshot_lost(Progress& peer) const {
  if (!std::exchange(peer.answered, false)) {
    return false;
  }
  peer.snapshot_ticks += config_.heartbeat_ticks;
  if (peer.snapshot_ticks < peer.snapshot_wait) {
    return false;
  }
  peer.snapshot = Index(0);
  peer.snapshot_wait =
      std::min(2 * peer.snapshot_wait, kMaxSnapshotWaitTimeouts * config_.election_ticks);
  return true;
}

std::size_t Raft::send_entries(Progress& peer) {
  if (peer.next <= log_.snapshot_index()) {
    if (!peer.recent_active) {
      // Its first answer sends the snapshot; one sent now would only be lost.
      send(peer.id, AppendRequest{Index(0), Term(0), {}, commit_, peer.incarnation});
      return 0;
    }
    RME_ASSERT(snapshot_.has_value());
    peer.snapshot = log_.snapshot_index();
    peer.snapshot_ticks = 0;
    peer.answered = false;
    peer.snapshot_wait = std::max(peer.snapshot_wait, config_.election_ticks);
    send(peer.id, InstallSnapshot{*snapshot_, peer.incarnation});
    return 0;
  }
  const Index prev = peer.next - Index(1);
  const auto entries = log_.slice(peer.next, config_.max_entries_per_append);
  send(peer.id, AppendRequest{prev, log_.term_at(prev).value_or(Term(0)),
                              std::vector<Entry>(entries.begin(), entries.end()), commit_,
                              peer.incarnation});
  return entries.size();
}

// Only an entry from the current term is committed by counting replicas (paper section 5.4.2);
// earlier entries commit with it. A recovering follower is replicated to but not counted: it may
// have acknowledged a conflicting entry that a newer leader committed before its disk was lost.
void Raft::maybe_commit() {
  matches_.clear();
  for (const Progress& peer : progress_) {
    matches_.push_back(peer.recovering ? Index(0) : peer.match);
  }
  const auto median = matches_.begin() + static_cast<std::ptrdiff_t>(matches_.size() / 2);
  std::ranges::nth_element(matches_, median, std::greater{});
  if (*median > commit_ && log_.term_at(*median) == term_) {
    commit_ = *median;
  }
}

Raft::Progress& Raft::progress_of(NodeId id) {
  const auto found = std::ranges::find(progress_, id, &Progress::id);
  RME_ASSERT(found != progress_.end());
  return *found;
}

void Raft::reset_election_timer() {
  elapsed_ = 0;
  timeout_ =
      config_.election_ticks + static_cast<std::uint32_t>(rng_.below(config_.election_ticks));
}

void Raft::send(NodeId to, Body body) {
  send(to, std::move(body), term_);
}

void Raft::send(NodeId to, Body body, Term term) {
  outbox_.push_back(Message{config_.id, to, term, std::move(body)});
}

bool Raft::in_leader_lease() const noexcept {
  return leader_.has_value() && elapsed_ < config_.election_ticks;
}

bool Raft::is_quorum(std::size_t count) const noexcept {
  return count * 2 > config_.members.size();
}

// A node that lost its durable state stays out of elections until it has (1) learned the current
// term of every other member, which bounds every term it could have voted in (the candidate it
// voted for persisted that term), and (2) caught up to a leader at or above those terms whose
// commit index points at an entry of its own term: by the current-term rule every entry committed
// before sits at or below that point, so the node now holds all of them. Until then it follows a
// leader but never votes or campaigns. Rejected pre-vote probes report each peer's term. Both must
// be said to this run: a term or commit index from before the loss may miss what the node did
// since. A leader that names this run has stopped counting the acks of the earlier ones.
void Raft::probe_terms() {
  for (const NodeId peer : config_.members) {
    if (peer != config_.id) {
      send(peer, VoteRequest{log_.last_index(), log_.last_term(), true, config_.incarnation},
           term_ + Term(1));
    }
  }
}

void Raft::note_term(NodeId peer, Term term) {
  const auto at = std::ranges::find(config_.members, peer) - config_.members.begin();
  auto& known = peer_terms_[static_cast<std::size_t>(at)];
  known = std::max(known.value_or(Term(0)), term);
}

void Raft::maybe_recover(Index leader_commit) {
  if (!recovering_ || commit_ < leader_commit) {
    return;
  }
  for (std::size_t i = 0; i < config_.members.size(); ++i) {
    const std::optional<Term>& known = peer_terms_[i];
    if (config_.members[i] != config_.id && (!known.has_value() || known.value_or(term_) > term_)) {
      return;
    }
  }
  recovering_ = false;
  vote_ = leader_;
}

void Raft::on(const Message& message, const VoteRequest& request) {
  if (recovering_) {
    send(message.from, VoteResponse{false, request.pre_vote, request.from}, term_);
    return;
  }
  const bool up_to_date =
      request.last_term > log_.last_term() ||
      (request.last_term == log_.last_term() && request.last_index >= log_.last_index());
  if (request.pre_vote) {
    const bool grant = up_to_date && message.term > term_ && !in_leader_lease();
    send(message.from, VoteResponse{grant, true, request.from}, grant ? message.term : term_);
    return;
  }
  const bool grant = up_to_date && (!vote_ || *vote_ == message.from);
  if (grant) {
    vote_ = message.from;
    reset_election_timer();
  }
  send(message.from, VoteResponse{grant, false, request.from});
}

void Raft::on(const Message& message, const VoteResponse& response) {
  if (recovering_ || response.to != config_.incarnation) {
    return;
  }
  const Role expected = response.pre_vote ? Role::kPreCandidate : Role::kCandidate;
  if (role_ != expected || !response.granted ||
      std::ranges::find(granted_, message.from) != granted_.end()) {
    return;
  }
  granted_.push_back(message.from);
  if (!is_quorum(granted_.size())) {
    return;
  }
  if (response.pre_vote) {
    campaign();
  } else {
    become_leader();
  }
}

void Raft::on(const Message& message, const AppendRequest& request) {
  RME_ASSERT(role_ != Role::kLeader);
  become_follower(term_, message.from);
  if (request.prev_index > log_.snapshot_index() &&
      !log_.matches(request.prev_index, request.prev_term)) {
    AppendResponse reject;
    reject.match = request.prev_index;
    if (request.prev_index > log_.last_index()) {
      reject.conflict_index = log_.last_index() + Index(1);
    } else {
      reject.conflict_term = log_.at(request.prev_index).term;
      reject.conflict_index = log_.first_index_of_term_at(request.prev_index);
    }
    answer(message, request.to, reject);
    return;
  }
  const Index last_new = log_.merge(request.prev_index, request.entries);
  persisted_ = std::min(persisted_, log_.stable_index());
  commit_ = std::max(commit_, std::min(request.commit, last_new));
  if (request.to == config_.incarnation && log_.matches(request.commit, message.term)) {
    maybe_recover(request.commit);
  }
  answer(message, request.to, {true, last_new, Index(0), Term(0)});
}

void Raft::answer(const Message& message, Incarnation asked, AppendResponse response) {
  response.recovering = recovering_;
  response.from = config_.incarnation;
  response.asked = asked;
  send(message.from, response);
}

void Raft::on(const Message& message, const AppendResponse& response) {
  if (role_ != Role::kLeader) {
    return;
  }
  Progress& peer = progress_of(message.from);
  if (response.asked != peer.incarnation) {
    return;
  }
  if (response.from != peer.incarnation) {
    // It restarted, perhaps without its disk: what the earlier run acknowledged counts for nothing,
    // and whatever is still on its way to that run has to be sent again.
    peer.incarnation = response.from;
    peer.match = Index(0);
    peer.rewound = Index(0);
    peer.snapshot = Index(0);
    if (response.success) {
      peer.next = response.match + Index(1);
    }
  }
  // Heartbeats behind a snapshot carry index 0, so entries sent ahead of it are not taken for them.
  peer.answered = peer.answered || (response.success && response.match == Index(0));
  if (response.success) {
    peer.recovering = response.recovering;
    if (response.match > peer.match) {
      peer.match = response.match;
      peer.stalled_ticks = 0;
    }
    peer.next = std::max(peer.next, peer.match + Index(1));
    if (peer.match < peer.snapshot) {
      return;
    }
    peer.snapshot = Index(0);
    peer.snapshot_wait = 0;
    peer.probing = false;
    maybe_commit();
    replicate(peer);
    return;
  }
  if (response.conflict_index == Index(0) || peer.snapshot > Index(0)) {
    // A rejection without a hint answers a stale-term request and says nothing about this log; one
    // that arrives while a snapshot is in flight answers a request sent before it.
    return;
  }
  Index hinted = response.conflict_index;
  if (response.conflict_term != Term(0)) {
    if (const auto last = log_.last_index_of(response.conflict_term)) {
      hinted = *last + Index(1);
    }
  }
  if (hinted <= peer.match) {
    ++refused_matches_;
  }
  // Requests sent before next moved back are refused for the same gap. Those at or past next surely
  // are; until an ack covers what was sent since, so are the rest, unless a stall says it was lost.
  if (response.match >= peer.next || (peer.match < peer.rewound && response.match >= peer.rewound &&
                                      peer.stalled_ticks < config_.election_ticks)) {
    return;
  }
  probe_from(peer, std::max(peer.match + Index(1), std::min(hinted, peer.next - Index(1))));
}

// A follower behind the leader's compaction point takes the snapshot in place of the entries it
// is missing; the reply leaves only after the snapshot is durable.
void Raft::on(const Message& message, const InstallSnapshot& install) {
  RME_ASSERT(role_ != Role::kLeader);
  become_follower(term_, message.from);
  const Snapshot& snapshot = install.snapshot;
  if (snapshot.index <= commit_) {
    answer(message, install.to, {true, commit_, Index(0), Term(0)});
    return;
  }
  log_.install(snapshot.index, snapshot.term);
  persisted_ = std::max(std::min(persisted_, log_.stable_index()), snapshot.index);
  commit_ = snapshot.index;
  applied_ = snapshot.index;
  snapshot_ = snapshot;
  installed_ = snapshot;
  answer(message, install.to, {true, snapshot.index, Index(0), Term(0)});
}

}  // namespace rme::consensus
