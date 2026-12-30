#pragma once

#include <unistd.h>

#include <filesystem>
#include <string>

namespace rme::io {

class TempDir {
 public:
  explicit TempDir(const std::filesystem::path& parent = std::filesystem::temp_directory_path()) {
    std::string pattern = (parent / "rme-XXXXXX").string();
    path_ = ::mkdtemp(pattern.data());
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;
  ~TempDir() { std::filesystem::remove_all(path_); }

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

// For tests that a real disk could only slow down: they decide themselves what a crash keeps, or
// are not about storage. A sync is free here, and so are thousands of small files.
struct MemoryDir : TempDir {
  MemoryDir() : TempDir("/dev/shm") {}
};

}  // namespace rme::io
