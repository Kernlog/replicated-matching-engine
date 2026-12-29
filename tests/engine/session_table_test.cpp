#include "engine/session_table.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

#include "core/rng.hpp"

namespace rme::engine {
namespace {

std::vector<std::pair<std::uint64_t, std::uint64_t>> contents(const SessionTable& table) {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
  table.for_each(
      [&](std::uint64_t id, const Session& session) { out.emplace_back(id, session.last_seq); });
  return out;
}

// Grows, stays level and shrinks, forgetting from the front, the end and in between.
TEST(SessionTableTest, HoldsWhatAMapHolds) {
  Rng rng(5);
  SessionTable table;
  std::map<std::uint64_t, std::uint64_t> model;
  std::uint64_t id = 0;
  for (const std::uint64_t opens_of_ten : {8U, 5U, 1U, 7U, 0U}) {
    for (int step = 0; step < 4000; ++step) {
      if (rng.chance(opens_of_ten, 10)) {
        id += 1 + rng.below(3);
        table.append(id, Session{.last_seq = id * 7, .last_index = 1, .events = {}});
        model.emplace(id, id * 7);
      } else if (!model.empty()) {
        const auto victim =
            rng.chance(1, 2)
                ? model.begin()
                : std::next(model.begin(), static_cast<std::ptrdiff_t>(rng.below(model.size())));
        table.forget(victim->first);
        model.erase(victim);
      }
      const std::uint64_t probe = rng.below(id + 2);
      const Session* const found = table.find(probe);
      const auto expected = model.find(probe);
      ASSERT_EQ(found != nullptr, expected != model.end()) << probe;
      if (found != nullptr) {
        EXPECT_EQ(found->last_seq, expected->second);
      }
      ASSERT_EQ(table.size(), model.size());
    }
    EXPECT_EQ(contents(table),
              (std::vector<std::pair<std::uint64_t, std::uint64_t>>(model.begin(), model.end())));
  }
  EXPECT_EQ(table.size(), 0U);
}

}  // namespace
}  // namespace rme::engine
