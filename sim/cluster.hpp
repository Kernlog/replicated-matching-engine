#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "consensus/node.hpp"
#include "consensus/raft.hpp"
#include "consensus/types.hpp"
#include "core/hash.hpp"
#include "core/rng.hpp"
#include "sim/checker.hpp"
#include "sim/clients.hpp"
#include "sim/clock.hpp"
#include "sim/disk.hpp"
#include "sim/engine_machine.hpp"
#include "sim/event_queue.hpp"
#include "sim/network.hpp"
#include "sim/situations.hpp"
#include "sim/storage.hpp"

namespace rme::sim {

// Odds are "one in N" per node tick (crash) or per Ready (crash inside sync); 0 turns a fault off.
struct FaultConfig {
  std::uint32_t crash_one_in = 3000;
  // Loses a node's whole disk; it rejoins in lost-state recovery. One node at a time, never while
  // another is down or still recovering, since a majority of lost disks is unrecoverable.
  std::uint32_t wipe_one_in = 0;
  std::uint32_t sync_crash_one_in = 0;
  bool torn_writes = true;
  Time min_down = Time(100);
  Time max_down = Time(2000);
};

// How long a sync takes. Writes that arrive meanwhile share the next one.
struct StorageConfig {
  // Up to this long, picked per sync; 0 makes every write durable before the next step.
  Time max_sync = Time(0);
  // Per mille of syncs that take up to max_stall instead.
  std::uint32_t stall = 0;
  Time max_stall = Time(1000);
  // One in this many syncs hangs for up to max_hang, on one disk at a time; 0 turns it off.
  std::uint32_t hang_one_in = 0;
  Time max_hang = Time(0);
  // How many writes may wait for the sync that runs, as in a node's ring; 0 for any number.
  std::size_t room = 0;
  // One in this many messages waits for the next event, so that one Ready covers both, as when the
  // core finds several in its inbox.
  std::uint32_t batch_one_in = 0;
};

// Per leader tick, each idle client issues its next command with propose_per_mille odds.
struct WorkloadConfig {
  std::uint32_t propose_per_mille = 300;
  ClientConfig clients;
  // Every node compacts its log once this many entries are applied past its snapshot; 0 never.
  std::uint64_t snapshot_every = 256;
  // Or once those entries hold this many bytes; 0 for no such limit.
  std::uint64_t snapshot_every_bytes = 0;
  Time stop_at = Time(~std::uint64_t{0});
};

// Raft knobs the swarm varies; production defaults otherwise.
struct RaftKnobs {
  std::uint32_t election_ticks = 10;
  std::size_t max_entries_per_append = 64;
  std::uint32_t max_inflight = 8;
  bool pre_vote = true;
  bool check_quorum = true;
};

struct SimConfig {
  std::uint64_t seed = 1;
  std::uint32_t nodes = 3;
  Time tick_interval = Time(10);
  Time duration = Time(100'000);
  // After duration every fault stops, slow storage included, and down nodes restart. Within this
  // window a majority must then apply an entry past anything that existed before the heal, and no
  // node may be stuck short of it or in recovery from a lost disk.
  Time heal_window = Time(20'000);
  NetworkConfig network;
  FaultConfig faults;
  StorageConfig storage;
  WorkloadConfig workload;
  RaftKnobs raft;
  engine::ReplicaConfig replica = EngineMachine::replica_config();
};

struct SimStats {
  std::uint64_t trace_hash = 0;
  std::uint64_t delivered = 0;
  std::uint64_t proposed = 0;
  std::uint64_t applied = 0;
  std::uint64_t crashes = 0;
  std::uint64_t sync_crashes = 0;
  std::uint64_t wipes = 0;
  std::uint64_t snapshots = 0;
  std::uint64_t syncs = 0;
  std::uint64_t writes = 0;
  ClientStats clients;
  Time recovered_after = Time(0);
  NetworkStats network;
  SituationCounts reached{};
  std::vector<std::string> violations;
};

// N Raft nodes running the matching engine over the fake clock, network and disks. Every choice
// (timing, faults, workload) comes from the seed, so a run replays exactly.
class Cluster {
 public:
  explicit Cluster(const SimConfig& config);

  SimStats run();

  [[nodiscard]] std::size_t size() const noexcept { return nodes_.size(); }
  [[nodiscard]] const consensus::Raft& node(std::size_t i) const { return nodes_.at(i); }
  [[nodiscard]] const EngineMachine& machine(std::size_t i) const { return machines_.at(i); }
  [[nodiscard]] bool up(std::size_t i) const { return up_.at(i); }
  [[nodiscard]] Time now() const noexcept { return queue_.now(); }
  // The last index any node held when the faults ended.
  [[nodiscard]] consensus::Index heal_mark() const noexcept { return heal_mark_; }
  [[nodiscard]] const Checker& checker() const noexcept { return checker_; }

 private:
  struct Wire {
    Network* network = nullptr;
    const Disk* disk = nullptr;
    Checker* checker = nullptr;
    const consensus::Raft* raft = nullptr;
    void send(consensus::Message&& message) const;
  };

  struct Applier {
    EngineMachine* machine = nullptr;
    const Disk* disk = nullptr;
    Checker* checker = nullptr;
    Clients* clients = nullptr;
    consensus::NodeId node;
    bool leader = false;
    void apply(const consensus::Entry& entry) const;
    void restore(const consensus::Snapshot& snapshot) const;
  };

  void on_tick(const Tick& tick);
  void on_delivery(const consensus::Message& message);
  void on_synced(const Synced& synced);
  void propose(std::size_t i);
  void wipe(std::size_t i);
  [[nodiscard]] bool can_wipe() const;
  void process(std::size_t i);
  [[nodiscard]] bool has_room(std::size_t i) const;
  // Starts the next sync if storage is idle. False if the node crashed in it.
  bool sync(std::size_t i);
  bool finish_sync(std::size_t i);
  [[nodiscard]] Time sync_time();
  void observe(std::size_t i);
  void check_logs();
  void heal();
  [[nodiscard]] bool caught_up() const;
  [[nodiscard]] bool recovered() const;
  [[nodiscard]] bool in_recovery(std::size_t i) const;
  void check_liveness();
  bool step_until(Time end, bool stop_on_recovery);
  void crash(std::size_t i, Crash mode);
  void restart(std::size_t i);
  [[nodiscard]] bool roll(std::uint32_t one_in);
  void note(Situation situation) noexcept;
  void step(std::size_t i, const consensus::Message& message);
  void note_crash(std::size_t i);
  void note_leader(std::size_t i);

  SimConfig config_;
  Rng rng_;
  EventQueue queue_;
  Clock clock_;
  Network network_;
  Clients clients_;
  std::vector<codec::ClientRecordBytes> proposals_;
  std::vector<consensus::RaftConfig> configs_;
  std::vector<consensus::Raft> nodes_;
  std::vector<Storage> storages_;
  std::vector<consensus::ReadyQueue> queues_;
  // Counts the runs of each node, so a sync does not finish for the next one.
  std::vector<std::uint64_t> runs_;
  std::vector<EngineMachine> machines_;
  std::vector<bool> up_;
  std::vector<Time> down_until_;
  Time hangs_until_;
  std::vector<bool> lost_;
  // What a node held when it lost its disk: its earlier acks stay good for that until it votes.
  std::vector<Disk> lost_disks_;
  std::vector<consensus::Index> commits_;
  std::vector<Time> progressed_at_;
  std::vector<consensus::Role> roles_;
  Checker checker_;
  std::uint64_t events_ = 0;
  bool healed_ = false;
  consensus::Index heal_mark_;
  Hasher trace_;
  SimStats stats_;
};

}  // namespace rme::sim
