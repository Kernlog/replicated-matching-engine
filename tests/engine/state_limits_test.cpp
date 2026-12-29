#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <vector>

#include "codec/client_record.hpp"
#include "engine/book_hash.hpp"
#include "engine/replica.hpp"

namespace rme::engine {
namespace {

using Bytes = std::vector<std::byte>;

constexpr ReplicaConfig limits(std::uint64_t sessions, std::uint64_t events) {
  ReplicaConfig config;
  config.max_sessions = sessions;
  config.max_result_events = events;
  return config;
}

Bytes batch(std::initializer_list<codec::ClientRecordBytes> records) {
  Bytes out;
  out.reserve(records.size() * codec::kClientRecordSize);
  for (const codec::ClientRecordBytes& record : records) {
    out.insert(out.end(), record.begin(), record.end());
  }
  return out;
}

codec::ClientRecordBytes from(std::uint64_t client, std::uint64_t seq, const Command& command) {
  return codec::encode(ClientCommand{.client = client, .seq = seq, .command = command});
}

LimitOrder sell(std::uint64_t id) {
  return {OrderId(id), Side::kSell, Price(100), Qty(1)};
}

// Leaves a result of qty + 1 events if as many orders of one lot rest.
MarketOrder sweep(std::uint64_t id, std::int64_t qty) {
  return {OrderId(id), Side::kBuy, Qty(qty)};
}

std::vector<Outcome> apply(Replica& replica, const Bytes& entry) {
  std::vector<Outcome> out;
  replica.apply(replica.applied_index() + 1, entry, out);
  return out;
}

Outcome apply_one(Replica& replica, const codec::ClientRecordBytes& record) {
  const std::vector<Outcome> out = apply(replica, batch({record}));
  EXPECT_EQ(out.size(), 1U);
  return out.empty() ? Outcome{} : out.front();
}

std::uint64_t registered(Replica& replica) {
  return apply_one(replica, codec::encode_register()).client;
}

TEST(StateLimits, OneMoreSessionForgetsTheLeastRecentlyUsed) {
  Replica replica(limits(3, 100));
  const std::uint64_t first = registered(replica);
  const std::uint64_t second = registered(replica);
  const std::uint64_t third = registered(replica);
  EXPECT_EQ(apply_one(replica, from(first, 1, sell(1))).result, SessionResult::kApplied);
  const std::uint64_t fourth = registered(replica);

  const std::uint64_t book = book_hash(replica.book());
  EXPECT_EQ(apply_one(replica, from(second, 1, sell(2))).result, SessionResult::kUnknownSession);
  EXPECT_EQ(book_hash(replica.book()), book);
  for (const std::uint64_t kept : {third, fourth}) {
    EXPECT_EQ(apply_one(replica, from(kept, 1, sell(kept))).result, SessionResult::kApplied);
  }
  EXPECT_EQ(apply_one(replica, from(first, 2, sell(3))).result, SessionResult::kApplied);
}

TEST(StateLimits, OneEntryCannotOpenMoreSessionsThanAreKept) {
  const ReplicaConfig config = limits(4, 100);
  Replica replica(config);
  Bytes flood;
  for (int i = 0; i < 1000; ++i) {
    const codec::ClientRecordBytes record = codec::encode_register();
    flood.insert(flood.end(), record.begin(), record.end());
  }
  const std::vector<Outcome> opened = apply(replica, flood);
  ASSERT_EQ(opened.size(), 1000U);
  EXPECT_LE(replica.snapshot().size(), max_snapshot_bytes(config));
  EXPECT_EQ(apply_one(replica, from(opened.at(995).client, 1, sell(1))).result,
            SessionResult::kUnknownSession);
  for (std::size_t i = 996; i < 1000; ++i) {
    EXPECT_EQ(apply_one(replica, from(opened.at(i).client, 1, sell(i))).result,
              SessionResult::kApplied);
  }
}

TEST(StateLimits, ADroppedResultLeavesItsCommandAppliedOnce) {
  Replica replica(limits(100, 10));
  const std::uint64_t maker = registered(replica);
  const std::uint64_t early = registered(replica);
  const std::uint64_t late = registered(replica);
  for (std::uint64_t seq = 1; seq <= 14; ++seq) {
    apply_one(replica, from(maker, seq, sell(seq)));
  }
  const codec::ClientRecordBytes first = from(early, 1, sweep(100, 5));
  EXPECT_EQ(apply_one(replica, first).events.size(), 6U);
  EXPECT_EQ(apply_one(replica, first).events.size(), 6U);
  // Its result goes to the client in full, and takes the older two with it.
  const codec::ClientRecordBytes second = from(late, 1, sweep(101, 7));
  EXPECT_EQ(apply_one(replica, second).events.size(), 8U);
  EXPECT_EQ(apply_one(replica, second).events.size(), 8U);

  const std::uint64_t book = book_hash(replica.book());
  const Outcome again = apply_one(replica, first);
  EXPECT_EQ(again.result, SessionResult::kDuplicate);
  EXPECT_TRUE(again.events.empty());
  EXPECT_EQ(book_hash(replica.book()), book);
  EXPECT_EQ(apply_one(replica, from(early, 2, sweep(102, 1))).result, SessionResult::kApplied);
}

TEST(StateLimits, AResultOverTheLimitIsAnsweredOnceAndNotKept) {
  Replica replica(limits(100, 3));
  const std::uint64_t id = registered(replica);
  for (std::uint64_t seq = 1; seq <= 5; ++seq) {
    apply_one(replica, from(id, seq, sell(seq)));
  }
  const codec::ClientRecordBytes record = from(id, 6, sweep(100, 5));
  EXPECT_EQ(apply_one(replica, record).events.size(), 6U);
  const Outcome again = apply_one(replica, record);
  EXPECT_EQ(again.result, SessionResult::kDuplicate);
  EXPECT_TRUE(again.events.empty());
}

// Several sessions of one entry share its index, and the one whose result goes first need not be
// the first of them to have stored one.
TEST(StateLimits, ResultsOfOneEntryAreDroppedAsAfterARestore) {
  const ReplicaConfig config = limits(100, 2);
  Replica replica(config);
  const std::uint64_t low = registered(replica);
  const std::uint64_t middle = registered(replica);
  const std::uint64_t high = registered(replica);
  const auto cancel = [](std::uint64_t client, std::uint64_t seq) {
    return from(client, seq, Cancel{OrderId(1)});
  };
  apply(replica, batch({cancel(middle, 1), cancel(high, 1), cancel(low, 1), cancel(low, 2)}));
  EXPECT_LE(replica.snapshot().size(), max_snapshot_bytes(config));
  std::optional<Replica> restored = Replica::restore(replica.snapshot(), config);
  if (!restored) {
    FAIL() << "valid snapshot rejected";
  }
  const Bytes next = batch({cancel(middle, 2), cancel(low, 3), cancel(high, 2), cancel(low, 3)});
  EXPECT_EQ(apply(*restored, next), apply(replica, next));
  EXPECT_EQ(restored->snapshot(), replica.snapshot());
}

TEST(StateLimits, RestoreRefusesMoreThanTheLimits) {
  Replica replica(limits(10, 10));
  const std::uint64_t id = registered(replica);
  registered(replica);
  registered(replica);
  for (std::uint64_t seq = 1; seq <= 3; ++seq) {
    apply_one(replica, from(id, seq, sell(seq)));
  }
  apply_one(replica, from(id, 4, sweep(100, 3)));
  const Bytes bytes = replica.snapshot();
  EXPECT_TRUE(Replica::restore(bytes, limits(3, 4)).has_value());
  EXPECT_FALSE(Replica::restore(bytes, limits(2, 4)).has_value());
  EXPECT_FALSE(Replica::restore(bytes, limits(3, 3)).has_value());
}

}  // namespace
}  // namespace rme::engine
