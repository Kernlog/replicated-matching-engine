#include "node/node.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <random>
#include <stdexcept>
#include <variant>

#include "core/assert.hpp"
#include "io/affinity.hpp"
#include "io/atomic_file.hpp"
#include "io/fs.hpp"

namespace rme::node {

namespace {

constexpr std::size_t kSpinsBeforeSleep = 20'000;
constexpr auto kIdleSleep = std::chrono::microseconds(50);
constexpr auto kReportEvery = std::chrono::seconds(5);

// Dropped by an operator (or --lost-state) after the node's disk was lost, and removed only once
// recovery is durable, so a crash partway through recovery cannot skip it.
std::filesystem::path lost_marker(const NodeConfig& config) {
  return config.data_dir / "LOST_STATE";
}

const io::PeerAddress& self(const NodeConfig& config) {
  const auto found = std::ranges::find(config.members, config.id, &io::PeerAddress::id);
  if (found == config.members.end()) {
    throw std::invalid_argument("node id is not a member");
  }
  return *found;
}

engine::Replica restore(const std::optional<consensus::Snapshot>& snapshot,
                        const engine::ReplicaConfig& config) {
  if (!snapshot) {
    return engine::Replica(config);
  }
  std::optional<engine::Replica> replica = engine::Replica::restore(snapshot->data, config);
  if (!replica) {
    throw std::runtime_error("snapshot does not decode");
  }
  return std::move(*replica);
}

}  // namespace

consensus::RaftConfig raft_config(const NodeConfig& config) {
  consensus::RaftConfig raft = config.raft;
  raft.lost_state = raft.lost_state || std::filesystem::exists(lost_marker(config));
  raft.id = config.id;
  // Nodes that draw the same timeouts stand for election together and split the vote.
  raft.seed += config.id.value();
  if (raft.incarnation == consensus::Incarnation(0)) {
    std::random_device entropy;
    raft.incarnation =
        consensus::Incarnation(std::uint64_t{entropy()} << 32U | std::uint64_t{entropy()});
  }
  raft.members.clear();
  for (const io::PeerAddress& member : config.members) {
    raft.members.push_back(member.id);
  }
  return raft;
}

Node::Node(NodeConfig config, OutcomeHandler on_outcome)
    : config_(std::move(config)),
      on_outcome_(std::move(on_outcome)),
      storage_(config_.data_dir),
      recovered_(storage_.take_recovered()),
      replica_(restore(recovered_.snapshot, config_.replica)),
      raft_(raft_config(config_), recovered_.state, std::move(recovered_.log), recovered_.snapshot),
      transport_(config_.id, config_.listen_host, self(config_).port,
                 [this](consensus::Message&& message) { inbox_.push(std::move(message)); }) {
  for (const io::PeerAddress& member : config_.members) {
    if (member.id != config_.id) {
      transport_.add_peer(member);
    }
  }
  outcomes_.reserve(64);
  if (raft_.recovering()) {
    recovering_ = true;
    io::write_atomic(lost_marker(config_), {});
    spdlog::warn("node {} lost its durable state; it will not vote until it recovers",
                 config_.id.value());
  }
}

Node::~Node() {
  stop();
}

void Node::start() {
  storage_thread_.emplace(storage_, before_sync_, 1024, config_.storage_cpu);
  transport_.start(config_.network_cpu);
  core_ = std::jthread([this](const std::stop_token& stop) {
    io::pin_this_thread(config_.core_cpu);
    run(stop);
  });
}

void Node::stop() {
  if (core_.joinable()) {
    core_.request_stop();
    core_.join();
  }
  transport_.stop();
  storage_thread_.reset();
}

void Node::submit(std::vector<std::byte> command) noexcept {
  commands_.push(std::move(command));
}

void Node::request_snapshot(SnapshotHandler done) noexcept {
  snapshots_.push(std::move(done));
}

NodeStatus Node::status() const noexcept {
  return NodeStatus{.role = published_.role.load(std::memory_order_relaxed),
                    .term = published_.term.load(std::memory_order_relaxed),
                    .leader = published_.leader.load(std::memory_order_relaxed),
                    .commit = published_.commit.load(std::memory_order_relaxed),
                    .applied = published_.applied.load(std::memory_order_relaxed),
                    .replica_hash = published_.replica_hash.load(std::memory_order_relaxed),
                    .snapshot_index = published_.snapshot_index.load(std::memory_order_relaxed),
                    .recovering = published_.recovering.load(std::memory_order_relaxed)};
}

void Node::run(const std::stop_token& stop) {
  using Clock = std::chrono::steady_clock;
  auto next_tick = Clock::now() + config_.tick;
  std::size_t idle = 0;
  while (!stop.stop_requested()) {
    bool busy = false;
    while (std::optional<consensus::Message> message = inbox_.try_pop()) {
      raft_.step(*message);
      busy = true;
    }
    busy = propose_commands() || busy;
    while (std::optional<SnapshotHandler> done = snapshots_.try_pop()) {
      (*done)(replica_.applied_index(), replica_.sequenced() + 1, replica_.snapshot());
      busy = true;
    }
    if (const auto now = Clock::now(); now >= next_tick) {
      raft_.tick();
      next_tick = std::max(next_tick + config_.tick, now);
      report_refused_matches(now);
      busy = true;
    }
    if (raft_.has_ready()) {
      handle_ready();
      busy = true;
    }
    busy = release() || busy;
    maybe_compact();
    finish_recovery();
    if (sent_) {
      transport_.flush();
      sent_ = false;
    }
    if (busy) {
      publish();
      idle = 0;
    } else if (++idle == 1 && config_.publish_hash) {
      published_.replica_hash.store(replica_.hash(), std::memory_order_relaxed);
    } else if (config_.busy_poll || idle < kSpinsBeforeSleep) {
      cpu_relax();
    } else {
      std::this_thread::sleep_for(kIdleSleep);
    }
  }
}

// A leader at its uncommitted limit keeps the refused command and stops draining, so the ring
// fills and pushes back on the gateway; dropping it would leave a hole in the session's seqs and
// turn every later command of a pipelined client into out-of-order. A follower drops commands: the
// client resends them to the leader.
bool Node::propose_commands() {
  bool any = false;
  for (;;) {
    if (!deferred_) {
      deferred_ = commands_.try_pop();
      if (!deferred_) {
        return any;
      }
    }
    any = true;
    if (!raft_.propose(*deferred_) && raft_.role() == consensus::Role::kLeader) {
      return any;
    }
    deferred_.reset();
  }
}

// The leader's AppendEntries depend on nothing local, so they leave before the write is durable
// (Raft thesis 10.2.1). Every other message, and every apply, waits for this Ready's storage work
// and all earlier work.
void Node::handle_ready() {
  consensus::Ready ready = raft_.ready();
  Held held;
  for (consensus::Message& message : ready.messages) {
    if (std::holds_alternative<consensus::AppendRequest>(message.body)) {
      transport_.send(std::move(message));
      sent_ = true;
    } else {
      held.replies.push_back(std::move(message));
    }
  }
  if (ready.hard_state || ready.snapshot || !ready.entries.empty()) {
    io::StorageWork work;
    work.seq = ++seq_;
    work.state = ready.hard_state;
    work.snapshot = ready.snapshot;
    if (!ready.entries.empty()) {
      held.last = {ready.entries.back().index, ready.entries.back().term};
    }
    work.entries = std::move(ready.entries);
    storage_thread().submit(std::move(work));
  }
  held.seq = seq_;
  held.snapshot = std::move(ready.snapshot);
  held.committed = std::move(ready.committed);
  held_.push_back(std::move(held));
}

io::StorageThread& Node::storage_thread() noexcept {
  RME_ASSERT(storage_thread_.has_value());
  return *storage_thread_;  // NOLINT(bugprone-unchecked-optional-access)
}

// Raft counts an entry as applied once it is handed out, but the replica applies it only when
// storage has synced everything before it. Under load something is always held, so the log is cut
// where the replica is: the image matches that index, and every entry dropped is already durable.
// The snapshot goes through the storage thread like any other write; until it is durable a restart
// replays the log the snapshot replaces.
void Node::maybe_compact() {
  const consensus::Index applied(replica_.applied_index());
  const consensus::Index compacted = raft_.log().snapshot_index();
  // The replica is behind the log's snapshot point while an installed snapshot is held.
  if (config_.snapshot_every == 0 || applied <= compacted ||
      (applied - compacted).value() < config_.snapshot_every) {
    return;
  }
  // Cutting entries a live follower is about to be sent would cost it a snapshot; one that is down
  // or slow holds the cut back for one more interval at most.
  if (!raft_.sent_to_all(applied) && (applied - compacted).value() < 2 * config_.snapshot_every) {
    return;
  }
  io::StorageWork work;
  work.seq = ++seq_;
  work.snapshot = raft_.compact(applied, replica_.snapshot());
  storage_thread().submit(std::move(work));
}

// Raft leaves recovery as soon as it has stepped the entries and the vote that complete it, which
// may still be queued for the disk. A crash before they are durable must find the marker.
void Node::finish_recovery() {
  if (!recovering_ || raft_.recovering()) {
    return;
  }
  const std::uint64_t needed = recovery_seq_.value_or(seq_);
  recovery_seq_ = needed;
  if (storage_thread().synced() < needed) {
    return;
  }
  std::filesystem::remove(lost_marker(config_));
  io::sync_dir(config_.data_dir);
  recovering_ = false;
  spdlog::info("node {} recovered and votes again", config_.id.value());
}

bool Node::release() {
  const std::uint64_t synced = storage_thread().synced();
  bool released = false;
  while (!held_.empty() && held_.front().seq <= synced) {
    Held& held = held_.front();
    // Log Matching: the same index and term mean the same prefix, so a batch whose entries were
    // since replaced reports nothing.
    if (held.last && raft_.log().matches(held.last->first, held.last->second)) {
      raft_.persisted(held.last->first);
    }
    for (consensus::Message& message : held.replies) {
      transport_.send(std::move(message));
      sent_ = true;
    }
    if (held.snapshot) {
      replica_ = restore(held.snapshot, config_.replica);
    }
    for (const consensus::Entry& entry : held.committed) {
      apply(entry);
    }
    held_.pop_front();
    released = true;
  }
  return released;
}

void Node::apply(const consensus::Entry& entry) {
  outcomes_.clear();
  const std::uint64_t first_seq = replica_.sequenced() + 1;
  replica_.apply(entry.index.value(), entry.data, outcomes_);
  if (on_outcome_) {
    for (const engine::Outcome& outcome : outcomes_) {
      on_outcome_(entry.index.value(), outcome);
    }
  }
  if (on_entry_) {
    on_entry_(entry, first_seq);
  }
}

void Node::report_refused_matches(std::chrono::steady_clock::time_point now) {
  const std::uint64_t refused = raft_.refused_matches();
  if (refused == reported_refusals_ || now < next_report_) {
    return;
  }
  spdlog::error("node {}: followers rejected entries they had acknowledged {} times",
                config_.id.value(), refused);
  reported_refusals_ = refused;
  next_report_ = now + kReportEvery;
}

void Node::publish() {
  const auto leader = raft_.leader().value_or(consensus::NodeId(0)).value();
  if (raft_.role() != published_.role.load(std::memory_order_relaxed) ||
      raft_.term().value() != published_.term.load(std::memory_order_relaxed) ||
      leader != published_.leader.load(std::memory_order_relaxed)) {
    spdlog::info("node {} role {} term {} leader {} commit {}", config_.id.value(),
                 static_cast<int>(raft_.role()), raft_.term().value(), leader,
                 raft_.commit().value());
  }
  published_.role.store(raft_.role(), std::memory_order_relaxed);
  published_.leader.store(leader, std::memory_order_relaxed);
  published_.term.store(raft_.term().value(), std::memory_order_relaxed);
  published_.commit.store(raft_.commit().value(), std::memory_order_relaxed);
  published_.applied.store(replica_.applied_index(), std::memory_order_relaxed);
  published_.recovering.store(recovering_, std::memory_order_relaxed);
  published_.snapshot_index.store(raft_.log().snapshot_index().value(), std::memory_order_relaxed);
}

}  // namespace rme::node
