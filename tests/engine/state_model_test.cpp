#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "codec/client_record.hpp"
#include "core/hash.hpp"
#include "core/rng.hpp"
#include "engine/book_hash.hpp"
#include "engine/event_words.hpp"
#include "engine/replica.hpp"

namespace rme::engine {
namespace {

using Bytes = std::vector<std::byte>;
using Sessions = std::map<std::uint64_t, Session>;

// What a replica has to do, written down without any of its bookkeeping: whatever is the oldest or
// too much is looked for among all sessions each time. Only the order book is shared.
class Model {
 public:
  explicit Model(const ReplicaConfig& config) : config_(config), book_(config.book) {}

  std::vector<Outcome> apply(std::uint64_t index, const Bytes& entry) {
    std::erase_if(sessions_, [&](const auto& item) {
      return index - item.second.last_index > config_.session_ttl_entries;
    });
    std::vector<Outcome> out;
    const std::optional<std::vector<ClientCommand>> commands = decode(entry);
    if (!commands) {
      return out;
    }
    for (std::uint64_t position = 0; position < commands->size(); ++position) {
      out.push_back(execute(index, position, commands->at(position)));
      while (events() > config_.max_result_events) {
        oldest([](const Session& session) {
          return !session.events.empty();
        })->second.events.clear();
      }
    }
    return out;
  }

  [[nodiscard]] std::uint64_t hash() const {
    Hasher hasher;
    hasher.add(book_hash(book_));
    hasher.add(sessions_.size());
    for (const auto& [id, session] : sessions_) {
      hasher.add(id);
      hasher.add(session.last_seq);
      hasher.add(session.last_index);
      hasher.add(session.events.size());
      for (const Event& event : session.events) {
        for (const std::uint64_t word : to_words(event)) {
          hasher.add(word);
        }
      }
    }
    return hasher.digest();
  }

 private:
  static std::optional<std::vector<ClientCommand>> decode(const Bytes& entry) {
    if (entry.size() % codec::kClientRecordSize != 0) {
      return std::nullopt;
    }
    std::vector<ClientCommand> out;
    for (std::size_t at = 0; at < entry.size(); at += codec::kClientRecordSize) {
      const std::optional<ClientCommand> command =
          codec::decode_client(std::span(entry).subspan(at, codec::kClientRecordSize));
      if (!command) {
        return std::nullopt;
      }
      out.push_back(*command);
    }
    return out;
  }

  Outcome execute(std::uint64_t index, std::uint64_t position, const ClientCommand& command) {
    if (command.client == kRegisterClient) {
      const std::uint64_t id = (index << 20U) | position;
      sessions_[id].last_index = index;
      if (sessions_.size() > config_.max_sessions) {
        sessions_.erase(oldest([](const Session&) { return true; }));
      }
      return {.client = id, .seq = command.seq, .result = SessionResult::kRegistered, .events = {}};
    }
    Outcome outcome{.client = command.client,
                    .seq = command.seq,
                    .result = SessionResult::kUnknownSession,
                    .events = {}};
    const auto found = sessions_.find(command.client);
    if (found == sessions_.end()) {
      return outcome;
    }
    Session& session = found->second;
    if (command.seq < session.last_seq) {
      outcome.result = SessionResult::kStale;
      return outcome;
    }
    if (command.seq > session.last_seq + 1) {
      outcome.result = SessionResult::kOutOfOrder;
      return outcome;
    }
    outcome.result = SessionResult::kDuplicate;
    if (command.seq == session.last_seq + 1) {
      outcome.result = SessionResult::kApplied;
      session = {.last_seq = command.seq, .last_index = index, .events = {}};
      book_.apply(command.command, session.events);
    }
    outcome.events = session.events;
    return outcome;
  }

  [[nodiscard]] std::uint64_t events() const {
    std::uint64_t count = 0;
    for (const auto& item : sessions_) {
      count += item.second.events.size();
    }
    return count;
  }

  template <typename Wanted>
  Sessions::iterator oldest(Wanted wanted) {
    auto best = sessions_.end();
    for (auto item = sessions_.begin(); item != sessions_.end(); ++item) {
      if (wanted(item->second) &&
          (best == sessions_.end() || item->second.last_index < best->second.last_index)) {
        best = item;
      }
    }
    return best;
  }

  ReplicaConfig config_;
  OrderBook book_;
  Sessions sessions_;
};

// Entries of a few clients that register, trade, sweep, and send again what they sent before.
class Stream {
 public:
  explicit Stream(std::uint64_t seed) : rng_(seed), registers_(2 + rng_.below(12)) {}

