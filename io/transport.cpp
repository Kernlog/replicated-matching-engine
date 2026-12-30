#include "io/transport.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/connect.hpp>
#include <asio/detached.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <chrono>
#include <utility>

#include "core/probe.hpp"
#include "io/affinity.hpp"
#include "io/raft_codec.hpp"

namespace rme::io {

namespace {

constexpr auto kNoThrow = asio::as_tuple(asio::use_awaitable);
constexpr int kSocketBuffer = 4 << 20;
constexpr auto kFirstRetry = std::chrono::milliseconds(20);
constexpr auto kMaxRetry = std::chrono::milliseconds(500);
constexpr std::size_t kMaxQueuedFrames = 4096;
constexpr auto kReportEvery = std::chrono::seconds(5);
constexpr auto kAcceptRetry = std::chrono::milliseconds(100);

// 0 for what carries no entries and acknowledges none.
std::uint64_t position(const consensus::Message& message) {
  if (const auto* append = std::get_if<consensus::AppendRequest>(&message.body)) {
    return append->entries.empty() ? 0 : append->entries.back().index.value();
  }
  const auto* ack = std::get_if<consensus::AppendResponse>(&message.body);
  return ack == nullptr ? 0 : ack->match.value();
}

void configure(asio::ip::tcp::socket& socket) {
  asio::error_code ignored;
  socket.set_option(asio::ip::tcp::no_delay(true), ignored);
  socket.set_option(asio::socket_base::send_buffer_size(kSocketBuffer), ignored);
  socket.set_option(asio::socket_base::receive_buffer_size(kSocketBuffer), ignored);
}

}  // namespace

struct Transport::Peer {
  Peer(asio::io_context& io, PeerAddress where) : address(std::move(where)), socket(io), wake(io) {}

  PeerAddress address;
  asio::ip::tcp::socket socket;
  asio::steady_timer wake;
  std::vector<std::vector<std::byte>> queued;
  std::vector<std::vector<std::byte>> writing;
  std::vector<std::vector<std::byte>> spare;
  std::vector<asio::const_buffer> buffers;
  bool connected = false;
  std::uint64_t frames_queued = 0;
  std::uint64_t frames_written = 0;
  std::chrono::steady_clock::time_point next_report;
};

Transport::Transport(consensus::NodeId self, const std::string& host, std::uint16_t port,
                     Handler on_message)
    : self_(self),
      on_message_(std::move(on_message)),
      acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::make_address(host), port)) {}

Transport::~Transport() {
  stop();
}

std::uint16_t Transport::port() const {
  return acceptor_.local_endpoint().port();
}

void Transport::add_peer(PeerAddress address) {
  const consensus::NodeId id = address.id;
  peers_.emplace(id, std::make_unique<Peer>(io_, std::move(address)));
}

void Transport::start(std::optional<int> cpu) {
  asio::co_spawn(io_, accept(), asio::detached);
  for (auto& [id, peer] : peers_) {
    asio::co_spawn(io_, dial(peer.get()), asio::detached);
  }
  thread_ = std::jthread([this, cpu] {
    pin_this_thread(cpu);
    io_.run();
  });
}

void Transport::stop() {
  io_.stop();
  if (thread_.joinable()) {
    thread_.join();
  }
}

void Transport::send(consensus::Message&& message) noexcept {
  outbox_.push(std::move(message));
}

void Transport::flush() {
  if (!drain_posted_.exchange(true, std::memory_order_acq_rel)) {
    asio::post(io_, [this] { drain(); });
  }
}

void Transport::drain() {
  // Not a store: the ring could be read before the store is visible, and then a push in between
  // would find a drain already posted and wait for the next one.
  drain_posted_.exchange(false, std::memory_order_acq_rel);
  while (std::optional<consensus::Message> message = outbox_.try_pop()) {
    const auto found = peers_.find(message->to);
    if (found == peers_.end() || !found->second->connected ||
        found->second->queued.size() >= kMaxQueuedFrames) {
      ++stats_.dropped;
      continue;
    }
    Peer& peer = *found->second;
    std::vector<std::byte> frame;
    if (!peer.spare.empty()) {
      frame = std::move(peer.spare.back());
      peer.spare.pop_back();
    }
    frame.clear();
    scratch_.clear();
    encode_message(*message, scratch_);
    encode_frame(kRaftFrame, scratch_, frame);
    peer.queued.push_back(std::move(frame));
    probe::mark(probe::kQueued, position(*message), ++peer.frames_queued, message->to.value());
    peer.wake.cancel();
  }
}

