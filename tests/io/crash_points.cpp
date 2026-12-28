#include "tests/io/crash_points.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <utility>

#include "io/fs.hpp"

namespace rme::io {

namespace {

constexpr std::size_t kSector = 512;

struct Recorder {
  std::filesystem::path dir;
  Image synced;
  std::vector<CrashPoint> points;
};

thread_local Recorder* recorder = nullptr;  // NOLINT(*-avoid-non-const-global-variables)
thread_local bool skip_syncs = false;       // NOLINT(*-avoid-non-const-global-variables)

void record() {
  if (recorder == nullptr) {
    return;
  }
  Recorder* const active = std::exchange(recorder, nullptr);
  Image now = read_image(active->dir);
  if (active->points.empty() || active->points.back().killed != now ||
      active->points.back().synced != active->synced) {
    active->points.push_back({.killed = std::move(now), .synced = active->synced});
  }
  recorder = active;
}

void synced(int fd) {
  if (recorder == nullptr) {
    return;
  }
  Recorder* const active = std::exchange(recorder, nullptr);
  const std::filesystem::path path =
      std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd));
  if (std::filesystem::is_regular_file(path)) {
    active->synced[path.lexically_relative(active->dir).string()] = read_file(path);
  }
  recorder = active;
}

template <typename F>
F* libc(const char* name) {
  return reinterpret_cast<F*>(::dlsym(RTLD_NEXT, name));  // NOLINT(*-reinterpret-cast)
}

}  // namespace

Image read_image(const std::filesystem::path& dir) {
  Image image;
  for (const auto& item : std::filesystem::recursive_directory_iterator(dir)) {
    if (item.is_regular_file()) {
      image[item.path().lexically_relative(dir).string()] = read_file(item.path());
    }
  }
  return image;
}

void write_image(const std::filesystem::path& dir, const Image& image) {
  for (const auto& [name, bytes] : image) {
    const std::filesystem::path path = dir / name;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()),  // NOLINT(*-reinterpret-cast)
              static_cast<std::streamsize>(bytes.size()));
  }
}

std::vector<CrashPoint> crash_points(const std::filesystem::path& dir,
                                     const std::function<void()>& action) {
  Recorder active{.dir = std::filesystem::canonical(dir), .synced = read_image(dir), .points = {}};
  recorder = &active;
  record();
  action();
  record();
  recorder = nullptr;
  return std::move(active.points);
}

Image lose_power(const CrashPoint& point, Rng& rng) {
  Image image = point.killed;
  // Losing half the sectors rarely loses just one, so the odds vary too.
  const std::uint64_t one_in = std::uint64_t{2} << rng.below(3);
  for (auto& [name, bytes] : image) {
    if (!name.ends_with(".wal")) {
      continue;
    }
    const auto found = point.synced.find(name);
    std::vector<std::byte> old =
        found == point.synced.end() ? std::vector<std::byte>{} : found->second;
    old.resize(bytes.size());
    for (std::size_t at = 0; at < bytes.size(); at += kSector) {
      const std::size_t size = std::min(kSector, bytes.size() - at);
      if (rng.below(one_in) == 0) {
        std::copy_n(old.begin() + static_cast<std::ptrdiff_t>(at), size,
                    bytes.begin() + static_cast<std::ptrdiff_t>(at));
      }
    }
  }
  return image;
}

SkipSyncs::SkipSyncs() {
  skip_syncs = true;
}

SkipSyncs::~SkipSyncs() {
  skip_syncs = false;
}

}  // namespace rme::io

// Definitions in the executable take the place of libc's for the code under test and libstdc++.
extern "C" {

// NOLINTBEGIN(readability-inconsistent-declaration-parameter-name)

ssize_t pwritev(int fd, const iovec* iov, int count, off_t offset) {
  rme::io::record();
  const ssize_t written = rme::io::libc<decltype(pwritev)>("pwritev")(fd, iov, count, offset);
  rme::io::record();
  return written;
}

int posix_fallocate(int fd, off_t offset, off_t length) {
  rme::io::record();
  const int error = rme::io::libc<decltype(posix_fallocate)>("posix_fallocate")(fd, offset, length);
  rme::io::record();
  return error;
}

int fsync(int fd) {
  rme::io::record();
  const int result = rme::io::skip_syncs ? 0 : rme::io::libc<decltype(fsync)>("fsync")(fd);
  rme::io::synced(fd);
  rme::io::record();
  return result;
}

int fdatasync(int fd) {
  rme::io::record();
  const int result = rme::io::skip_syncs ? 0 : rme::io::libc<decltype(fdatasync)>("fdatasync")(fd);
  rme::io::synced(fd);
  rme::io::record();
  return result;
}

int remove(const char* path) noexcept {
  rme::io::record();
  const int result = rme::io::libc<int(const char*)>("remove")(path);
  rme::io::record();
  return result;
}

// NOLINTEND(readability-inconsistent-declaration-parameter-name)

}  // extern "C"
