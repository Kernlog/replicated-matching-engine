// The least a replicated command can take on this machine: client, leader and one follower, one thread each,
// frames of today's sizes, the entry written and synced by both nodes, nothing else.
// usage: floor DIR block|spin [rate]
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
bool spin = false;

int check(int result) {
  if (result < 0) {
    std::perror("floor");
    std::exit(1);
  }
  return result;
}

std::pair<int, int> connected() {
  const int listener = check(::socket(AF_INET, SOCK_STREAM, 0));
  sockaddr_in at{};
  at.sin_family = AF_INET;
  at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof at;
  check(::bind(listener, reinterpret_cast<sockaddr*>(&at), size));
  check(::listen(listener, 1));
  check(::getsockname(listener, reinterpret_cast<sockaddr*>(&at), &size));
  const int a = check(::socket(AF_INET, SOCK_STREAM, 0));
  check(::connect(a, reinterpret_cast<sockaddr*>(&at), size));
  const int b = check(::accept(listener, nullptr, nullptr));
  const int on = 1;
  for (const int s : {a, b}) {
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  }
  return {a, b};
}

void take(int s, std::size_t bytes) {
  char buffer[256];
  while (bytes != 0) {
    const ssize_t n = ::recv(s, buffer, bytes, spin ? MSG_DONTWAIT : 0);
    if (n > 0) {
      bytes -= static_cast<std::size_t>(n);
    } else if (spin) {
      ::sched_yield();
    }
  }
}

void give(int s, std::size_t bytes) {
  static const char zeros[256] = {};
  check(static_cast<int>(::send(s, zeros, bytes, MSG_NOSIGNAL)));
}
}  // namespace

int main(int, char** argv) {
  constexpr int kCommands = 40'000;
  spin = std::string(argv[2]) == "spin";
  const auto gap = std::chrono::nanoseconds(1'000'000'000 / (argv[3] ? std::atoi(argv[3]) : 10'000));
  const auto [client, leader_client] = connected();
  const auto [leader_peer, follower] = connected();
  const auto open_log = [&](const char* name) {
    const int fd = check(::open((std::string(argv[1]) + name).c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644));
    check(::posix_fallocate(fd, 0, 80 * kCommands));
    return fd;
  };
  const int logs[2] = {open_log("/leader"), open_log("/follower")};
  const auto write = [](int fd, int i) {
    static const char record[80] = {1};
    check(static_cast<int>(::pwrite(fd, record, sizeof record, i * 80)));
    check(::fdatasync(fd));
  };
  std::thread follow([&, peer = follower] {
    for (int i = 0; i < kCommands; ++i) {
      take(peer, 144);
      write(logs[1], i);
      give(peer, 80);
    }
  });
  std::thread lead([&, from = leader_client, to = leader_peer] {
    for (int i = 0; i < kCommands; ++i) {
      take(from, 64);
      give(to, 144);
      write(logs[0], i);
      take(to, 80);
      give(from, 91);
    }
  });
  std::vector<double> us;
  auto next = Clock::now();
  for (int i = 0; i < kCommands; ++i) {
    next += gap;
    while (Clock::now() < next) {
      ::sched_yield();
    }
    const auto sent = Clock::now();
    give(client, 64);
    take(client, 91);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - sent).count());
  }
  follow.join();
  lead.join();
  std::ranges::sort(us);
  std::printf("floor %s: p50 %.1f p99 %.1f p99.9 %.1f us\n", argv[2], us[kCommands / 2], us[kCommands * 99 / 100],
              us[kCommands * 999 / 1000]);
}
