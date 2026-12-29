#include <CLI/CLI.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "core/hash.hpp"
#include "engine/event_words.hpp"
#include "engine/replica.hpp"
#include "engine/wire.hpp"
#include "io/disk_storage.hpp"
#include "io/frame.hpp"
#include "io/fs.hpp"
#include "io/wal.hpp"

// Checks every ack against each node's state and against the committed log, rebuilt from records
// that compaction dropped but the WAL files still hold. What a clean result does not cover:
//   - acks counted as seq_only, possible only with --allow-gaps: a snapshot's session table had
//     passed them, but their index, events and single execution are unknown;
//   - a live follower's state in a run without snapshots: replays use this binary's engine, so
//     only a snapshot, or an ack the node sent as leader, shows a book that went wrong.
namespace {

using rme::consensus::Entry;
using rme::consensus::Index;
using Key = std::pair<std::uint64_t, std::uint64_t>;

struct Applied {
  std::uint64_t index = 0;
  std::uint64_t digest = 0;
};

struct SessionState {
  std::uint64_t last_seq = 0;
  std::uint64_t last_index = 0;
  std::uint64_t digest = 0;
};

// Records of the entries a node has compacted away, by index; an installed snapshot leaves a hole.
struct Compacted {
  std::map<std::uint64_t, Entry> entries;
  std::uint64_t through = 0;
  std::uint64_t snapshots = 0;
  std::uint64_t installs = 0;
};

struct Node {
  std::string name;
  std::optional<rme::consensus::Snapshot> snapshot;
  std::vector<Entry> log;
  Compacted compacted;
  std::map<std::uint64_t, SessionState> sessions;
  // (session, seq) to every index above the snapshot that executed it.
  std::map<Key, std::vector<Applied>> applied;
  std::map<std::uint64_t, std::uint64_t> hash_at;
  bool snapshot_proven = false;

  [[nodiscard]] std::uint64_t base() const { return snapshot ? snapshot->index.value() : 0; }
  [[nodiscard]] std::uint64_t last() const { return base() + log.size(); }
  [[nodiscard]] const Entry& entry(std::uint64_t index) const { return log[index - base() - 1]; }
  [[nodiscard]] std::uint64_t term_at(std::uint64_t index) const {
    if (index == base()) {
      return snapshot ? snapshot->term.value() : 0;
    }
    return entry(index).term.value();
  }
};

class Violations {
 public:
  void add(const std::string& what) {
    if (++count_ <= 20) {
      std::cout << "VIOLATION " << what << '\n';
    }
  }
  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }

 private:
  std::uint64_t count_ = 0;
};

std::uint64_t events_digest(std::span<const rme::engine::Event> events) {
  rme::Hasher hasher;
  for (const rme::engine::Event& event : events) {
    for (const std::uint64_t word : rme::engine::to_words(event)) {
      hasher.add(word);
    }
  }
  return hasher.digest();
}

std::uint64_t state_digest(const rme::engine::Replica& replica) {
  rme::Hasher hasher(replica.hash());
  hasher.add(replica.sequenced());
  return hasher.digest();
}

void drop_after(std::map<std::uint64_t, Entry>& entries, std::uint64_t index) {
  entries.erase(entries.upper_bound(index), entries.end());
}

// Everything at or below a mark is committed, so only entries above the previous mark can be stale.
void mark(Compacted& out, Index index, rme::consensus::Term term) {
  ++out.snapshots;
  const auto held = out.entries.find(index.value());
  if (held == out.entries.end() || held->second.term != term) {
    ++out.installs;
    drop_after(out.entries, out.through);
  }
  out.through = index.value();
}

void take_record(Compacted& out, const rme::io::RecordHeader& header,
                 std::span<const std::byte> body) {
  if (header.kind == rme::io::RecordKind::kSnapshot) {
    mark(out, Index(header.index), rme::consensus::Term(header.term));
    return;
  }
  const bool gap = !out.entries.empty() && header.index > out.entries.rbegin()->first + 1;
  drop_after(out.entries, gap ? out.through : header.index - 1);
  out.entries.insert_or_assign(header.index, Entry{.term = rme::consensus::Term(header.term),
                                                   .index = Index(header.index),
                                                   .type = header.entry_type,
                                                   .data = {body.begin(), body.end()}});
}

