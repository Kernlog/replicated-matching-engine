#include "node/node.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <random>
#include <stdexcept>
#include <utility>

#include "core/assert.hpp"
#include "core/probe.hpp"
#include "io/affinity.hpp"
#include "io/atomic_file.hpp"
#include "io/fs.hpp"

namespace rme::node {

namespace {

constexpr std::size_t kSpinsBeforeSleep = 20'000;
constexpr auto kIdleSleep = std::chrono::microseconds(50);
constexpr auto kReportEvery = std::chrono::seconds(5);
// How long the core goes without building a snapshot for a client, in times what the last one took.
constexpr int kSnapshotRest = 9;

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

engine::Replica restore_replica(const consensus::Snapshot* snapshot,
                                const engine::ReplicaConfig& config) {
  if (snapshot == nullptr) {
    return engine::Replica(config);
  }
  std::optional<engine::Replica> replica = engine::Replica::restore(snapshot->data, config);
  if (!replica) {
    throw std::runtime_error("snapshot does not decode, or is past the limits of this version");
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
      replica_(
          restore_replica(recovered_.snapshot ? &*recovered_.snapshot : nullptr, config_.replica)),
      raft_(raft_config(config_), recovered_.state, std::move(recovered_.log), recovered_.snapshot),
      transport_(config_.id, config_.listen_host, self(config_).port,
                 [this](consensus::Message&& message) { inbox_.push(std::move(message)); }) {
  for (const io::PeerAddress& member : config_.members) {
    if (member.id != config_.id) {
      transport_.add_peer(member);
    }
  }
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

bool Node::try_submit(std::vector<std::byte>& command) noexcept {
  return commands_.try_push(std::move(command));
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
  Disk disk{this};
  Wire wire{this};
  Machine machine{this};
  std::int64_t last_loop = probe::now();
  std::uint64_t commit = 0;
  std::uint64_t busy_ns = 0;
  bool was_busy = false;
  const auto note_commit = [&](std::uint64_t cause) {
    if (raft_.commit().value() != commit) {
      commit = raft_.commit().value();
      probe::mark(probe::kCommit, commit, cause);
    }
  };
  while (!stop.stop_requested()) {
    bool busy = false;
    while (std::optional<consensus::Message> message = inbox_.try_pop()) {
      raft_.step(*message);
      if (const auto* append = std::get_if<consensus::AppendRequest>(&message->body)) {
        if (!append->entries.empty()) {
          probe::mark(probe::kStepAppend, append->entries.back().index.value(), 0, config_.id.value());
        }
      } else if (const auto* ack = std::get_if<consensus::AppendResponse>(&message->body)) {
        probe::mark(probe::kStepAck, ack->match.value(), 0, message->from.value());
      }
      note_commit(0);
      busy = true;
    }
    busy = propose_commands() || busy;
    const auto now = Clock::now();
    if (const std::int64_t at = now.time_since_epoch().count(); at - last_loop > 50'000) {
      probe::mark_at(at, probe::kGap, static_cast<std::uint64_t>(at - last_loop));
    }
    busy_ns += was_busy ? static_cast<std::uint64_t>(now.time_since_epoch().count() - last_loop) : 0;
    last_loop = now.time_since_epoch().count();
    if (now >= next_snapshot_) {
      busy = serve_snapshot(now) || busy;
    }
    if (now >= next_tick) {
      tick();
      next_tick = std::max(next_tick + config_.tick, now);
      probe::mark(probe::kBusy, busy_ns);
      report_refused_matches(now);
      busy = true;
    }
    // Under load a disk that hangs soon has no room for another write. Raft then keeps what it has
    // to say, heartbeats too, but still ticks and listens, so it learns that it no longer leads.
    if (raft_.has_ready() && !storage_thread().full()) {
      readies_.take(raft_, disk, wire);
      busy = true;
    }
    busy = readies_.release(raft_, disk, wire, machine) || busy;
    note_commit(1);
    if (!storage_thread().full()) {
      readies_.compact(raft_, disk, consensus::Index(replica_.applied_index()),
                       {.entries = config_.snapshot_every, .bytes = config_.snapshot_every_bytes},
                       [this] {
                         probe::mark(probe::kImage, replica_.applied_index());
                         std::vector<std::byte> image = replica_.snapshot();
                         probe::mark(probe::kImageEnd, image.size());
                         return image;
                       });
    }
    finish_recovery();
    if (sent_) {
      transport_.flush();
      sent_ = false;
    }
    was_busy = busy;
    if (busy) {
      publish();
      idle = 0;
    } else if (++idle == 1 && config_.publish_hash) {
      published_.replica_hash.store(replica_.hash(), std::memory_order_relaxed);
    } else if (config_.busy_poll || idle < kSpinsBeforeSleep) {
      std::this_thread::yield();
    } else {
      probe::mark(probe::kSleep, 0);
      std::this_thread::sleep_for(kIdleSleep);
    }
  }
}

void Node::tick() {
  raft_.tick();
  if (readies_.tick(raft_)) {
    spdlog::warn("node {} gave up the lead: its disk has stalled", config_.id.value());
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
      probe::mark(probe::kRefuse, 0);
      return any;
    }
    probe::mark_record(probe::kPropose, *deferred_);
    deferred_.reset();
  }
}

bool Node::serve_snapshot(std::chrono::steady_clock::time_point begun) {
  const std::optional<SnapshotHandler> done = snapshots_.try_pop();
  if (!done) {
    return false;
  }
  (*done)(replica_.applied_index(), replica_.sequenced() + 1, replica_.snapshot());
  const auto ended = std::chrono::steady_clock::now();
  next_snapshot_ = ended + kSnapshotRest * (ended - begun);
  return true;
}

io::StorageThread& Node::storage_thread() noexcept {
  RME_ASSERT(storage_thread_.has_value());
  return *storage_thread_;  // NOLINT(bugprone-unchecked-optional-access)
}

// The LOST_STATE marker goes only once the state that ended recovery is durable.
void Node::finish_recovery() {
  if (!recovering_ || !readies_.recovery_durable(Disk{this})) {
    return;
  }
  std::filesystem::remove(lost_marker(config_));
  io::sync_dir(config_.data_dir);
  recovering_ = false;
  spdlog::info("node {} recovered and votes again", config_.id.value());
}

void Node::Disk::submit(consensus::Write write) const {
  node->storage_thread().submit(io::StorageWork{.seq = write.seq,
                                                .state = write.state,
                                                .snapshot = std::move(write.snapshot),
                                                .entries = std::move(write.entries)});
}

std::uint64_t Node::Disk::synced() const {
  return node->storage_thread().synced();
}

void Node::Wire::send(consensus::Message&& message) const {
  node->transport_.send(std::move(message));
  node->sent_ = true;
}

void Node::Machine::apply(const consensus::Entry& entry) const {
  node->apply(entry);
}

void Node::Machine::restore(const consensus::Snapshot& snapshot) const {
  node->replica_ = restore_replica(&snapshot, node->config_.replica);
}

void Node::apply(const consensus::Entry& entry) {
  const std::uint64_t first_seq = replica_.sequenced() + 1;
  replica_.apply(entry.index.value(), entry.data,
                 [this, &entry](const engine::LentOutcome& outcome) {
                   if (on_outcome_) {
                     on_outcome_(entry.index.value(), outcome);
                   }
                 });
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
