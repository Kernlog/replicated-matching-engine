#pragma once

#include <array>
#include <asio/awaitable.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/spsc.hpp"
#include "gateway/protocol.hpp"
#include "io/frame.hpp"
#include "node/node.hpp"

namespace rme::gateway {

struct GatewayLimits {
  // One more is refused. Each takes an open file, and 1,024 of those is a common limit.
  std::size_t clients = 512;
  // Replies that clients have not taken yet, over all of them. Past it, clients that are owed more
  // than kPauseUnsentBytes are closed, those that take theirs slowest first.
  std::size_t unsent_bytes = std::size_t{256} << 20U;
  // How long a client may take nothing it is sent, or be gone without a word, before its connection
  // is closed. Half of what Client keeps trying for, so that one shut out by its own dead
  // connections gets back in. The kernel counts in thirds of it, in whole seconds.
  std::chrono::seconds silent_timeout{15};
};

// Client-facing TCP endpoint of a node, on its own Asio thread. Submissions go to the node's core;
// an ack goes back only after the command's entry is committed and applied here, so an acked
// command survives any minority of failures.
class Gateway {
 public:
  // A client that does not read its acks is not read either, once this much waits for it or this
  // many of its commands are unanswered. With 50 ms commits 4,096 commands cost a lone connection a
  // third of its throughput and 16,384 cost nothing; that is half the ack ring, so no client can
  // overflow it alone, and about 1.6 MB of ordinary acks. A few commands can still owe far more
  // (sweeping a full book is a 2.6 MB ack), so past the last limit the connection is closed.
  static constexpr std::size_t kPauseUnsentBytes = std::size_t{256} << 10U;
  static constexpr std::size_t kMaxInFlight = 16'384;
  static constexpr std::size_t kMaxUnsentBytes = std::size_t{16} << 20U;
  // Sessions and pending registrations of one connection, which is closed past that many. Any
  // number is taken for a session, so without a limit one client could name millions.
  static constexpr std::size_t kMaxSessions = 8192;

  Gateway(const std::string& host, std::uint16_t port, GatewayLimits limits = {});
  Gateway(const Gateway&) = delete;
  Gateway& operator=(const Gateway&) = delete;
  Gateway(Gateway&&) = delete;
  Gateway& operator=(Gateway&&) = delete;
  ~Gateway();

  // Runs on the node's core thread; pass it to the Node before start.
  [[nodiscard]] node::Node::OutcomeHandler outcome_handler();

  void start(node::Node& node);
  void stop();

  [[nodiscard]] std::uint16_t port() const;
  // Acks dropped because the gateway was not draining them, or because the session moved to a
  // connection that is behind on its own.
  [[nodiscard]] std::uint64_t dropped_acks() const noexcept {
    return dropped_acks_.load(std::memory_order_relaxed);
  }
  // Bytes of replies that clients have not taken yet.
  [[nodiscard]] std::uint64_t unsent_bytes() const noexcept {
    return unsent_bytes_.load(std::memory_order_relaxed);
  }
  // Connections left unread until their client catches up on its replies.
  [[nodiscard]] std::uint64_t paused() const noexcept {
    return paused_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t clients() const noexcept {
    return clients_.load(std::memory_order_relaxed);
  }
  // Sessions and pending registrations whose acks have a connection to go to.
  [[nodiscard]] std::uint64_t routes() const noexcept {
    return routes_.load(std::memory_order_relaxed);
  }

 private:
  using Clock = std::chrono::steady_clock;
  struct Connection;
  struct SnapshotFrame;
  using Routes = std::map<std::uint64_t, std::weak_ptr<Connection>>;

  asio::awaitable<void> accept();
  asio::awaitable<void> serve(std::shared_ptr<Connection> connection);
  asio::awaitable<void> write_loop(std::shared_ptr<Connection> connection);
  void on_frame(const std::shared_ptr<Connection>& connection, const io::Frame& frame);
  template <typename Encode>
  void reply(Connection& connection, Encode encode);
  void make_room(const Connection& served);
  void cut_off(Connection& connection);
  void on_snapshot_request(const std::shared_ptr<Connection>& connection);
  void build_snapshot();
  void send_snapshot(const std::vector<std::weak_ptr<Connection>>& waited,
                     const FeedSnapshot& snapshot);
  void on_submit(const std::shared_ptr<Connection>& connection, std::span<const std::byte> body);
  void take_session(const std::shared_ptr<Connection>& connection, std::uint64_t session);
  void drain();
  void count_routes() noexcept;
  [[nodiscard]] std::atomic<std::uint32_t>& live(std::uint64_t session) noexcept {
    return live_[(session * 0x9E3779B97F4A7C15U) >> (64U - kLiveBits)];
  }

  GatewayLimits limits_;
  // Before io_, whose connections still count their snapshots out as it is destroyed.
  std::atomic<std::uint64_t> unsent_bytes_{0};
  asio::io_context io_{1};
  asio::ip::tcp::acceptor acceptor_;
  node::Node* node_ = nullptr;
  SpscQueue<Ack> acks_{2 * kMaxInFlight};
  alignas(kFalseSharingRange) std::atomic<bool> drain_posted_{false};
  std::atomic<std::size_t> ring_bytes_{0};
  std::atomic<std::uint64_t> dropped_acks_{0};
  std::atomic<std::uint64_t> routes_{0};
  // How many of sessions_' keys hash to each slot. The core reads it to skip acks that nobody waits
  // for, as on every follower; two sessions sharing a slot cost only a wasted copy.
  static constexpr unsigned kLiveBits = 12;
  std::array<std::atomic<std::uint32_t>, std::size_t{1} << kLiveBits> live_{};
  std::atomic<std::uint64_t> paused_{0};
  std::atomic<std::uint64_t> clients_{0};
  Clock::time_point next_accept_report_;
  Clock::time_point next_refusal_report_;
  Clock::time_point next_sessions_report_;
  Clock::time_point next_unsent_report_;
  // One snapshot is built at a time, for all that asked before it was begun.
  bool building_snapshot_ = false;
  std::vector<std::weak_ptr<Connection>> want_snapshot_;
  std::set<Connection*> open_;
  Routes registering_;
  Routes sessions_;
  std::jthread thread_;
};

}  // namespace rme::gateway
