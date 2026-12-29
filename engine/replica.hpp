#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "engine/client_command.hpp"
#include "engine/event.hpp"
#include "engine/order_book.hpp"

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
  LentOutcome(const Outcome& outcome) noexcept  // NOLINT(google-explicit-constructor)
      : LentOutcome(outcome.client, outcome.seq, outcome.result, outcome.events) {}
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
};

struct Session {
  std::uint64_t last_seq = 0;
  std::uint64_t last_index = 0;
  std::vector<Event> events;

  friend bool operator==(const Session&, const Session&) = default;
};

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
  Replica(ReplicaConfig config, OrderBook book);

  void expire(std::uint64_t log_index);
  void touch(std::uint64_t id, Session& session, std::uint64_t log_index);
  [[nodiscard]] std::uint64_t open_session(std::uint64_t log_index, std::uint64_t position);
  void execute(std::uint64_t log_index, const ClientCommand& command, const Sink& sink);

  ReplicaConfig config_;
  OrderBook book_;
  std::map<std::uint64_t, Session> sessions_;
  std::set<std::pair<std::uint64_t, std::uint64_t>> by_last_index_;
  std::uint64_t applied_index_ = 0;
  std::uint64_t sequenced_ = 0;
};

}  // namespace rme::engine
