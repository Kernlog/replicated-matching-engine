#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "core/rng.hpp"
#include "io/disk_storage.hpp"
#include "tests/io/crash_points.hpp"
#include "tests/io/temp_dir.hpp"

namespace rme::io {
namespace {

using consensus::Entry;
using consensus::EntryType;
using consensus::HardState;
using consensus::Index;
using consensus::NodeId;
using consensus::Snapshot;
using consensus::Term;

struct Stats {
  std::uint64_t opens = 0;
  std::uint64_t kills = 0;
  std::uint64_t power_losses = 0;
  std::uint64_t crashed_opens = 0;
  std::uint64_t compactions = 0;
  std::uint64_t installs = 0;
  std::uint64_t failed_syncs = 0;
};

std::uint64_t base_of(const Durable& state) {
  return state.snapshot ? state.snapshot->index.value() : 0;
}

std::uint64_t last_of(const Durable& state) {
  return base_of(state) + state.log.size();
}

bool same(const Durable& a, const Durable& b) {
  return a.state == b.state && a.snapshot == b.snapshot && a.log == b.log;
}

std::string describe(const Durable& state) {
  std::string text = "term " + std::to_string(state.state.term.value()) + " snapshot " +
                     std::to_string(base_of(state)) + " log to " + std::to_string(last_of(state));
  std::uint64_t term = 0;
  for (const Entry& entry : state.log) {
    if (entry.term.value() != term) {
      term = entry.term.value();
      text += " " + std::to_string(term) + "@" + std::to_string(entry.index.value());
    }
  }
  return text;
}

// One data directory through many lives. Each life opens it, does what Raft may ask of storage and
// ends in a kill or a power loss at any point, also inside the open. What an open returned or a
// sync finished must be there in every later life.
class Lives {
 public:
  Lives(std::uint64_t seed, Stats* stats) : rng_(seed), stats_(stats) {}

  // Returns what went wrong, or nothing.
  std::string live() {
    const WalOptions options{.segment_bytes = std::uint64_t{1024} << rng_.below(3)};
    const MemoryDir root;
    disk_.write_to(root.path());
    std::unique_ptr<DiskStorage> storage;
    std::string refusal;
    std::optional<FailSync> bad_disk;
    if (rng_.below(16) == 0) {
      bad_disk.emplace(1 + static_cast<int>(rng_.below(4)));
    }
    std::vector<Disk> points = crash_points(root.path(), disk_, [&] {
      try {
        storage = std::make_unique<DiskStorage>(root.path() / "data", options);
      } catch (const std::exception& error) {
        refusal = error.what();
      }
    });
    ++stats_->opens;
    if (bad_disk && FailSync::failed()) {
      ++stats_->failed_syncs;
      crash({points.back()});
      return storage ? "ignored a failed sync" : "";
    }
    bad_disk.reset();
    if (!storage) {
      return "refused: " + refusal;
    }
    Durable now = storage->take_recovered();
    if (std::ranges::none_of(allowed_, [&](const Durable& state) { return same(state, now); })) {
      return "found " + describe(now) + ", expected from " + describe(allowed_.front()) + " to " +
             describe(allowed_.back());
    }
    if (rng_.below(5) == 0) {
      ++stats_->crashed_opens;
      crash(points);
      return {};
    }
    for (std::uint64_t left = 1 + rng_.below(6); left != 0; --left) {
      disk_ = points.back();
      allowed_ = {now};
      if (rng_.below(16) == 0) {
        bad_disk.emplace(1 + static_cast<int>(rng_.below(3)));
      }
      bool threw = false;
      points = crash_points(root.path(), disk_, [&] {
        work(*storage, now);
        try {
          storage->sync();
        } catch (const std::system_error&) {
          threw = true;
        }
      });
      if (bad_disk && FailSync::failed()) {
        ++stats_->failed_syncs;
        crash({points.back()});
        return threw ? "" : "ignored a failed sync";
      }
      bad_disk.reset();
      if (rng_.below(3) == 0) {
        crash(points);
        return {};
      }
    }
    allowed_ = {now};
    crash({points.back()});
    return {};
  }

 private:
  void crash(const std::vector<Disk>& points) {
    disk_ = points[rng_.below(points.size())];
    if (rng_.below(2) == 0) {
      ++stats_->power_losses;
      disk_ = disk_.power_loss(rng_);
    } else {
      ++stats_->kills;
    }
  }

