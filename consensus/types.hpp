#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "core/strong.hpp"

namespace rme::consensus {

struct TermTag {
  static constexpr bool kAdditive = true;
};
struct IndexTag {
  static constexpr bool kAdditive = true;
};
struct NodeIdTag {
  static constexpr bool kAdditive = false;
};
struct IncarnationTag {
  static constexpr bool kAdditive = false;
};

using Term = Strong<std::uint64_t, TermTag>;
using Index = Strong<std::uint64_t, IndexTag>;
using NodeId = Strong<std::uint32_t, NodeIdTag>;
// Names one run of a node, from start to exit; 0 stands for a run nobody has heard of yet. A
// request names the run it is meant for and its answer repeats that, so a message that outlived a
// run cannot pass for one to or from the next.
using Incarnation = Strong<std::uint64_t, IncarnationTag>;

enum class EntryType : std::uint8_t { kNoop, kCommand };

// The most a leader packs into one entry.
inline constexpr std::size_t kMaxEntryBytes = std::size_t{64} << 10U;

struct Entry {
  Term term;
  Index index;
  EntryType type = EntryType::kCommand;
  std::vector<std::byte> data;

  friend bool operator==(const Entry&, const Entry&) = default;
};

struct HardState {
  Term term;
  std::optional<NodeId> vote;

  friend bool operator==(const HardState&, const HardState&) = default;
};

// Copies share the bytes: the disk and the network may still read an image when the next replaces
// it.
class Image {
 public:
  Image() = default;
  Image(std::vector<std::byte> bytes)
      : bytes_(std::make_shared<const std::vector<std::byte>>(std::move(bytes))) {}

  [[nodiscard]] const std::byte* data() const noexcept { return all().data(); }
  [[nodiscard]] std::size_t size() const noexcept { return all().size(); }
  [[nodiscard]] auto begin() const noexcept { return all().begin(); }
  [[nodiscard]] auto end() const noexcept { return all().end(); }

  friend bool operator==(const Image& a, const Image& b) noexcept {
    return std::ranges::equal(a, b);
  }

 private:
  [[nodiscard]] std::span<const std::byte> all() const noexcept {
    return bytes_ ? std::span<const std::byte>(*bytes_) : std::span<const std::byte>();
  }

  std::shared_ptr<const std::vector<std::byte>> bytes_;
};

// State machine image at index (term is the log term there); the log keeps only what follows.
struct Snapshot {
  Index index;
  Term term;
  Image data;

  friend bool operator==(const Snapshot&, const Snapshot&) = default;
};

struct VoteRequest {
  Index last_index;
  Term last_term;
  bool pre_vote = false;
  Incarnation from = Incarnation(0);

  friend bool operator==(const VoteRequest&, const VoteRequest&) = default;
};

struct VoteResponse {
  bool granted = false;
  bool pre_vote = false;
  Incarnation to = Incarnation(0);

  friend bool operator==(const VoteResponse&, const VoteResponse&) = default;
};

struct AppendRequest {
  Index prev_index;
  Term prev_term;
  std::vector<Entry> entries;
  Index commit;
  // No default, so a request that names nobody does not compile: its answers would be ignored.
  Incarnation to;

  friend bool operator==(const AppendRequest&, const AppendRequest&) = default;
};

struct AppendResponse {
  bool success = false;
  // How far the logs agree, or for a rejection the prev_index it refused.
  Index match;
  Index conflict_index;
  Term conflict_term;
  // The follower lost its durable state and is still recovering it. Its log is accurate, but it
  // may have helped commit entries it no longer holds, so its match must not count toward commit.
  bool recovering = false;
  // The run that answers, and the run the request was meant for.
  Incarnation from = Incarnation(0);
  Incarnation asked = Incarnation(0);

  friend bool operator==(const AppendResponse&, const AppendResponse&) = default;
};

struct InstallSnapshot {
  Snapshot snapshot;
  Incarnation to;

  friend bool operator==(const InstallSnapshot&, const InstallSnapshot&) = default;
};

using Body =
    std::variant<VoteRequest, VoteResponse, AppendRequest, AppendResponse, InstallSnapshot>;

struct Message {
  NodeId from;
  NodeId to;
  Term term;
  Body body;

  friend bool operator==(const Message&, const Message&) = default;
};

// Persist hard_state, snapshot and entries, then send messages, then restore the state machine from
// the snapshot if there is one, then apply committed entries.
struct Ready {
  std::optional<HardState> hard_state;
  std::optional<Snapshot> snapshot;
  std::vector<Entry> entries;
  std::vector<Message> messages;
  std::vector<Entry> committed;

  [[nodiscard]] bool empty() const noexcept {
    return !hard_state && !snapshot && entries.empty() && messages.empty() && committed.empty();
  }
};

}  // namespace rme::consensus
