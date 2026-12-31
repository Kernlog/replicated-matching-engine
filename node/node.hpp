#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "consensus/node.hpp"
#include "consensus/raft.hpp"
#include "consensus/types.hpp"
#include "core/spsc.hpp"
#include "engine/replica.hpp"
#include "io/disk_storage.hpp"
#include "io/storage_thread.hpp"
#include "io/transport.hpp"
#include "node/stall_watch.hpp"

namespace rme::node {

struct NodeConfig {
  consensus::NodeId id;
  // Every member, this node included, in id order.
  std::vector<io::PeerAddress> members;
  std::filesystem::path data_dir;
  std::string listen_host = "0.0.0.0";
  std::chrono::milliseconds tick{10};
  consensus::RaftConfig raft;
  engine::ReplicaConfig replica;
  std::optional<int> core_cpu;
  std::optional<int> network_cpu;
  std::optional<int> storage_cpu;
  // Spin instead of sleeping when idle: lowest latency, one core always busy.
  bool busy_poll = false;
  // Snapshot the replica and drop the log behind it every this many applied entries; 0 never.
  std::uint64_t snapshot_every = 100'000;
  // Also once those entries hold this many bytes; 0 for no such limit. A snapshot of a full book
  // holds the core for 0.7 ms and 64 MB of log replays in 0.2 s, so a larger limit would save next
  // to nothing and cost memory and restart time in proportion.
  std::uint64_t snapshot_every_bytes = std::uint64_t{64} << 20U;
  // Publish NodeStatus::replica_hash whenever the core goes idle, so tests can compare nodes. It
  // walks the whole book and every session, and a command arriving meanwhile waits for it.
  bool publish_hash = false;
};

// The Raft settings a node with this config runs with.
[[nodiscard]] consensus::RaftConfig raft_config(const NodeConfig& config);

// What the core thread last published, for health checks and tests.
struct NodeStatus {
  consensus::Role role = consensus::Role::kFollower;
  std::uint64_t term = 0;
  std::uint32_t leader = 0;
  std::uint64_t commit = 0;
  std::uint64_t applied = 0;
  // 0 unless NodeConfig::publish_hash.
  std::uint64_t replica_hash = 0;
  std::uint64_t snapshot_index = 0;
  bool recovering = false;
};

// One replica: a network thread (Asio), a core thread that owns Raft and the engine, and a storage
// thread that group-commits. The core never blocks on disk or network: it hands writes to the
// storage thread while that has room and holds every message that depends on them until they are
// durable. The one exception is a node that lost its disk, which removes its marker, and
// waits for that, once it has recovered.
class Node {
 public:
  using OutcomeHandler = std::function<void(std::uint64_t index, const engine::LentOutcome&)>;
  // first_seq numbers the entry's first sequenced record (see Replica::sequenced).
  using EntryHandler = std::function<void(const consensus::Entry&, std::uint64_t first_seq)>;
  using SnapshotHandler = std::function<void(std::uint64_t applied, std::uint64_t next_seq,
                                             std::vector<std::byte> image)>;

  Node(NodeConfig config, OutcomeHandler on_outcome = {});
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  Node(Node&&) = delete;
  Node& operator=(Node&&) = delete;
  ~Node();

  // Runs on the core thread after each entry is applied; set before start.
  void on_entry(EntryHandler handler) { on_entry_ = std::move(handler); }
  // Runs on the storage thread before each group commit reaches the disk; set before start.
  void before_sync(std::function<void()> hook) { before_sync_ = std::move(hook); }

  void start();
  // Stops the core first, then the network, then drains the storage thread.
  void stop();

  // From one client-facing thread: a command record for the leader to replicate.
  void submit(std::vector<std::byte> command) noexcept;
  // The same without waiting for room: false, with the command left as it was, if there is none.
  bool try_submit(std::vector<std::byte>& command) noexcept;

  // From the client-facing thread: done runs on the core thread with the replica image, between
  // two applies, so whatever the core publishes alongside is consistent with it. The image is no
  // older than the request. Building one holds the core, so it rests in between and the next may
  // wait: however many are asked for, they take a tenth of its time at most.
  void request_snapshot(SnapshotHandler done) noexcept;

  [[nodiscard]] NodeStatus status() const noexcept;
  [[nodiscard]] std::uint16_t port() const { return transport_.port(); }

 private:
  // What readies_ writes to, sends through and applies to.
  struct Disk {
    Node* node;
    void submit(consensus::Write write) const;
    [[nodiscard]] std::uint64_t synced() const;
  };
  struct Wire {
    Node* node;
    void send(consensus::Message&& message) const;
  };
  struct Machine {
    Node* node;
    void apply(const consensus::Entry& entry) const;
    void restore(const consensus::Snapshot& snapshot) const;
  };

  void run(const std::stop_token& stop);
  bool propose_commands();
  bool serve_snapshot(std::chrono::steady_clock::time_point begun);
  void finish_recovery();
  void apply(const consensus::Entry& entry);
  void report_refused_matches(std::chrono::steady_clock::time_point now);
  void report_disk(std::chrono::steady_clock::time_point now);
  void publish();
  io::StorageThread& storage_thread() noexcept;

  NodeConfig config_;
  OutcomeHandler on_outcome_;
  EntryHandler on_entry_;
  std::function<void()> before_sync_;
  io::DiskStorage storage_;
  io::Durable recovered_;
  engine::Replica replica_;
  consensus::Raft raft_;
  SpscQueue<consensus::Message> inbox_{8192};
  SpscQueue<std::vector<std::byte>> commands_{8192};
  SpscQueue<SnapshotHandler> snapshots_{64};
  io::Transport transport_;
  std::optional<io::StorageThread> storage_thread_;
  consensus::ReadyQueue readies_;
  std::optional<std::vector<std::byte>> deferred_;
  // The LOST_STATE marker is on disk: from a start without durable state until every write that
  // recovery depended on is durable.
  bool recovering_ = false;
  bool sent_ = false;
  std::chrono::steady_clock::time_point next_snapshot_;
  std::uint64_t reported_refusals_ = 0;
  std::chrono::steady_clock::time_point next_report_;
  StallWatch disk_watch_;
  struct alignas(kFalseSharingRange) Published {
    std::atomic<consensus::Role> role{consensus::Role::kFollower};
    std::atomic<std::uint32_t> leader{0};
    std::atomic<std::uint64_t> term{0};
    std::atomic<std::uint64_t> commit{0};
    std::atomic<std::uint64_t> applied{0};
    std::atomic<std::uint64_t> replica_hash{0};
    std::atomic<std::uint64_t> snapshot_index{0};
    std::atomic<bool> recovering{false};
  };
  Published published_;
  std::jthread core_;
};

}  // namespace rme::node
