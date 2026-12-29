#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/rng.hpp"

namespace rme::io {

// A directory tree as the kernel holds it, with what of it has reached the disk. A kill keeps all
// of it and makes nothing durable; a power loss keeps what was synced and any part of the rest.
class Disk {
 public:
  [[nodiscard]] static Disk empty();
  // Everything under root, all of it durable.
  [[nodiscard]] static Disk of(const std::filesystem::path& root);

  void write_to(const std::filesystem::path& root) const;

  // Any subset of the unsynced sectors, file sizes and directory changes survives.
  [[nodiscard]] Disk power_loss(Rng& rng) const;
  // Nothing unsynced survives.
  [[nodiscard]] Disk worst_power_loss() const;

  [[nodiscard]] std::size_t segments() const;

 private:
  friend class Recorder;

  using Bytes = std::shared_ptr<const std::vector<std::byte>>;
  // Names are links to files, so a rename moves a file without syncing its content.
  struct File {
    Bytes now;
    Bytes synced;
    // Pages the next fsync writes. A failed one leaves them clean though they never reached the
    // disk, so only writing them again does.
    std::set<std::size_t> dirty;
  };
  // A directory's children by name, each a file's id or kDirectory.
  using Names = std::map<std::string, int>;
  static constexpr int kDirectory = -1;

  [[nodiscard]] Disk lose(Rng* rng) const;

  std::map<int, File> files_;
  // By directory: every state of its names since it was last synced, the durable one first.
  std::map<std::string, std::vector<Names>> names_;
};

// Runs the action on root, which must hold what start does, and returns the disk before it and
// after each write, preallocation, sync, rename and removal it issues, by interposing those libc
// calls in the test binary. Writes stop at page boundaries, as a kill can stop them.
[[nodiscard]] std::vector<Disk> crash_points(const std::filesystem::path& root, const Disk& start,
                                             const std::function<void()>& action);

// Fails the nth file sync from here on, in any thread, as a disk that cannot write would.
class FailSync {
 public:
  explicit FailSync(int nth);
  FailSync(const FailSync&) = delete;
  FailSync& operator=(const FailSync&) = delete;
  FailSync(FailSync&&) = delete;
  FailSync& operator=(FailSync&&) = delete;
  ~FailSync();

  [[nodiscard]] static bool failed();
};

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
