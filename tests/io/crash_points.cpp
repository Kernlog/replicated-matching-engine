#include "tests/io/crash_points.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>
#include <utility>

#include "io/fs.hpp"

namespace rme::io {

namespace {

constexpr std::size_t kSector = 512;
constexpr off_t kPage = 4096;

thread_local bool skip_syncs = false;  // NOLINT(*-avoid-non-const-global-variables)

ino_t inode_of(const std::filesystem::path& path) {
  struct stat info {};
  return ::stat(path.c_str(), &info) == 0 ? info.st_ino : 0;
}

std::string join(const std::string& dir, const std::string& name) {
  return dir.empty() ? name : dir + "/" + name;
}

template <typename F>
F* libc(const char* name) {
  return reinterpret_cast<F*>(::dlsym(RTLD_NEXT, name));  // NOLINT(*-reinterpret-cast)
}

}  // namespace

class Recorder {
 public:
  Recorder(std::filesystem::path root, Disk start)
      : root_(std::move(root)), disk_(std::move(start)) {
    for (const auto& [dir, states] : disk_.names_) {
      for (const auto& [name, id] : states.back()) {
        if (id != Disk::kDirectory) {
          ids_[inode_of(root_ / dir / name)] = id;
          next_id_ = std::max(next_id_, id + 1);
        }
      }
    }
    points_.push_back(disk_);
  }

  // Only written files change content in place, so the others are read when they first appear or
  // when reopening one cut it short.
  void look(ino_t written) {
    std::map<std::string, Disk::Names> now{{"", {}}};
    std::map<ino_t, int> live;
    bool changed = false;
    for (const auto& item : std::filesystem::recursive_directory_iterator(root_)) {
      const std::filesystem::path relative = item.path().lexically_relative(root_);
      int id = Disk::kDirectory;
      if (item.is_directory()) {
        now[relative.string()];
      } else {
        const ino_t inode = inode_of(item.path());
        const auto known = ids_.find(inode);
        id = known == ids_.end() ? next_id_++ : known->second;
        live[inode] = id;
        const auto file = disk_.files_.find(id);
        if (file == disk_.files_.end() || inode == written ||
            file->second.now->size() != item.file_size()) {
          read(id, item.path());
          changed = true;
        }
      }
      now[relative.parent_path().string()][relative.filename().string()] = id;
    }
    ids_ = std::move(live);
    for (auto& [dir, names] : now) {
      std::vector<Disk::Names>& states = disk_.names_[dir];
      if (states.empty()) {
        states.emplace_back();
      }
      if (states.back() != names) {
        states.push_back(std::move(names));
        changed = true;
      }
    }
    if (changed) {
      points_.push_back(disk_);
    }
  }

  void synced(int fd) {
    const std::filesystem::path path =
        std::filesystem::read_symlink("/proc/self/fd/" + std::to_string(fd));
    if (std::filesystem::is_directory(path)) {
      const std::filesystem::path relative = path.lexically_relative(root_);
      const auto found = disk_.names_.find(relative == "." ? "" : relative.string());
      if (found != disk_.names_.end()) {
        found->second = {found->second.back()};
      }
    } else if (const auto found = ids_.find(inode_of(path)); found != ids_.end()) {
      Disk::File& file = disk_.files_.at(found->second);
      file.synced = file.now;
    }
    points_.push_back(disk_);
  }

  [[nodiscard]] std::vector<Disk> take() { return std::move(points_); }

 private:
  void read(int id, const std::filesystem::path& path) {
    Disk::File& file = disk_.files_[id];
    file.now = std::make_shared<const std::vector<std::byte>>(read_file(path));
    if (!file.synced) {
      file.synced = std::make_shared<const std::vector<std::byte>>();
    }
  }

  std::filesystem::path root_;
  Disk disk_;
  std::map<ino_t, int> ids_;
  int next_id_ = 0;
  std::vector<Disk> points_;
};

namespace {

thread_local Recorder* recorder = nullptr;  // NOLINT(*-avoid-non-const-global-variables)

// Runs with recording off, since reading the disk issues intercepted calls of its own.
template <typename F>
void recording(F use) {
  if (Recorder* const active = std::exchange(recorder, nullptr)) {
    use(*active);
    recorder = active;
  }
}

void look(int written = -1) {
  recording([written](Recorder& active) {
    struct stat info {};
    active.look(written >= 0 && ::fstat(written, &info) == 0 ? info.st_ino : 0);
  });
}

int sync_with(int fd, const char* name) {
  look();
  const int result = skip_syncs ? 0 : libc<int(int)>(name)(fd);
  recording([fd](Recorder& active) { active.synced(fd); });
  return result;
}

}  // namespace

Disk Disk::empty() {
  Disk disk;
  disk.names_[""].emplace_back();
  return disk;
}

Disk Disk::of(const std::filesystem::path& root) {
  Recorder active(root, empty());
  active.look(0);
  Disk disk = active.take().back();
  for (auto& [id, file] : disk.files_) {
    file.synced = file.now;
  }
  for (auto& [dir, states] : disk.names_) {
    states = {states.back()};
  }
  return disk;
}

void Disk::write_to(const std::filesystem::path& root) const {
  for (const auto& [dir, states] : names_) {
    std::filesystem::create_directories(root / dir);
    for (const auto& [name, id] : states.back()) {
      if (id != kDirectory) {
        const std::vector<std::byte>& bytes = *files_.at(id).now;
        std::ofstream out(root / dir / name, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()),  // NOLINT(*-reinterpret-cast)
                  static_cast<std::streamsize>(bytes.size()));
      }
    }
  }
}