// Reads the WAL files directly, because opening the storage skips what its snapshot covers. Run
// after that open, which has verified every CRC and zeroed any torn tail.
Compacted compacted_entries(const std::filesystem::path& wal,
                            const std::optional<rme::consensus::Snapshot>& snapshot) {
  std::set<std::filesystem::path> segments;
  for (const auto& item : std::filesystem::directory_iterator(wal)) {
    if (item.path().extension() == ".wal") {
      segments.insert(item.path());
    }
  }
  Compacted out;
  for (const std::filesystem::path& segment : segments) {
    const std::vector<std::byte> data = rme::io::read_file(segment);
    std::span<const std::byte> rest(data);
    while (rest.size() >= sizeof(rme::io::RecordHeader)) {
      rme::io::RecordHeader header;
      std::memcpy(&header, rest.data(), sizeof header);
      if (header.index == 0) {
        break;
      }
      take_record(out, header, rest.subspan(sizeof header, header.length));
      rest = rest.subspan(sizeof header + rme::io::padded(header.length));
    }
  }
  // A crash can leave a snapshot whose mark never reached the WAL.
  if (snapshot && snapshot->index.value() > out.through) {
    mark(out, snapshot->index, snapshot->term);
  }
  drop_after(out.entries, out.through);
  return out;
}

// The session table at the head of a replica snapshot, whose layout Replica::snapshot defines.
std::map<std::uint64_t, SessionState> read_sessions(const rme::consensus::Snapshot& snapshot) {
  constexpr std::uint32_t kReplicaVersion = 2;
  rme::engine::wire::Reader in(snapshot.data, kReplicaVersion);
  static_cast<void>(in.u64());
  static_cast<void>(in.u64());
  const std::uint64_t count = in.u64();
  std::map<std::uint64_t, SessionState> sessions;
  for (std::uint64_t i = 0; i < count && in.ok(); ++i) {
    const std::uint64_t id = in.u64();
    SessionState& session = sessions[id];
    session.last_seq = in.u64();
    session.last_index = in.u64();
    const std::uint64_t words = in.u64() * std::tuple_size_v<rme::engine::EventWords>;
    rme::Hasher hasher;
    for (std::uint64_t w = 0; w < words && in.ok(); ++w) {
      hasher.add(in.u64());
    }
    session.digest = hasher.digest();
  }
  if (!in.ok()) {
    throw std::runtime_error("the snapshot's session table does not decode");
  }
  return sessions;
}

Node load(const std::string& name, const std::filesystem::path& dir) {
  // Opening the storage would create a missing directory and audit it as an empty log.
  if (!std::filesystem::is_directory(dir / "wal")) {
    throw std::runtime_error("no wal directory");
  }
  // Opening may append a missing snapshot mark but no entries, and a tiny segment size keeps it
  // from growing the files.
  rme::io::DiskStorage storage(dir, {.segment_bytes = 1});
  rme::io::Durable durable = storage.take_recovered();
  Node node{.name = name,
            .snapshot = std::move(durable.snapshot),
            .log = std::move(durable.log),
            .compacted = {},
            .sessions = {},
            .applied = {},
            .hash_at = {}};
  if (node.snapshot) {
    node.compacted = compacted_entries(dir / "wal", node.snapshot);
    node.sessions = read_sessions(*node.snapshot);
  }
  if (!node.log.empty() && node.log.front().index.value() != node.base() + 1) {
    throw std::runtime_error("the log does not continue its snapshot");
  }
  return node;
}

std::vector<Node> load_all(const std::string& kind, const std::vector<std::string>& dirs) {
  std::vector<Node> nodes;
  for (const std::string& dir : dirs) {
    try {
      nodes.push_back(load(kind + " " + std::to_string(nodes.size() + 1), dir));
    } catch (const std::exception& error) {
      throw std::runtime_error("cannot read " + dir + ": " + error.what());
    }
  }
  return nodes;
}

rme::engine::Replica starting_state(const Node& node) {
  if (!node.snapshot) {
    return rme::engine::Replica();
  }
  std::optional<rme::engine::Replica> replica = rme::engine::Replica::restore(node.snapshot->data);
  if (!replica || replica->applied_index() != node.base()) {
    throw std::runtime_error(node.name + ": its snapshot does not restore to index " +
                             std::to_string(node.base()));
  }
  return std::move(*replica);
}

void replay(Node& node, const std::set<std::uint64_t>& snapshot_indexes) {
  rme::engine::Replica replica = starting_state(node);
  if (node.snapshot) {
    node.hash_at[node.base()] = state_digest(replica);
  }
  for (const Entry& entry : node.log) {
    const std::uint64_t index = entry.index.value();
    replica.apply(index, entry.data, [&](const rme::engine::LentOutcome& outcome) {
      if (outcome.result == rme::engine::SessionResult::kApplied) {
        node.applied[{outcome.client, outcome.seq}].push_back(
            {.index = index, .digest = events_digest(outcome.events)});
      }
    });
    if (index % 64 == 0 || snapshot_indexes.contains(index)) {
      node.hash_at[index] = state_digest(replica);
    }
  }
}

