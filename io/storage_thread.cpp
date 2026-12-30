#include "io/storage_thread.hpp"

#include <array>
#include <utility>

#include "core/assert.hpp"
#include "core/probe.hpp"
#include "io/affinity.hpp"

namespace rme::io {

namespace {

constexpr std::size_t kBatch = 256;

}  // namespace

StorageThread::StorageThread(DiskStorage& storage, std::function<void()> before_sync,
                             std::size_t capacity, std::optional<int> cpu)
    : storage_(storage),
      before_sync_(std::move(before_sync)),
      queue_(capacity),
      thread_([this, cpu] {
        pin_this_thread(cpu);
        run();
      }) {}

StorageThread::~StorageThread() {
  queue_.push(StorageWork{});
  thread_.join();
}

void StorageThread::submit(StorageWork&& work) noexcept {
  RME_ASSERT(work.seq != 0);
  queue_.push(std::move(work));
}

void StorageThread::stage(const StorageWork& work, bool pending) {
  if (work.state) {
    storage_.save(*work.state);
  }
  if (work.snapshot) {
    // DiskStorage writes a snapshot before the entries it holds, so earlier entries sync first.
    if (pending) {
      storage_.sync();
      ++stats_.syncs;
    }
    storage_.save_snapshot(*work.snapshot);
  }
  if (!work.entries.empty()) {
    storage_.append(work.entries);
  }
}

void StorageThread::run() {
  std::vector<StorageWork> batch(kBatch);
  for (;;) {
    queue_.wait();
    const std::size_t count = queue_.pop_n(batch);
    std::uint64_t last = 0;
    std::uint64_t index = 0;
    probe::mark(probe::kSyncStart, count);
    bool pending = false;
    bool stop = false;
    for (std::size_t i = 0; i < count; ++i) {
      StorageWork& work = batch[i];
      if (work.seq == 0) {
        stop = true;
        continue;
      }
      stage(work, pending);
      pending = true;
      last = work.seq;
      index = work.entries.empty() ? index : work.entries.back().index.value();
      ++stats_.works;
      work = StorageWork{};
    }
    if (pending) {
      if (before_sync_) {
        before_sync_();
      }
      storage_.sync();
      ++stats_.syncs;
      synced_.store(last, std::memory_order_release);
      probe::mark(probe::kSynced, index);
    }
    if (stop) {
      return;
    }
  }
}

}  // namespace rme::io
