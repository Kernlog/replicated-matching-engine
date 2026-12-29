#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "engine/client_command.hpp"
#include "engine/event.hpp"
#include "engine/order_book.hpp"
#include "engine/session_table.hpp"

namespace rme::engine {

enum class SessionResult : std::uint8_t {
  kRegistered,
  kApplied,
  kDuplicate,
  kStale,
  kUnknownSession,
  kOutOfOrder,
};

struct Outcome {
  std::uint64_t client = 0;
  std::uint64_t seq = 0;
  SessionResult result = SessionResult::kUnknownSession;
  std::vector<Event> events;

  friend bool operator==(const Outcome&, const Outcome&) = default;
};

// An outcome on loan: its events are the session's own, and the session's next command overwrites
// them. It can be neither copied nor moved, so it cannot leave the call it was lent for; keep()
// makes the copy that can.
class LentOutcome {
 public:
  LentOutcome(std::uint64_t from, std::uint64_t number, SessionResult how,
              std::span<const Event> what) noexcept
      : client(from), seq(number), result(how), events(what) {}
  LentOutcome(const LentOutcome&) = delete;
  LentOutcome& operator=(const LentOutcome&) = delete;
  LentOutcome(LentOutcome&&) = delete;
  LentOutcome& operator=(LentOutcome&&) = delete;
  ~LentOutcome() = default;

  [[nodiscard]] Outcome keep() const {
    return {
        .client = client, .seq = seq, .result = result, .events = {events.begin(), events.end()}};
  }

  const std::uint64_t client;
  const std::uint64_t seq;
  const SessionResult result;
  const std::span<const Event> events;
};

struct ReplicaConfig {
  BookConfig book;
  std::uint64_t session_ttl_entries = 1U << 20U;
  // One entry can open a thousand sessions and one command leave 65,000 events, so the TTL alone
  // bounds neither. Past these limits the least recently used go first: a session is forgotten, a
  // stored result only dropped, which leaves its session's commands applied once.
  // Every replica has to use the same limits. A snapshot at them has to fit a frame, and the time
  // the core takes to build one has to stay below an election timeout.
  std::uint64_t max_sessions = 1U << 19U;
  std::uint64_t max_result_events = 1U << 19U;
};

// The largest Replica::snapshot() with this config.
[[nodiscard]] std::uint64_t max_snapshot_bytes(const ReplicaConfig& config);

class Replica {
 public:
  explicit Replica(ReplicaConfig config = {});

  using Sink = std::function<void(const LentOutcome&)>;

  // An entry can ask for a thousand large results, so they are lent one at a time.
  void apply(std::uint64_t log_index, std::span<const std::byte> batch, const Sink& sink);
  void apply(std::uint64_t log_index, std::span<const std::byte> batch, std::vector<Outcome>& out);

  [[nodiscard]] std::uint64_t hash() const;
  [[nodiscard]] std::vector<std::byte> snapshot() const;
  [[nodiscard]] static std::optional<Replica> restore(std::span<const std::byte> bytes,
                                                      ReplicaConfig config = {});

  [[nodiscard]] std::uint64_t applied_index() const noexcept { return applied_index_; }
  // Records sequenced so far: one per client record, one per entry without any. The market data
  // feed numbers its messages by this, and snapshots carry it, so the numbering survives restarts.
  [[nodiscard]] std::uint64_t sequenced() const noexcept { return sequenced_; }
  [[nodiscard]] const OrderBook& book() const noexcept { return book_; }

 private:
  using Used = std::pair<std::uint64_t, std::uint64_t>;

  Replica(ReplicaConfig config, OrderBook book);

  void expire(std::uint64_t log_index);
  [[nodiscard]] std::set<Used>& uses(const Session& session);
  [[nodiscard]] std::set<Used>& least_used();
  void forget_oldest();
  void drop_results();
  [[nodiscard]] std::uint64_t open_session(std::uint64_t log_index, std::uint64_t position);
  void execute(std::uint64_t log_index, const ClientCommand& command, const Sink& sink);

  ReplicaConfig config_;
  OrderBook book_;
  SessionTable sessions_;
  // Every session is in one of these, by last_index and id. The oldest result has to be at hand:
  // looking for it among half a million sessions without one would hold every replica for 100 ms.
  std::set<Used> with_result_;
  std::set<Used> without_result_;
  std::uint64_t result_events_ = 0;
  std::uint64_t applied_index_ = 0;
  std::uint64_t sequenced_ = 0;
};

}  // namespace rme::engine