// Joins what every node compacted into one log from index 1 up to the first hole.
Node committed_log(const std::vector<Node>& nodes, Violations& violations) {
  std::map<std::uint64_t, const Entry*> merged;
  for (const Node& node : nodes) {
    for (const auto& [index, entry] : node.compacted.entries) {
      const auto [at, added] = merged.emplace(index, &entry);
      if (!added && *at->second != entry) {
        violations.add(node.name + " committed a different entry at index " +
                       std::to_string(index));
        break;
      }
    }
  }
  Node committed;
  committed.name = "committed log";
  for (const auto& [index, entry] : merged) {
    if (index != committed.log.size() + 1) {
      break;
    }
    committed.log.push_back(*entry);
  }
  return committed;
}

void check_duplicates(const Node& node, const Node& committed, Violations& violations) {
  for (const auto& [key, runs] : node.applied) {
    const auto below = committed.applied.find(key);
    const bool ran_below =
        below != committed.applied.end() && below->second.front().index <= node.base();
    if (const std::size_t times = runs.size() + (ran_below ? 1U : 0U); times > 1) {
      violations.add(node.name + " executed session " + std::to_string(key.first) + " seq " +
                     std::to_string(key.second) + " " + std::to_string(times) + " times");
    }
  }
}

// Logs may end differently, but an index and term name one entry and all before it (Raft 5.3), so
// logs whose terms differ somewhere must not agree on a term at any later index.
std::uint64_t compare_states(const Node& a, const Node& b, Violations& violations) {
  const std::string who = a.name + " and " + b.name;
  const std::uint64_t start = std::max(a.base(), b.base());
  const std::uint64_t common = std::min(a.last(), b.last());
  std::uint64_t compared = 0;
  bool diverged = false;
  for (std::uint64_t index = start; index <= common; ++index) {
    if (a.term_at(index) != b.term_at(index)) {
      if (index == a.base() && index == b.base()) {
        violations.add(who + " have snapshots of different logs at index " + std::to_string(index));
        break;
      }
      diverged = true;
      continue;
    }
    if (diverged || (index > start && a.entry(index) != b.entry(index))) {
      violations.add(who + " hold different logs though both have term " +
                     std::to_string(a.term_at(index)) + " at index " + std::to_string(index));
      break;
    }
    const auto hash_a = a.hash_at.find(index);
    const auto hash_b = b.hash_at.find(index);
    if (hash_a == a.hash_at.end() || hash_b == b.hash_at.end()) {
      continue;
    }
    ++compared;
    if (hash_a->second != hash_b->second) {
      violations.add(who + " disagree on the book or sessions at index " + std::to_string(index));
      break;
    }
  }
  return compared;
}

std::uint64_t check_states(std::vector<Node>& nodes, const Node& committed,
                           Violations& violations) {
  std::uint64_t compared = 0;
  for (std::size_t a = 0; a < nodes.size(); ++a) {
    Node& node = nodes[a];
    for (std::size_t b = a + 1; b < nodes.size(); ++b) {
      compared += compare_states(node, nodes[b], violations);
    }
    if (!node.snapshot || node.base() > committed.last()) {
      continue;
    }
    if (node.term_at(node.base()) != committed.term_at(node.base())) {
      violations.add(node.name + " has a snapshot of another log at index " +
                     std::to_string(node.base()));
      continue;
    }
    compared += compare_states(node, committed, violations);
    node.snapshot_proven = node.hash_at.at(node.base()) == committed.hash_at.at(node.base());
  }
  return compared;
}

struct Ack {
  Key key;
  std::uint64_t index = 0;
  std::uint64_t digest = 0;
  bool duplicate = false;
};

bool executed(const Node& node, const Ack& ack) {
  const auto found = node.applied.find(ack.key);
  if (found == node.applied.end()) {
    return false;
  }
  const Applied& run = found->second.front();
  return run.digest == ack.digest &&
         (ack.duplicate ? run.index <= ack.index : run.index == ack.index);
}

enum class Holds : std::uint8_t { kNo, kSeqOnly, kExactly, kContradicts };