  Bytes entry() {
    if (rng_.chance(1, 40)) {
      return Bytes(7);
    }
    Bytes out;
    const std::uint64_t count = rng_.chance(1, 6) ? 10 + rng_.below(30) : rng_.below(9);
    for (std::uint64_t i = 0; i < count; ++i) {
      const codec::ClientRecordBytes record = next();
      out.insert(out.end(), record.begin(), record.end());
    }
    return out;
  }

  void learn(const std::vector<Outcome>& outcomes) {
    for (const Outcome& outcome : outcomes) {
      if (outcome.result == SessionResult::kRegistered) {
        clients_.push_back({.id = outcome.client, .next_seq = 1});
      }
    }
    if (clients_.size() > 20) {
      clients_.erase(clients_.begin(), clients_.end() - 20);
    }
  }

 private:
  struct Client {
    std::uint64_t id = 0;
    std::uint64_t next_seq = 1;
  };

  codec::ClientRecordBytes next() {
    if (clients_.empty() || rng_.chance(1, registers_)) {
      return codec::encode_register();
    }
    Client& client = clients_[rng_.below(clients_.size())];
    const std::uint64_t roll = rng_.below(100);
    std::uint64_t seq = client.next_seq;
    if (roll < 12) {
      seq -= 1;
    } else if (roll < 17) {
      seq = rng_.below(seq + 3);
    } else {
      ++client.next_seq;
    }
    return codec::encode(ClientCommand{.client = client.id, .seq = seq, .command = body()});
  }

  Command body() {
    const Side side = rng_.chance(1, 2) ? Side::kBuy : Side::kSell;
    const std::uint64_t roll = rng_.below(10);
    if (roll < 2) {
      return MarketOrder{OrderId(++order_), side, Qty(rng_.between(1, 40))};
    }
    if (roll == 2) {
      return Cancel{OrderId(1 + rng_.below(order_ + 1))};
    }
    return LimitOrder{OrderId(++order_), side, Price(rng_.between(4, 7)), Qty(rng_.between(1, 2))};
  }

  Rng rng_;
  std::uint64_t registers_;
  std::uint64_t order_ = 0;
  std::vector<Client> clients_;
};

ReplicaConfig small_limits(Rng& rng) {
  ReplicaConfig config;
  config.book.max_orders = 64;
  config.book.price_levels = 64;
  config.max_sessions = 1 + rng.below(9);
  config.max_result_events = rng.below(40);
  if (rng.chance(1, 3)) {
    config.session_ttl_entries = 1 + rng.below(12);
  }
  return config;
}

// A node may restart after any entry, and has to end up where one that never did is.
TEST(StateModelTest, ReplicasRestoredAtAnyEntryDoWhatTheModelDoes) {
  constexpr std::size_t kCopies = 6;
  for (std::uint64_t seed = 1; seed <= 300; ++seed) {
    Rng rng(seed);
    const ReplicaConfig config = small_limits(rng);
    Stream stream(seed);
    Model model(config);
    std::vector<Replica> replicas;
    replicas.emplace_back(config);
    for (std::uint64_t index = 1; index <= 50; ++index) {
      const Bytes entry = stream.entry();
      const std::vector<Outcome> expected = model.apply(index, entry);
      const std::uint64_t hash = model.hash();
      for (std::size_t i = 0; i < replicas.size(); ++i) {
        std::vector<Outcome> outcomes;
        replicas[i].apply(index, entry, outcomes);
        ASSERT_EQ(outcomes, expected) << "seed " << seed << " entry " << index << " copy " << i;
        ASSERT_EQ(replicas[i].hash(), hash)
            << "seed " << seed << " entry " << index << " copy " << i;
      }
      stream.learn(expected);
      const Bytes image = replicas.front().snapshot();
      ASSERT_LE(image.size(), max_snapshot_bytes(config));
      std::optional<Replica> restored = Replica::restore(image, config);
      ASSERT_TRUE(restored.has_value()) << "seed " << seed << " entry " << index;
      if (replicas.size() > kCopies) {
        replicas.erase(replicas.begin() + static_cast<std::ptrdiff_t>(1 + rng.below(kCopies)));
      }
      replicas.push_back(std::move(restored).value_or(Replica(config)));
    }
  }
}

}  // namespace
}  // namespace rme::engine
