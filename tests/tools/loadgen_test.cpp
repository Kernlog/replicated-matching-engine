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

// Answers a connection's first two commands, which is a leader check or a registration and one
// command, and then stops reading, as a leader that no longer keeps up does. It hangs up after half
// a minute, so that a loadgen without a deadline of its own fails instead of hanging the test.
class StallingLeader {
 public:
  StallingLeader() : acceptor_(io_) {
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

  static asio::awaitable<void> serve(tcp::socket socket) {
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
        std::vector<std::byte> out;
        gateway::encode_ack(answer(gateway::decode_submit(frame->body)), out);
        co_await asio::async_write(socket, asio::buffer(out), asio::use_awaitable);
      }
    }
    asio::steady_timer patience(socket.get_executor(), std::chrono::seconds(30));
    co_await patience.async_wait(asio::use_awaitable);
  }

  static gateway::Ack answer(const std::optional<engine::ClientCommand>& command) {
    const engine::ClientCommand got = command.value_or(engine::ClientCommand{});
    const bool registers = got.client == engine::kRegisterClient;
    return {
        .index = 1,
        .client = registers ? 7 : got.client,
        .seq = got.seq,
        .result = registers ? engine::SessionResult::kRegistered : engine::SessionResult::kApplied,
        .events = {}};
  }

  asio::io_context io_{1};
  tcp::acceptor acceptor_;
  std::jthread thread_;
};

TEST(Loadgen, EndsWhenTheClusterStopsTakingCommands) {
  const StallingLeader leader;
  const std::string command = std::string(RME_LOADGEN_PATH) +
                              " --member 127.0.0.1:" + std::to_string(leader.port()) +
                              " --connections 1 --rate 1000000 --seconds 1 --warmup 0";
  std::FILE* pipe = ::popen(command.c_str(), "r");  // NOLINT(cert-env33-c)
  ASSERT_NE(pipe, nullptr);
  std::string text;
  std::array<char, 256> chunk{};
  while (std::fgets(chunk.data(), static_cast<int>(chunk.size()), pipe) != nullptr) {
    text += chunk.data();
  }
  const int status = ::pclose(pipe);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 1);
  EXPECT_THAT(text, ::testing::HasSubstr(" acked=1 applied=1 "));
}

}  // namespace
}  // namespace rme