// What the snapshot's session table alone says about a command that is not in the log above it.
Holds in_snapshot(const Node& node, const Ack& ack) {
  const bool covered = ack.index <= node.base();
  const auto found = node.sessions.find(ack.key.first);
  if (found == node.sessions.end()) {
    constexpr rme::engine::ReplicaConfig kLimits;
    const bool may_be_forgotten =
        covered && (node.base() - ack.index > kLimits.session_ttl_entries ||
                    node.sessions.size() >= kLimits.max_sessions);
    return covered && !may_be_forgotten ? Holds::kContradicts : Holds::kNo;
  }
  const SessionState& session = found->second;
  if (session.last_seq == ack.key.second) {
    const bool same =
        session.digest == ack.digest &&
        (ack.duplicate ? session.last_index <= ack.index : session.last_index == ack.index);
    return same ? Holds::kExactly : Holds::kContradicts;
  }
  if (session.last_seq < ack.key.second) {
    return covered ? Holds::kContradicts : Holds::kNo;
  }
  // A command is acked before its session sends the next one, so a snapshot older than the ack
  // cannot be past it.
  return covered ? Holds::kSeqOnly : Holds::kContradicts;
}

Holds holds(const Node& node, const Ack& ack, bool in_committed) {
  if (executed(node, ack)) {
    return Holds::kExactly;
  }
  if (!node.snapshot) {
    return Holds::kNo;
  }
  // The snapshot equals a replay that ran the command, even if its session has expired since.
  if (in_committed && node.snapshot_proven && ack.index <= node.base()) {
    return Holds::kExactly;
  }
  return in_snapshot(node, ack);
}

struct Counts {
  std::uint64_t acked = 0;
  std::uint64_t seq_only = 0;
  std::uint64_t indeterminate = 0;
};

void check_ack(const Ack& ack, std::span<const Node> nodes, const Node& committed, Counts& counts,
               Violations& violations) {
  const std::string what = "acked session " + std::to_string(ack.key.first) + " seq " +
                           std::to_string(ack.key.second) + " at index " +
                           std::to_string(ack.index);
  const bool in_committed = executed(committed, ack);
  if (ack.index <= committed.last() && !in_committed) {
    violations.add(what + " is not in the committed log");
  }
  std::size_t exactly = 0;
  std::size_t held = 0;
  for (const Node& node : nodes) {
    const Holds state = holds(node, ack, in_committed);
    if (state == Holds::kContradicts) {
      violations.add(what + " is contradicted by the snapshot of " + node.name);
    }
    exactly += state == Holds::kExactly ? 1U : 0U;
    held += state == Holds::kExactly || state == Holds::kSeqOnly ? 1U : 0U;
  }
  ++counts.acked;
  if (held * 2 <= nodes.size()) {
    violations.add(what + " is held by " + std::to_string(held) + " nodes");
  } else if (exactly * 2 <= nodes.size()) {
    ++counts.seq_only;
  }
}

Counts check_acks(const std::string& path, std::span<const Node> nodes, const Node& committed,
                  Violations& violations) {
  Counts counts;
  std::ifstream history(path);
  if (!history) {
    throw std::runtime_error("cannot read " + path);
  }
  std::string line;
  while (std::getline(history, line)) {
    std::istringstream fields(line);
    std::uint64_t worker = 0;
    std::int64_t start = 0;
    std::int64_t end = 0;
    std::string outcome;
    Ack ack;
    fields >> worker >> ack.key.first >> ack.key.second >> start >> end >> outcome >> ack.index >>
        ack.digest;
    if (!fields || (outcome != "ok" && outcome != "dup" && outcome != "info")) {
      throw std::runtime_error("bad line in " + path + ": " += line);
    }
    if (outcome == "info") {
      ++counts.indeterminate;
      continue;
    }
    ack.duplicate = outcome == "dup";
    check_ack(ack, nodes, committed, counts, violations);
  }
  if (counts.acked == 0) {
    throw std::runtime_error(path + " has no acked command, so there is nothing to audit");
  }
  return counts;
}

struct Options {
  std::string history;
  std::vector<std::string> data;
  std::vector<std::string> wiped;
  std::uint64_t snapshot_every = 0;
  bool allow_gaps = false;
};

// Without this a compacting run that never compacted, or a full-log run that did, would pass while
// checking something other than what its name says.
void check_mode(const std::vector<Node>& nodes, std::uint64_t snapshot_every) {
  const auto snapshotted =
      std::ranges::count_if(nodes, [](const Node& node) { return node.snapshot.has_value(); });
  if (snapshot_every == 0 && snapshotted != 0) {
    throw std::runtime_error("a node holds a snapshot, but the run had snapshots off");
  }
  if (snapshot_every != 0 && snapshotted == 0) {
    throw std::runtime_error("no node holds a snapshot, so the run never compacted");
  }
}

