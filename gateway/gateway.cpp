#include "gateway/gateway.hpp"

#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <set>
#include <utility>
#include <vector>

#include "io/frame.hpp"

namespace rme::gateway {

namespace {

constexpr auto kNoThrow = asio::as_tuple(asio::use_awaitable);

template <typename Routes, typename Connection>
void take_route(Routes& routes, std::set<std::uint64_t>& keys, std::uint64_t key,
                const std::shared_ptr<Connection>& connection) {
  auto& owner = routes[key];
  if (owner.lock() != connection) {
    owner = connection;
    keys.insert(key);
  }
}

template <typename Routes, typename Connection>
void drop_routes(Routes& routes, const std::set<std::uint64_t>& keys,
                 const std::shared_ptr<Connection>& connection) {
  for (const std::uint64_t key : keys) {
    if (const auto found = routes.find(key);
        found != routes.end() && found->second.lock() == connection) {
      routes.erase(found);
    }
  }
}

}  // namespace

struct Gateway::Connection {
  explicit Connection(asio::ip::tcp::socket s)
      : socket(std::move(s)), wake(socket.get_executor()) {}

  asio::ip::tcp::socket socket;
  asio::steady_timer wake;
  std::vector<std::byte> queued;
  std::vector<std::byte> writing;
  // Keys this connection was routed under; a newer connection may since have taken one over.
  std::set<std::uint64_t> registering;
  std::set<std::uint64_t> sessions;
  bool closed = false;
};

// Clients and health checks are refused until start(), when the node has loaded its data.
Gateway::Gateway(const std::string& host, std::uint16_t port) : acceptor_(io_) {
  const asio::ip::tcp::endpoint endpoint(asio::ip::make_address(host), port);
  acceptor_.open(endpoint.protocol());
  acceptor_.set_option(asio::socket_base::reuse_address(true));
  acceptor_.bind(endpoint);
}

Gateway::~Gateway() {
  stop();
}

std::uint16_t Gateway::port() const {
  return acceptor_.local_endpoint().port();
}

node::Node::OutcomeHandler Gateway::outcome_handler() {
  // The core never waits on the gateway: with the ring full (a stalled or stopped gateway) the
  // ack is dropped, and the client's resend of that seq gets the cached result back.
  return [this](std::uint64_t index, const engine::Outcome& outcome) {
    if (!acks_.try_push(Ack{.index = index,
                            .client = outcome.client,
                            .seq = outcome.seq,
                            .result = outcome.result,
                            .events = outcome.events})) {
      dropped_acks_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (!drain_posted_.exchange(true, std::memory_order_acq_rel)) {
      asio::post(io_, [this] { drain(); });
    }
  };
}

void Gateway::start(node::Node& node) {
  node_ = &node;
  acceptor_.listen();
  asio::co_spawn(io_, accept(), asio::detached);
  thread_ = std::jthread([this] { io_.run(); });
}

void Gateway::stop() {
  io_.stop();
  if (thread_.joinable()) {
    thread_.join();
  }
}

asio::awaitable<void> Gateway::accept() {
  for (;;) {
    auto [error, socket] = co_await acceptor_.async_accept(kNoThrow);
    if (error == asio::error::operation_aborted) {
      co_return;
    }
    if (!error) {
      asio::error_code ignored;
      socket.set_option(asio::ip::tcp::no_delay(true), ignored);
      auto connection = std::make_shared<Connection>(std::move(socket));
      asio::co_spawn(io_, write_loop(connection), asio::detached);
      asio::co_spawn(io_, serve(std::move(connection)), asio::detached);
    }
  }
}

asio::awaitable<void> Gateway::serve(std::shared_ptr<Connection> connection) {
  io::FrameDecoder decoder(std::size_t{64} << 10U);
  while (!connection->closed) {
    const std::span<std::byte> space = decoder.writable();
    auto [error, read] = co_await connection->socket.async_read_some(
        asio::buffer(space.data(), space.size()), kNoThrow);
    if (error) {
      break;
    }
    decoder.commit(read);
    while (const std::optional<io::Frame> frame = decoder.next()) {
      if (frame->type == static_cast<std::uint16_t>(FrameType::kSnapshotRequest)) {
        on_snapshot_request(connection);
        continue;
      }
      if (frame->type != static_cast<std::uint16_t>(FrameType::kSubmit)) {
        connection->closed = true;
        break;
      }
      on_submit(connection, frame->body);
    }
    if (decoder.error() != io::FrameError::kNone) {
      break;
    }
  }
  connection->closed = true;
  connection->wake.cancel();
  drop_routes(registering_, connection->registering, connection);
  drop_routes(sessions_, connection->sessions, connection);
  count_routes();
}

void Gateway::count_routes() noexcept {
  routes_.store(registering_.size() + sessions_.size(), std::memory_order_relaxed);
}

void Gateway::on_snapshot_request(const std::shared_ptr<Connection>& connection) {
  node_->request_snapshot([this, weak = std::weak_ptr(connection)](std::uint64_t applied,
                                                                   std::uint64_t next_seq,
                                                                   std::vector<std::byte> image) {
    FeedSnapshot snapshot{.applied = applied, .next_seq = next_seq, .image = std::move(image)};
    asio::post(io_, [weak, snapshot = std::move(snapshot)] {
      if (const std::shared_ptr<Connection> alive = weak.lock(); alive && !alive->closed) {
        encode_snapshot(snapshot, alive->queued);
        alive->wake.cancel();
      }
    });
  });
}

void Gateway::on_submit(const std::shared_ptr<Connection>& connection,
                        std::span<const std::byte> body) {
  const std::optional<engine::ClientCommand> command = decode_submit(body);
  if (!command) {
    connection->closed = true;
    return;
  }
  if (const node::NodeStatus status = node_->status(); status.role != consensus::Role::kLeader) {
    encode_redirect(Redirect{.leader = status.leader}, connection->queued);
    connection->wake.cancel();
    return;
  }
  if (command->client == engine::kRegisterClient) {
    take_route(registering_, connection->registering, command->seq, connection);
  } else {
    take_route(sessions_, connection->sessions, command->client, connection);
  }
  count_routes();
  node_->submit({body.begin(), body.end()});
}

void Gateway::drain() {
  // Not a store: the ring could be read before the store is visible, and then a push in between
  // would find a drain already posted and wait for the next one.
  drain_posted_.exchange(false, std::memory_order_acq_rel);
  while (std::optional<Ack> ack = acks_.try_pop()) {
    std::shared_ptr<Connection> connection;
    if (ack->result == engine::SessionResult::kRegistered) {
      if (const auto found = registering_.find(ack->seq); found != registering_.end()) {
        connection = found->second.lock();
        registering_.erase(found);
        if (connection) {
          connection->registering.erase(ack->seq);
          take_route(sessions_, connection->sessions, ack->client, connection);
        }
        count_routes();
      }
    } else if (const auto found = sessions_.find(ack->client); found != sessions_.end()) {
      connection = found->second.lock();
    }
    if (connection && !connection->closed) {
      encode_ack(*ack, connection->queued);
      connection->wake.cancel();
    }
  }
}

asio::awaitable<void> Gateway::write_loop(std::shared_ptr<Connection> connection) {
  while (!connection->closed) {
    if (connection->queued.empty()) {
      connection->wake.expires_at(asio::steady_timer::time_point::max());
      co_await connection->wake.async_wait(kNoThrow);
      continue;
    }
    std::swap(connection->queued, connection->writing);
    auto [error, written] =
        co_await asio::async_write(connection->socket, asio::buffer(connection->writing), kNoThrow);
    connection->writing.clear();
    if (error) {
      connection->closed = true;
    }
  }
  asio::error_code ignored;
  connection->socket.close(ignored);
}

}  // namespace rme::gateway