  // One sync's worth of work. Storage writes the hard state, then the snapshot, then the entries in
  // order, so a crash may leave the state after any of those steps.
  void work(DiskStorage& storage, Durable& now) {
    // Entries carry the node's own term, which a crash may have set back behind term_.
    const bool no_term = now.state.term == Term(0);
    const std::uint64_t elections = no_term || rng_.below(4) == 0 ? 1 + rng_.below(2) : 0;
    const std::uint64_t first = elections != 0 ? term_ + 1 : now.state.term.value();
    term_ += elections;
    if (elections != 0) {
      now.state = HardState{.term = Term(term_), .vote = NodeId(1)};
      storage.save(now.state);
      allowed_.push_back(now);
    }
    const std::uint64_t kind = rng_.below(8);
    if (kind < 2 && !now.log.empty()) {
      compact(storage, now);
    } else if (kind < 4 && elections != 0) {
      install(storage, now);
    }
    if (kind > 3 || rng_.below(2) == 0) {
      for (std::uint64_t term = first; term <= now.state.term.value(); ++term) {
        append(storage, now, term, elections != 0);
      }
    }
  }

  void compact(DiskStorage& storage, Durable& now) {
    const std::uint64_t count = 1 + rng_.below(now.log.size());
    const Entry last = now.log[count - 1];
    save(storage, now, last.index, last.term);
    now.log.erase(now.log.begin(), now.log.begin() + static_cast<std::ptrdiff_t>(count));
    allowed_.push_back(now);
    ++stats_->compactions;
  }

  void install(DiskStorage& storage, Durable& now) {
    const std::uint64_t base = base_of(now);
    save(storage, now, Index(base + 1 + rng_.below(last_of(now) - base + 8)), Term(term_));
    now.log.clear();
    allowed_.push_back(now);
    ++stats_->installs;
  }

  void save(DiskStorage& storage, Durable& now, Index index, Term term) {
    now.snapshot = Snapshot{.index = index,
                            .term = term,
                            .data = std::vector<std::byte>(
                                rng_.below(1500), static_cast<std::byte>(rng_.below(255) + 1))};
    storage.save_snapshot(*now.snapshot);
  }

  void append(DiskStorage& storage, Durable& now, std::uint64_t term, bool may_replace) {
    if (may_replace && !now.log.empty() && rng_.below(2) == 0) {
      now.log.resize(rng_.below(now.log.size()));
    }
    std::vector<Entry> entries;
    for (std::uint64_t left = 1 + rng_.below(20); left != 0; --left) {
      const std::uint64_t size = rng_.below(6) == 0 ? 480 : rng_.below(80);
      entries.push_back(Entry{.term = Term(term),
                              .index = Index(last_of(now) + 1),
                              .type = EntryType::kCommand,
                              .data = std::vector<std::byte>(size, std::byte{0x5a})});
      now.log.push_back(entries.back());
      allowed_.push_back(now);
    }
    storage.append(entries);
  }

  Rng rng_;
  Stats* stats_;
  Disk disk_ = Disk::empty();
  std::vector<Durable> allowed_{Durable{}};
  std::uint64_t term_ = 0;
};

std::uint64_t env_or(const char* name, std::uint64_t fallback) {
  const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  return value == nullptr ? fallback : std::stoull(value);
}

// RME_SEED=n replays from seed n; RME_CRASH_SEEDS=n runs that many.
TEST(CrashFuzz, NothingActedOnIsEverLost) {
  const SkipSyncs skip;
  const std::uint64_t first = env_or("RME_SEED", 1);
  const std::uint64_t seeds = env_or("RME_CRASH_SEEDS", 40);
  Stats stats;
  std::uint64_t failed = 0;
  for (std::uint64_t seed = first; seed < first + seeds; ++seed) {
    Lives lives(seed, &stats);
    for (int life = 0; life < 25; ++life) {
      if (const std::string wrong = lives.live(); !wrong.empty()) {
        ADD_FAILURE() << "RME_SEED=" << seed << " life " << life << ": " << wrong;
        ++failed;
        break;
      }
    }
    if (failed == 5) {
      break;
    }
  }
  std::cout << "opens=" << stats.opens << " kills=" << stats.kills
            << " power_losses=" << stats.power_losses << " crashed_opens=" << stats.crashed_opens
            << " failed_syncs=" << stats.failed_syncs << " compactions=" << stats.compactions
            << " installs=" << stats.installs << '\n';
}

}  // namespace
}  // namespace rme::io
