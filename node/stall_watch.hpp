#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace rme::node {

// Tells when a disk stops finishing writes that wait for it. The cluster goes on without it, so
// nobody would notice that it has one node less to lose.
class StallWatch {
 public:
  using Time = std::chrono::steady_clock::time_point;
  enum class News : std::uint8_t { kNone, kStalled, kBack };

  // Call every tick, with the last write finished and whether others wait.
  News check(Time now, std::uint64_t synced, bool waiting) {
    if (synced != synced_ || !waiting) {
      synced_ = synced;
      progress_ = now;
      return std::exchange(told_, false) ? News::kBack : News::kNone;
    }
    if (now - progress_ < kStalled || now < next_) {
      return News::kNone;
    }
    next_ = now + kEvery;
    told_ = true;
    return News::kStalled;
  }

 private:
  static constexpr auto kStalled = std::chrono::seconds(1);
  static constexpr auto kEvery = std::chrono::seconds(5);

  std::optional<std::uint64_t> synced_;
  Time progress_;
  Time next_;
  bool told_ = false;
};

}  // namespace rme::node
