// Loaded into any build of the node: names its threads after what they run, and with -DCOUNT also
// counts what each allocates, in <dir>/<pid>.alloc, which can be read at any time.
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <typeinfo>

namespace {

struct State {
  virtual ~State();
  virtual void run() = 0;
};

const char* role(const char* type) {
  const char* const roles[][2] = {{"13StorageThread", "storage"},
                                  {"9Transport", "network"},
                                  {"7Gateway", "gateway"},
                                  {"4Node5start", "core"}};
  for (const auto& known : roles) {
    if (std::strstr(type, known[0]) != nullptr) {
      return known[1];
    }
  }
  return nullptr;
}

}  // namespace

extern "C" int pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*),
                              void* arg) {
  static const auto real =
      reinterpret_cast<decltype(&pthread_create)>(dlsym(RTLD_NEXT, "pthread_create"));
  const char* name = nullptr;
  Dl_info info{};
  if (arg != nullptr && std::getenv("NAME_THREADS") != nullptr) {
    // std::thread passes an object with a virtual destructor; anything else here is asio's own.
    if (dladdr(*static_cast<void**>(arg), &info) != 0) {
      name = role(typeid(*static_cast<State*>(arg)).name());
    }
  }
  const int result = real(thread, attr, start, arg);
  if (result == 0 && name != nullptr) {
    pthread_setname_np(*thread, name);
  }
  return result;
}

#ifdef COUNT
namespace {

struct Slot {
  std::uint64_t tid;
  std::uint64_t calls;
  std::uint64_t bytes;
  std::uint64_t frees;
};

Slot* slots() {
  static Slot* const at = [] {
    char path[256];
    const char* const dir = std::getenv("COUNT_DIR");
    std::snprintf(path, sizeof path, "%s/%d.alloc", dir == nullptr ? "/tmp" : dir, ::getpid());
    const int fd = ::open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ::ftruncate(fd, 64 * sizeof(Slot)) != 0) {
      std::abort();
    }
    return static_cast<Slot*>(
        ::mmap(nullptr, 64 * sizeof(Slot), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  }();
  return at;
}

std::uint32_t used = 0;
thread_local Slot* mine __attribute__((tls_model("initial-exec"))) = nullptr;

Slot& slot() {
  if (mine == nullptr) {
    mine = slots() + __atomic_fetch_add(&used, 1, __ATOMIC_RELAXED) % 64;
    mine->tid = static_cast<std::uint64_t>(::gettid());
  }
  return *mine;
}

}  // namespace

extern "C" void* __libc_malloc(std::size_t);
extern "C" void __libc_free(void*);

extern "C" void* malloc(std::size_t size) {
  Slot& to = slot();
  ++to.calls;
  to.bytes += size;
  return __libc_malloc(size);
}

extern "C" void free(void* at) {
  if (at != nullptr) {
    ++slot().frees;
  }
  __libc_free(at);
}
#endif
