#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

// Trial only. Each thread writes 32-byte events to its own mapped file under $RME_PROBE, so nothing
// has to be dumped at exit; without the variable a mark is one thread-local load and a branch.
namespace rme::probe {

enum Kind : std::uint32_t {
  kIntended = 1,   // client: seq, -, session
  kSent = 2,       // client: seq, -, session
  kClientAck = 3,  // client: seq, index, session
  kGateway = 4,    // gateway has decoded a command: seq, -, session
  kPropose = 5,    // core has it in Raft: seq, -, session
  kRefuse = 6,     // Raft is at its uncommitted limit
  kReady = 7,      // Ready with entries taken, writes and sends submitted: first, last
  kTaken = 8,      // Ready with committed entries taken: first, last, seq it waits for
  kRelease = 9,    // those are let go: first, last
  kApplied = 10,   // and applied: first, last
  kReplyOut = 11,  // follower: match
  kStepAppend = 12,  // follower core: last index, -, itself
  kStepAck = 13,     // leader core: match, from
  kCommit = 14,      // commit index, 0 after a message or 1 after a sync
  kQueued = 15,      // network: last index or match, frame number, to
  kWritten = 16,     // network: frames so far, bytes, to
  kNetRead = 17,     // network: bytes
  kRecvAppend = 18,  // network: last index, -, from
  kRecvAck = 19,     // network: match, -, from
  kSyncStart = 20,   // storage: works in the group
  kSynced = 21,      // storage: last index
  kAckPop = 22,      // gateway: seq, index, session
  kGap = 23,         // core: loop took this many ns
  kSleep = 24,       // core: about to sleep
  kImage = 25,       // core: replica snapshot begins
  kImageEnd = 26,
  kErased = 27,      // core: log cut
  kCompactEnd = 28,  // core: snapshot copied and handed to storage
  kRoll = 29,        // storage: segment change begins
  kRollEnd = 30,
  kDropSegment = 31,
  kDropSegmentEnd = 32,
  kAckWrite = 33,    // gateway: bytes written to a client
  kBusy = 34,        // core: ns spent so far in loops that found something to do
};

struct Event {
  std::int64_t t;
  std::uint64_t a;
  std::uint64_t b;
  std::uint32_t kind;
  std::uint32_t who;
};
static_assert(sizeof(Event) == 32);

struct Buffer {
  Event* next = nullptr;
  Event* end = nullptr;

  Buffer() noexcept {
    const char* const dir = std::getenv("RME_PROBE");
    if (dir == nullptr) {
      return;
    }
    const std::size_t bytes = std::size_t{96} << 20U;
    const std::string path = std::string(dir) + "/" + std::to_string(::getpid()) + "-" +
                             std::to_string(::gettid()) + ".bin";
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
      return;
    }
    void* const at =
        ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
    ::close(fd);
    if (at != MAP_FAILED) {
      next = static_cast<Event*>(at);
      end = next + bytes / sizeof(Event);
    }
  }
};

inline thread_local Buffer buffer;

inline std::int64_t now() noexcept {
  return std::chrono::steady_clock::now().time_since_epoch().count();
}

inline void mark_at(std::int64_t t, Kind kind, std::uint64_t a, std::uint64_t b = 0,
                    std::uint32_t who = 0) noexcept {
  Buffer& to = buffer;
  if (to.next != to.end) {
    *to.next++ = Event{t, a, b, kind, who};
  }
}

inline void mark(Kind kind, std::uint64_t a, std::uint64_t b = 0, std::uint32_t who = 0) noexcept {
  if (buffer.next != buffer.end) {
    mark_at(now(), kind, a, b, who);
  }
}

// A client record starts with its session and seq.
template <typename Bytes>
void mark_record(Kind kind, const Bytes& record) noexcept {
  std::uint64_t words[2];
  std::memcpy(words, record.data(), sizeof words);
  mark(kind, words[1], 0, static_cast<std::uint32_t>(words[0]));
}

}  // namespace rme::probe
