#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/wait.h>

#include <array>
#include <asio/as_tuple.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gateway/protocol.hpp"
#include "io/frame.hpp"

namespace rme {
namespace {

using asio::ip::tcp;

// Answers a connection's first two commands, enough for a leader check, and then stops reading, as
// a leader that no longer keeps up does. It hangs up after half a minute, so that a loadgen without
// a deadline of its own fails instead of hanging the test.
class StallingLeader {
 public:
  explicit StallingLeader(bool drops_first_registration = false)
      : acceptor_(io_), drops_registration_(drops_first_registration) {
    const tcp::endpoint any_port(asio::ip::make_address("127.0.0.1"), 0);
    acceptor_.open(any_port.protocol());
    // Small, so that the client's writes soon have nowhere to go.
    acceptor_.set_option(asio::socket_base::receive_buffer_size(64 * 1024));
    acceptor_.bind(any_port);
    acceptor_.listen();
    asio::co_spawn(io_, accept(), asio::detached);
    thread_ = std::jthread([this] { io_.run(); });
  }
  StallingLeader(const StallingLeader&) = delete;
  StallingLeader& operator=(const StallingLeader&) = delete;
  StallingLeader(StallingLeader&&) = delete;
  StallingLeader& operator=(StallingLeader&&) = delete;
  ~StallingLeader() { io_.stop(); }

  [[nodiscard]] std::uint16_t port() const { return acceptor_.local_endpoint().port(); }

 private:
  asio::awaitable<void> accept() {
    for (;;) {
      asio::co_spawn(io_, serve(co_await acceptor_.async_accept(asio::use_awaitable)),
                     asio::detached);
    }
  }

  asio::awaitable<void> serve(tcp::socket socket) {
    io::FrameDecoder decoder(std::size_t{64} << 10U);
    for (int answered = 0; answered < 2;) {
      const std::span<std::byte> space = decoder.writable();
      const auto [error, read] = co_await socket.async_read_some(
          asio::buffer(space.data(), space.size()), asio::as_tuple(asio::use_awaitable));
      if (error) {
        co_return;
      }
      decoder.commit(read);
      for (; answered < 2; ++answered) {
        const std::optional<io::Frame> frame = decoder.next();
        if (!frame) {
          break;
        }
        const engine::ClientCommand command =
            gateway::decode_submit(frame->body).value_or(engine::ClientCommand{});
        if (drops_registration_ && command.client == engine::kRegisterClient &&
            command.seq == kFirstStream) {
          drops_registration_ = false;
          continue;
        }
        std::vector<std::byte> out;
        gateway::encode_ack(answer(command), out);
        co_await asio::async_write(socket, asio::buffer(out), asio::use_awaitable);
      }
    }
    asio::steady_timer patience(socket.get_executor(), std::chrono::seconds(30));
    co_await patience.async_wait(asio::use_awaitable);
  }

  static gateway::Ack answer(const engine::ClientCommand& got) {
    const bool registers = got.client == engine::kRegisterClient;
    return {
        .index = 1,
        .client = registers ? 7 : got.client,
        .seq = got.seq,
        .result = registers ? engine::SessionResult::kRegistered : engine::SessionResult::kApplied,
        .events = {}};
  }

  // The nonce of loadgen's first stream; its leader check has another.
  static constexpr std::uint64_t kFirstStream = 1;

  asio::io_context io_{1};
  tcp::acceptor acceptor_;
  bool drops_registration_;
  std::jthread thread_;
};

// Its exit code and what it printed; 124 if it had to be stopped.
std::pair<int, std::string> loadgen(const StallingLeader& leader, const std::string& load) {
  const std::string command = "timeout 60 " + std::string(RME_LOADGEN_PATH) +
                              " --member 127.0.0.1:" + std::to_string(leader.port()) +
                              " --connections 1 --warmup 0 " + load;
  std::FILE* pipe = ::popen(command.c_str(), "r");  // NOLINT(cert-env33-c)
  if (pipe == nullptr) {
    return {-1, {}};
  }
  std::string text;
  std::array<char, 256> chunk{};
  while (std::fgets(chunk.data(), static_cast<int>(chunk.size()), pipe) != nullptr) {
    text += chunk.data();
  }
  const int status = ::pclose(pipe);
  return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, text};
}

TEST(Loadgen, EndsWhenTheClusterStopsTakingCommands) {
  const StallingLeader leader;
  const auto [code, text] = loadgen(leader, "--rate 1000000 --seconds 1");
  EXPECT_EQ(code, 1);
  EXPECT_THAT(text, ::testing::HasSubstr(" acked=2 applied=2 "));
}

// As when the leader's ack ring is full.
TEST(Loadgen, RegistersAgainWhenTheAckIsLost) {
  const StallingLeader leader(true);
  const auto [code, text] = loadgen(leader, "--rate 2 --seconds 1");
  EXPECT_EQ(code, 0);
  EXPECT_THAT(text, ::testing::HasSubstr(" sent=2 acked=2 applied=2 "));
}

}  // namespace
}  // namespace rme
