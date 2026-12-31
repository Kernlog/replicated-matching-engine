#include "engine/replica.hpp"

#include <algorithm>
#include <array>
#include <utility>

#include "codec/batch.hpp"
#include "core/assert.hpp"
#include "core/hash.hpp"
#include "engine/book_hash.hpp"
#include "engine/event_words.hpp"
#include "engine/snapshot.hpp"
#include "engine/wire.hpp"

namespace rme::engine {

namespace {

constexpr std::uint32_t kReplicaVersion = 2;
constexpr std::uint64_t kPositionBits = 20;
constexpr std::uint64_t kMaxBatchCommands = std::uint64_t{1} << kPositionBits;
constexpr std::uint64_t kMaxLogIndex = std::uint64_t{1} << (64 - kPositionBits);
constexpr std::size_t kEventSize = sizeof(EventWords);
constexpr std::size_t kSessionSize = 4 * sizeof(std::uint64_t);
constexpr std::size_t kCountersSize = 3 * sizeof(std::uint64_t);
// Room a session may keep past twice its result, so that small ones do not allocate each time.
constexpr std::size_t kSpareEvents = 4;

SessionResult classify(std::uint64_t seq, std::uint64_t last_seq) noexcept {
  if (seq == last_seq) {
    return SessionResult::kDuplicate;
  }
  if (seq < last_seq) {
    return SessionResult::kStale;
  }
  return seq == last_seq + 1 ? SessionResult::kApplied : SessionResult::kOutOfOrder;
}

}  // namespace

std::uint64_t max_snapshot_bytes(const ReplicaConfig& config) {
  return wire::kHeaderSize + kCountersSize + config.max_sessions * kSessionSize +
         config.max_result_events * kEventSize + max_snapshot_bytes(config.book);
}

Replica::Replica(ReplicaConfig config) : Replica(config, OrderBook(config.book)) {}

Replica::Replica(ReplicaConfig config, OrderBook book) : config_(config), book_(std::move(book)) {}

void Replica::apply(std::uint64_t log_index, std::span<const std::byte> batch, const Sink& sink) {
  RME_ASSERT(log_index > applied_index_ && log_index < kMaxLogIndex);
  applied_index_ = log_index;
  expire(log_index);
  const std::size_t count = batch.size() / codec::kClientRecordSize;
  sequenced_ += std::max<std::uint64_t>(count, 1);
  if (count > kMaxBatchCommands) {
    return;
  }
  std::uint64_t position = 0;
  static_cast<void>(codec::for_each_client_command(batch, [&](const ClientCommand& command) {
    if (command.client == kRegisterClient) {
      sink({open_session(log_index, position), command.seq, SessionResult::kRegistered, {}});
    } else {
      execute(log_index, command, sink);
    }
    ++position;
  }));
}

void Replica::apply(std::uint64_t log_index, std::span<const std::byte> batch,
                    std::vector<Outcome>& out) {
  apply(log_index, batch, [&out](const LentOutcome& outcome) { out.push_back(outcome.keep()); });
}

void Replica::expire(std::uint64_t log_index) {
  while (sessions_.size() != 0 &&
         log_index - least_used().begin()->first > config_.session_ttl_entries) {
    forget_oldest();
  }
}

std::set<Replica::Used>& Replica::uses(const Session& session) {
  return session.events.empty() ? without_result_ : with_result_;
}

// The set that starts with the least recently used of all sessions.
std::set<Replica::Used>& Replica::least_used() {
  if (without_result_.empty() || with_result_.empty()) {
    return with_result_.empty() ? without_result_ : with_result_;
  }
  return *with_result_.begin() < *without_result_.begin() ? with_result_ : without_result_;
}

void Replica::forget_oldest() {
  std::set<Used>& uses = least_used();
  RME_ASSERT(!uses.empty());
  const std::uint64_t id = uses.begin()->second;
  result_events_ -= sessions_.find(id)->events.size();
  sessions_.forget(id);
  uses.erase(uses.begin());
}

void Replica::drop_results() {
  while (result_events_ > config_.max_result_events) {
    RME_ASSERT(!with_result_.empty());
    auto oldest = with_result_.extract(with_result_.begin());
    std::vector<Event>& events = sessions_.find(oldest.value().second)->events;
    result_events_ -= events.size();
    events = std::vector<Event>();
    without_result_.insert(std::move(oldest));
  }
}

std::uint64_t Replica::open_session(std::uint64_t log_index, std::uint64_t position) {
  const std::uint64_t id = (log_index << kPositionBits) | position;
  sessions_.append(id, Session{.last_seq = 0, .last_index = log_index, .events = {}});
  without_result_.emplace(log_index, id);
  if (sessions_.size() > config_.max_sessions) {
    forget_oldest();
  }
  return id;
}

void Replica::execute(std::uint64_t log_index, const ClientCommand& command, const Sink& sink) {
  Session* const found = sessions_.find(command.client);
  if (found == nullptr) {
    sink({command.client, command.seq, SessionResult::kUnknownSession, {}});
    return;
  }
  Session& session = *found;
  const SessionResult result = classify(command.seq, session.last_seq);
  if (result == SessionResult::kApplied) {
    auto use = uses(session).extract({session.last_index, command.client});
    session.last_seq = command.seq;
    session.last_index = log_index;
    result_events_ -= session.events.size();
    session.events.clear();
    book_.apply(command.command, session.events);
    result_events_ += session.events.size();
    if (session.events.capacity() > kSpareEvents + 2 * session.events.size()) {
      session.events.shrink_to_fit();
    }
    use.value().first = log_index;
    uses(session).insert(std::move(use));
  }
  const bool answers = result == SessionResult::kApplied || result == SessionResult::kDuplicate;
  sink({command.client, command.seq, result,
        answers ? std::span<const Event>(session.events) : std::span<const Event>()});
  drop_results();
}

std::uint64_t Replica::hash() const {
  Hasher hasher;
  hasher.add(book_hash(book_));
  hasher.add(sessions_.size());
  sessions_.for_each([&](std::uint64_t id, const Session& session) {
    hasher.add(id);
    hasher.add(session.last_seq);
    hasher.add(session.last_index);
    hasher.add(session.events.size());
    for (const Event& event : session.events) {
      for (const std::uint64_t w : to_words(event)) {
        hasher.add(w);
      }
    }
  });
  return hasher.digest();
}

std::vector<std::byte> Replica::snapshot() const {
  const std::vector<std::byte> book = engine::snapshot(book_);
  wire::Writer out(kReplicaVersion, kCountersSize + sessions_.size() * kSessionSize +
                                        result_events_ * kEventSize + book.size());
  out.u64(applied_index_);
  out.u64(sequenced_);
  out.u64(sessions_.size());
  sessions_.for_each([&](std::uint64_t id, const Session& session) {
    out.words(std::array<std::uint64_t, 4>{id, session.last_seq, session.last_index,
                                           session.events.size()});
    for (const Event& event : session.events) {
      out.words(to_words(event));
    }
  });
  out.bytes(book);
  return std::move(out).seal();
}

std::optional<Replica> Replica::restore(std::span<const std::byte> bytes, ReplicaConfig config) {
  wire::Reader in(bytes, kReplicaVersion);
  const std::uint64_t applied_index = in.u64();
  const std::uint64_t sequenced = in.u64();
  const std::uint64_t session_count = in.u64();
  SessionTable sessions;
  std::uint64_t last_id = 0;
  std::uint64_t result_events = 0;
  if (session_count > config.max_sessions) {
    return std::nullopt;
  }
  for (std::uint64_t i = 0; i < session_count && in.ok(); ++i) {
    const std::uint64_t id = in.u64();
    const std::uint64_t last_seq = in.u64();
    const std::uint64_t last_index = in.u64();
    Session session{.last_seq = last_seq, .last_index = last_index, .events = {}};
    const std::uint64_t event_count = in.u64();
    const std::uint64_t registered_at = id >> kPositionBits;
    if (event_count > in.remaining() / kEventSize || id <= last_id || registered_at == 0 ||
        registered_at > last_index || last_index > applied_index ||
        applied_index - last_index > config.session_ttl_entries) {
      return std::nullopt;
    }
    result_events += event_count;
    session.events.reserve(event_count);
    for (std::uint64_t e = 0; e < event_count; ++e) {
      EventWords words{};
      for (std::uint64_t& w : words) {
        w = in.u64();
      }
      const std::optional<Event> event = from_words(words);
      if (!event) {
        return std::nullopt;
      }
      session.events.push_back(*event);
    }
    sessions.append(id, std::move(session));
    last_id = id;
  }
  if (!in.ok() || applied_index >= kMaxLogIndex || result_events > config.max_result_events) {
    return std::nullopt;
  }
  std::optional<OrderBook> book = engine::restore(in.take_rest(), config.book);
  if (!book) {
    return std::nullopt;
  }
  Replica replica(config, std::move(*book));
  replica.sessions_ = std::move(sessions);
  replica.sessions_.for_each([&](std::uint64_t id, const Session& session) {
    replica.uses(session).emplace(session.last_index, id);
  });
  replica.result_events_ = result_events;
  replica.applied_index_ = applied_index;
  replica.sequenced_ = sequenced;
  return replica;
}


[[gnu::used]] constexpr int kTrial3 = 3;

}  // namespace rme::engine