Disk Disk::power_loss(Rng& rng) const {
  return lose(&rng);
}

Disk Disk::worst_power_loss() const {
  return lose(nullptr);
}

std::size_t Disk::segments() const {
  std::size_t count = 0;
  for (const auto& [dir, states] : names_) {
    count += static_cast<std::size_t>(std::ranges::count_if(
        states.back(), [](const auto& entry) { return entry.first.ends_with(".wal"); }));
  }
  return count;
}

Disk Disk::lose(Rng* rng) const {
  const auto pick = [&](std::uint64_t below) { return rng == nullptr ? 0 : rng->below(below); };
  // Losing half the sectors rarely loses just one, so the odds vary too.
  const std::uint64_t one_in = std::uint64_t{2} << pick(3);
  std::map<int, Bytes> left;
  for (const auto& [id, file] : files_) {
    std::vector<std::byte> bytes = *file.now;
    std::vector<std::byte> old = *file.synced;
    if (old.size() != bytes.size() && pick(2) == 0) {
      bytes.resize(old.size());
    }
    old.resize(bytes.size());
    for (std::size_t at = 0; at < bytes.size(); at += kSector) {
      if (pick(one_in) == 0) {
        std::copy_n(old.begin() + static_cast<std::ptrdiff_t>(at),
                    std::min(kSector, bytes.size() - at),
                    bytes.begin() + static_cast<std::ptrdiff_t>(at));
      }
    }
    left[id] = std::make_shared<const std::vector<std::byte>>(std::move(bytes));
  }
  Disk out;
  int next_id = 0;
  // Parents sort before their children, so a lost directory takes everything beneath it along.
  std::set<std::string> dirs{""};
  for (const auto& [dir, states] : names_) {
    if (!dirs.contains(dir)) {
      continue;
    }
    std::set<std::string> known;
    for (const Names& names : states) {
      for (const auto& [name, id] : names) {
        known.insert(name);
      }
    }
    Names& kept = out.names_[dir].emplace_back();
    for (const std::string& name : known) {
      const Names& names = states[pick(states.size())];
      const auto found = names.find(name);
      if (found == names.end()) {
        continue;
      }
      if (found->second == kDirectory) {
        kept[name] = kDirectory;
        dirs.insert(join(dir, name));
      } else {
        const Bytes& bytes = left.at(found->second);
        out.files_[next_id] = {.now = bytes, .synced = bytes};
        kept[name] = next_id++;
      }
    }
  }
  return out;
}

std::vector<Disk> crash_points(const std::filesystem::path& root, const Disk& start,
                               const std::function<void()>& action) {
  Recorder active(std::filesystem::canonical(root), start);
  recorder = &active;
  look();
  action();
  look();
  recorder = nullptr;
  return active.take();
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
  const auto real = rme::io::libc<decltype(pwritev)>("pwritev");
  if (rme::io::recorder == nullptr) {
    return real(fd, iov, count, offset);
  }
  std::vector<iovec> part;
  auto room = static_cast<std::size_t>(rme::io::kPage - offset % rme::io::kPage);
  for (int i = 0; i < count && room != 0; ++i) {
    iovec piece = iov[i];  // NOLINT(*-pointer-arithmetic)
    piece.iov_len = std::min(piece.iov_len, room);
    room -= piece.iov_len;
    part.push_back(piece);
  }
  rme::io::look();
  const ssize_t written = real(fd, part.data(), static_cast<int>(part.size()), offset);
  rme::io::look(fd);
  return written;
}

int posix_fallocate(int fd, off_t offset, off_t length) {
  rme::io::look();
  const int error = rme::io::libc<decltype(posix_fallocate)>("posix_fallocate")(fd, offset, length);
  rme::io::look(fd);
  return error;
}

int fsync(int fd) {
  return rme::io::sync_with(fd, "fsync");
}

int fdatasync(int fd) {
  return rme::io::sync_with(fd, "fdatasync");
}

int rename(const char* from, const char* to) noexcept {
  rme::io::look();
  const int result = rme::io::libc<int(const char*, const char*)>("rename")(from, to);
  rme::io::look();
  return result;
}

int remove(const char* path) noexcept {
  rme::io::look();
  const int result = rme::io::libc<int(const char*)>("remove")(path);
  rme::io::look();
  return result;
}

// NOLINTEND(readability-inconsistent-declaration-parameter-name)

}  // extern "C"
