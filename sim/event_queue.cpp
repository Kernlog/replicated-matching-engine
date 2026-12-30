#include "sim/event_queue.hpp"

#include <algorithm>
#include <functional>
#include <optional>
#include <utility>

#include "core/assert.hpp"

namespace rme::sim {

void EventQueue::schedule(Time at, Event event) {
  RME_ASSERT(at >= now_);
  std::size_t slot = slots_.size();
  if (free_.empty()) {
    slots_.push_back(std::move(event));
  } else {
    slot = free_.back();
    free_.pop_back();
    slots_[slot] = std::move(event);
  }
  due_.push_back({at, next_seq_++, slot});
  std::ranges::push_heap(due_, std::greater{});
}

std::optional<Event> EventQueue::pop_until(Time end) {
  if (due_.empty() || due_.front().at > end) {
    now_ = std::max(now_, end);
    return std::nullopt;
  }
  std::ranges::pop_heap(due_, std::greater{});
  const Due next = due_.back();
  due_.pop_back();
  free_.push_back(next.slot);
  now_ = next.at;
  return std::move(slots_[next.slot]);
}

}  // namespace rme::sim
