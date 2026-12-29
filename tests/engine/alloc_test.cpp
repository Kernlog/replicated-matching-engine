#include <gtest/gtest.h>
#include <malloc.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#include "codec/client_record.hpp"
#include "engine/order_book.hpp"
#include "engine/replica.hpp"
#include "testing/command_stream.hpp"

namespace {

std::atomic<std::size_t> allocations{0};
std::atomic<std::size_t> live_bytes{0};

}  // namespace

void* operator new(std::size_t size) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  if (void* memory = std::malloc(size)) {
    live_bytes.fetch_add(::malloc_usable_size(memory), std::memory_order_relaxed);
    return memory;
  }
  throw std::bad_alloc();
}

void operator delete(void* memory) noexcept {
  live_bytes.fetch_sub(::malloc_usable_size(memory), std::memory_order_relaxed);
  std::free(memory);
}

void operator delete(void* memory, [[maybe_unused]] std::size_t size) noexcept {
  operator delete(memory);
}

namespace rme::engine {
namespace {

TEST(AllocationTest, SteadyStateApplyDoesNotAllocate) {
  testing::CommandStream stream(11);
  std::vector<Command> commands;
  commands.reserve(200'000);
  for (int i = 0; i < 200'000; ++i) {
    commands.push_back(stream.next());
  }
  OrderBook book;
  std::vector<Event> events;
  events.reserve(4096);

  const std::size_t before = allocations.load();
  for (const Command& command : commands) {
    events.clear();
    book.apply(command, events);
  }
  EXPECT_EQ(allocations.load() - before, 0U);
  EXPECT_GT(book.size(), 0U);
}

// Any session could otherwise hold the room of the largest result it ever had.
TEST(AllocationTest, ASessionGivesBackTheRoomOfAnEarlierResult) {
  constexpr std::uint64_t kOrders = 20'000;
  Replica replica;
  std::uint64_t index = 0;
  std::uint64_t opened = 0;
  const auto apply = [&](const codec::ClientRecordBytes& record) {
    replica.apply(++index, record, [&](const LentOutcome& outcome) { opened = outcome.client; });
  };
  apply(codec::encode_register());
  const std::uint64_t maker = opened;
  apply(codec::encode_register());
  const std::uint64_t taker = opened;
  for (std::uint64_t seq = 1; seq <= kOrders; ++seq) {
    apply(codec::encode(
        ClientCommand{.client = maker,
                      .seq = seq,
                      .command = LimitOrder{OrderId(seq), Side::kSell, Price(100), Qty(1)}}));
  }
  apply(codec::encode(
      ClientCommand{.client = taker,
                    .seq = 1,
                    .command = MarketOrder{OrderId(kOrders + 1), Side::kBuy, Qty(kOrders)}}));
  const std::size_t before = live_bytes.load();
  apply(codec::encode(
      ClientCommand{.client = taker, .seq = 2, .command = Cancel{OrderId(kOrders + 1)}}));
  EXPECT_LT(live_bytes.load() + kOrders * sizeof(Event) / 2, before);
}

}  // namespace
}  // namespace rme::engine
