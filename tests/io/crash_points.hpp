#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/rng.hpp"

namespace rme::io {

// Every file under a directory by relative path, as a crash would leave it.
using Image = std::map<std::string, std::vector<std::byte>>;

[[nodiscard]] Image read_image(const std::filesystem::path& dir);
void write_image(const std::filesystem::path& dir, const Image& image);

struct CrashPoint {
  // What a killed process leaves: every write issued so far.
  Image killed;
  // What each file held when it was last synced. A power loss may leave any later sector out.
  Image synced;
};

// Runs the action and returns the directory's state before and after each write, preallocation,
// sync and removal the action issues, by interposing those libc calls in the test binary.
[[nodiscard]] std::vector<CrashPoint> crash_points(const std::filesystem::path& dir,
                                                   const std::function<void()>& action);

// The point's image with a random subset of its unsynced WAL sectors never having reached disk.
[[nodiscard]] Image lose_power(const CrashPoint& point, Rng& rng);

// Until it goes out of scope this thread's syncs do not reach the disk: these tests decide
// themselves what a crash keeps, and thousands of real syncs would take minutes on a slow disk.
class SkipSyncs {
 public:
  SkipSyncs();
  SkipSyncs(const SkipSyncs&) = delete;
  SkipSyncs& operator=(const SkipSyncs&) = delete;
  SkipSyncs(SkipSyncs&&) = delete;
  SkipSyncs& operator=(SkipSyncs&&) = delete;
  ~SkipSyncs();
};

}  // namespace rme::io
