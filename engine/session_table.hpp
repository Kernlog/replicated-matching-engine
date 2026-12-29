#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

#include "core/assert.hpp"
#include "engine/event.hpp"

namespace rme::engine {

struct Session {
  std::uint64_t last_seq = 0;
  std::uint64_t last_index = 0;
  std::vector<Event> events;

  friend bool operator==(const Session&, const Session&) = default;
};

// Sessions by id, side by side, so that a snapshot reads them at the speed of memory: the core does
// nothing else meanwhile. Ids only grow, so a new session goes to the end. A forgotten one leaves
// its row empty until it is at the front or most rows are.
class SessionTable {
 public:
  [[nodiscard]] std::size_t size() const noexcept { return rows_.size() - empty_; }

  // The id has to be higher than any before it, and last_index is never 0.
  void append(std::uint64_t id, Session session) {
    RME_ASSERT(rows_.empty() || id > rows_.back().id);
    rows_.push_back({id, std::move(session)});
  }

  [[nodiscard]] Session* find(std::uint64_t id) noexcept {
    const auto row = std::ranges::lower_bound(rows_, id, {}, &Row::id);
    return row != rows_.end() && row->id == id && row->used() ? &row->session : nullptr;
  }

  // The session must be there. Pointers to others stay valid only if nothing is forgotten.
  void forget(std::uint64_t id) {
    *find(id) = Session{};
    ++empty_;
    while (!rows_.empty() && !rows_.front().used()) {
      rows_.pop_front();
      --empty_;
    }
    if (empty_ > size()) {
      std::erase_if(rows_, [](const Row& row) { return !row.used(); });
      empty_ = 0;
    }
  }

  template <typename F>
  void for_each(F fn) const {
    for (const Row& row : rows_) {
      if (row.used()) {
        fn(row.id, row.session);
      }
    }
  }

 private:
  struct Row {
    std::uint64_t id = 0;
    Session session;

    [[nodiscard]] bool used() const noexcept { return session.last_index != 0; }
  };

  std::deque<Row> rows_;
  std::size_t empty_ = 0;
};

}  // namespace rme::engine