std::uint64_t newest_snapshot(const std::vector<Node>& nodes) {
  std::uint64_t newest = 0;
  for (const Node& node : nodes) {
    newest = std::max(newest, node.base());
  }
  return newest;
}

void print_compaction(const std::vector<Node>& nodes, const Node& committed) {
  for (const Node& node : nodes) {
    if (!node.snapshot) {
      std::cout << node.name << ": no snapshot\n";
      continue;
    }
    std::cout << node.name << ": snapshot_at=" << node.base()
              << " snapshots=" << node.compacted.snapshots
              << " installed=" << node.compacted.installs
              << " proven=" << (node.snapshot_proven ? "yes" : "no") << '\n';
  }
  std::cout << "committed log: replayed 1.." << committed.last() << " of 1.."
            << newest_snapshot(nodes) << '\n';
}

// Without this a run with no violation could pass although it checked less than its mode promises.
void check_coverage(const std::vector<Node>& nodes, std::size_t members, const Node& committed,
                    bool allow_gaps) {
  if (const std::uint64_t newest = newest_snapshot(nodes);
      !allow_gaps && committed.last() < newest) {
    throw std::runtime_error("no disk holds entry " + std::to_string(committed.last() + 1) +
                             ", below a snapshot at " + std::to_string(newest));
  }
  // Once a disk with a snapshot is lost, the others have compacted what its node needs.
  const bool must_install =
      std::any_of(nodes.begin() + static_cast<std::ptrdiff_t>(members), nodes.end(),
                  [](const Node& wiped) { return wiped.snapshot.has_value(); });
  if (must_install &&
      std::ranges::none_of(nodes, [](const Node& node) { return node.compacted.installs != 0; })) {
    throw std::runtime_error("a compacted disk was wiped, but no node installed a snapshot");
  }
}

bool audit(const Options& options) {
  std::vector<Node> nodes = load_all("node", options.data);
  check_mode(nodes, options.snapshot_every);
  const std::size_t members = nodes.size();
  std::ranges::move(load_all("wiped disk", options.wiped), std::back_inserter(nodes));

  Violations violations;
  Node committed = committed_log(nodes, violations);
  std::set<std::uint64_t> snapshot_indexes;
  for (const Node& node : nodes) {
    snapshot_indexes.insert(node.base());
  }
  replay(committed, snapshot_indexes);
  for (Node& node : nodes) {
    replay(node, snapshot_indexes);
    check_duplicates(node, committed, violations);
  }
  const std::uint64_t compared = check_states(nodes, committed, violations);
  if (options.snapshot_every != 0) {
    print_compaction(nodes, committed);
  }
  // A wiped disk is evidence of what was committed, but no longer a replica that holds it.
  const std::span<const Node> replicas = std::span(nodes).first(members);
  const Counts counts = check_acks(options.history, replicas, committed, violations);
  std::cout << "acked=" << counts.acked << " seq_only=" << counts.seq_only
            << " indeterminate=" << counts.indeterminate;
  for (std::size_t n = 0; n < replicas.size(); ++n) {
    std::cout << " log" << n + 1 << '=' << replicas[n].log.size();
  }
  std::cout << " hash_checks=" << compared << " violations=" << violations.count() << '\n';
  if (violations.count() != 0) {
    return false;
  }
  check_coverage(nodes, members, committed, options.allow_gaps);
  return true;
}

}  // namespace

// Exits 0 if the run is clean, 1 on a violation and 2 if the run could not be audited.
int main(int argc, char** argv) {
  CLI::App app{"Audit a chaos run"};
  Options options;
  app.add_option("--history", options.history)->required();
  app.add_option("--data", options.data, "Each node's data directory")->required();
  app.add_option("--wiped", options.wiped, "Data directories saved before a wipe deleted them");
  app.add_option("--snapshot-every", options.snapshot_every, "What the nodes ran with; 0 never")
      ->required();
  app.add_flag("--allow-gaps", options.allow_gaps,
               "Accept a committed log with entries that no disk holds any more");
  CLI11_PARSE(app, argc, argv);
  try {
    return audit(options) ? 0 : 1;
  } catch (const std::exception& error) {
    std::cerr << "audit failed: " << error.what() << '\n';
    return 2;
  }
}
