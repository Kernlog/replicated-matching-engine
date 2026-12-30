#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "consensus/types.hpp"
#include "core/strong.hpp"

namespace rme::sim {

struct TimeTag {
  static constexpr bool kAdditive = true;
};

using Time = Strong<std::uint64_t, TimeTag>;

struct Tick {
  consensus::NodeId node;

  friend bool operator==(const Tick&, const Tick&) = default;
};

struct Delivery {
  consensus::Message message;

  friend bool operator==(const Delivery&, const Delivery&) = default;
};

// The sync that run of the node started is done.
struct Synced {
  consensus::NodeId node;
  std::uint64_t run = 0;

  friend bool operator==(const Synced&, const Synced&) = default;
};

using Event = std::variant<Tick, Delivery, Synced>;

class EventQueue {
 public:
  // Events due at the same time pop in the order they were scheduled.
  void schedule(Time at, Event event);
  void after(Time delay, Event event) { schedule(now_ + delay, std::move(event)); }

  // Pops the earliest event due at or before end and moves now() to it; otherwise moves now() to
  // end and returns nullopt.
  std::optional<Event> pop_until(Time end);

  [[nodiscard]] Time now() const noexcept { return now_; }
  [[nodiscard]] bool empty() const noexcept { return due_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return due_.size(); }

 private:
  struct Due {
    Time at;
    std::uint64_t seq = 0;
    std::size_t slot = 0;

    friend auto operator<=>(const Due&, const Due&) = default;
  };

  // A heap with the earliest first. Events are large, so they stay in their slots.
  std::vector<Due> due_;
  std::vector<Event> slots_;
  std::vector<std::size_t> free_;
  Time now_;
  std::uint64_t next_seq_ = 0;
};

}  // namespace rme::sim