asio::awaitable<void> Transport::accept() {
  asio::steady_timer retry(io_);
  std::chrono::steady_clock::time_point next_report;
  for (;;) {
    auto [error, socket] = co_await acceptor_.async_accept(kNoThrow);
    if (error == asio::error::operation_aborted) {
      co_return;
    }
    if (error) {
      // Out of files or memory: the peer stays in the backlog, so accepting it again at once would
      // fail again.
      if (const auto now = std::chrono::steady_clock::now(); now >= next_report) {
        spdlog::error("node {} cannot accept peers: {}", self_.value(), error.message());
        next_report = now + kReportEvery;
      }
      retry.expires_after(kAcceptRetry);
      co_await retry.async_wait(kNoThrow);
      continue;
    }
    asio::co_spawn(io_, serve(std::move(socket)), asio::detached);
  }
}

// The peer redials as soon as it is cut off, so without a limit this would flood the log.
void Transport::report_version(const Frame& frame) {
  const auto found = peers_.find(message_sender(frame.body).value_or(self_));
  const auto now = std::chrono::steady_clock::now();
  if (found == peers_.end() || now < found->second->next_report) {
    return;
  }
  found->second->next_report = now + kReportEvery;
  spdlog::error(
      "node {} refuses node {}: it sent Raft frame type {}, not {}; all nodes must run the same "
      "version",
      self_.value(), found->first.value(), frame.type, kRaftFrame);
}

asio::awaitable<void> Transport::serve(asio::ip::tcp::socket socket) {
  configure(socket);
  FrameDecoder decoder;
  for (;;) {
    const std::span<std::byte> space = decoder.writable();
    auto [error, read] =
        co_await socket.async_read_some(asio::buffer(space.data(), space.size()), kNoThrow);
    if (error) {
      co_return;
    }
    decoder.commit(read);
    probe::mark(probe::kNetRead, read);
    while (const std::optional<Frame> frame = decoder.next()) {
      if (frame->type != kRaftFrame) {
        report_version(*frame);
        co_return;
      }
      std::optional<consensus::Message> message = decode_message(frame->body);
      if (!message || message->to != self_) {
        co_return;
      }
      if (const std::uint64_t at = position(*message); at != 0) {
        const bool ack = std::holds_alternative<consensus::AppendResponse>(message->body);
        probe::mark(ack ? probe::kRecvAck : probe::kRecvAppend, at, 0, message->from.value());
      }
      on_message_(std::move(*message));
    }
    if (decoder.error() != FrameError::kNone) {
      co_return;
    }
  }
}

asio::awaitable<void> Transport::dial(Peer* peer) {
  asio::ip::tcp::resolver resolver(io_);
  auto delay = kFirstRetry;
  for (;;) {
    auto [resolve_error, endpoints] = co_await resolver.async_resolve(
        peer->address.host, std::to_string(peer->address.port), kNoThrow);
    if (!resolve_error) {
      auto [connect_error, endpoint] =
          co_await asio::async_connect(peer->socket, endpoints, kNoThrow);
      if (!connect_error) {
        configure(peer->socket);
        peer->connected = true;
        ++stats_.connects;
        delay = kFirstRetry;
        co_await write_loop(peer);
        peer->connected = false;
        stats_.dropped += peer->queued.size();
        peer->queued.clear();
      }
    }
    asio::error_code ignored;
    peer->socket.close(ignored);
    peer->wake.expires_after(delay);
    co_await peer->wake.async_wait(kNoThrow);
    delay = std::min<std::chrono::milliseconds>(delay * 2, kMaxRetry);
  }
}

asio::awaitable<void> Transport::write_loop(Peer* peer) {
  for (;;) {
    while (peer->queued.empty()) {
      peer->wake.expires_at(asio::steady_timer::time_point::max());
      co_await peer->wake.async_wait(kNoThrow);
    }
    std::swap(peer->queued, peer->writing);
    peer->buffers.clear();
    for (const std::vector<std::byte>& frame : peer->writing) {
      peer->buffers.emplace_back(frame.data(), frame.size());
    }
    auto [error, written] = co_await asio::async_write(peer->socket, peer->buffers, kNoThrow);
    ++stats_.writes;
    peer->frames_written += peer->writing.size();
    probe::mark(probe::kWritten, peer->frames_written, written, peer->address.id.value());
    stats_.frames_sent += error ? 0 : peer->writing.size();
    for (std::vector<std::byte>& frame : peer->writing) {
      peer->spare.push_back(std::move(frame));
    }
    peer->writing.clear();
    if (error) {
      co_return;
    }
  }
}

}  // namespace rme::io
