#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "engine/order_book.hpp"

namespace rme::engine {

[[nodiscard]] std::vector<std::byte> snapshot(const OrderBook& book);

// The largest snapshot() of a book with this config.
[[nodiscard]] std::uint64_t max_snapshot_bytes(const BookConfig& config);

[[nodiscard]] std::optional<OrderBook> restore(std::span<const std::byte> bytes,
                                               BookConfig config = {});

}  // namespace rme::engine
