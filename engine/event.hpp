#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

#include "core/types.hpp"

namespace rme::engine {

struct Accepted {
  OrderId id;

  friend bool operator==(const Accepted&, const Accepted&) = default;
};

struct Fill {
  OrderId taker;
  OrderId maker;
  Price price;
  Qty qty;

  friend bool operator==(const Fill&, const Fill&) = default;
};

struct Cancelled {
  OrderId id;
  Qty qty;

  friend bool operator==(const Cancelled&, const Cancelled&) = default;
};

enum class RejectReason : std::uint8_t {
  kUnknownOrder,
  kDuplicateId,
  kInvalidQty,
  kInvalidPrice,
  kBookFull,
};

struct Rejected {
  OrderId id;
  RejectReason reason = RejectReason::kUnknownOrder;

  friend bool operator==(const Rejected&, const Rejected&) = default;
};

struct Replaced {
  OrderId id;
  Price price;
  Qty qty;

  friend bool operator==(const Replaced&, const Replaced&) = default;
};

using Event = std::variant<Accepted, Fill, Cancelled, Rejected, Replaced>;

// The result of one command. A session keeps its last result and every resend asks for it again,
// and it can hold a fill for each order of the book, so copies share one immutable list.
class Events {
 public:
  Events() = default;
  Events(std::vector<Event> events)  // NOLINT(google-explicit-constructor)
      : list_(events.empty() ? nullptr
                             : std::make_shared<const std::vector<Event>>(std::move(events))) {}
  Events(std::initializer_list<Event> events) : Events(std::vector(events)) {}

  operator const std::vector<Event>&() const noexcept {  // NOLINT(google-explicit-constructor)
    static const std::vector<Event> none;
    return list_ ? *list_ : none;
  }
  [[nodiscard]] const std::vector<Event>& list() const noexcept { return *this; }
  [[nodiscard]] std::size_t size() const noexcept { return list().size(); }
  [[nodiscard]] bool empty() const noexcept { return list_ == nullptr; }
  [[nodiscard]] const Event* data() const noexcept { return list().data(); }
  [[nodiscard]] auto begin() const noexcept { return list().begin(); }
  [[nodiscard]] auto end() const noexcept { return list().end(); }

  friend bool operator==(const Events& a, const Events& b) { return a.list() == b.list(); }

 private:
  std::shared_ptr<const std::vector<Event>> list_;
};

}  // namespace rme::engine
