#include "gateway/gateway.hpp"

#include <linux/sockios.h>
#include <netinet/tcp.h>
#include <spdlog/spdlog.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>

#include <algorithm>
#include <asio/as_tuple.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <chrono>
#include <deque>
#include <set>
#include <utility>
#include <vector>

#include "core/probe.hpp"
#include "io/frame.hpp"

namespace rme::gateway {

namespace {

constexpr auto kNoThrow = asio::as_tuple(asio::use_awaitable);
constexpr std::size_t kMaxClientFrame =
    sizeof(io::FrameHeader) + io::padded(codec::kClientRecordSize);
// Acks are lost when the ack ring is full or the node stops leading; a client is not kept waiting
// for them.
constexpr auto kLostAckTimeout = std::chrono::seconds(1);
constexpr auto kAcceptRetry = std::chrono::milliseconds(100);
constexpr std::size_t kSendChunk = std::size_t{64} << 10U;
constexpr std::size_t kHeadStart = std::size_t{16} << 10U;
constexpr auto kReportEvery = std::chrono::seconds(5);
// For the WAL, snapshots, peers and event loops, which must not fail for want of a file.
constexpr std::size_t kReservedFiles = 64;

// A command as its ack names it: the session, or 0 for a registration, and the seq.
using CommandKey = std::pair<std::uint64_t, std::uint64_t>;

std::size_t event_bytes(std::span<const engine::Event> events) noexcept {
  return events.size() * sizeof(engine::Event);
}

// A client can come back as soon as it is cut off, so without a limit it could flood the log.
bool due(std::chrono::steady_clock::time_point& next) {
  const auto now = std::chrono::steady_clock::now();
  if (now < next) {
    return false;
  }
  next = now + kReportEvery;
  return true;
}

std::size_t files_for_clients() {
  rlimit files{};
  if (::getrlimit(RLIMIT_NOFILE, &files) != 0) {
    return kReservedFiles;
  }
  return std::max<std::size_t>(files.rlim_cur, 2 * kReservedFiles) - kReservedFiles;
}

// The kernel closes the connection if the client takes nothing or its host is gone. Without this
// it would wait for a quarter of an hour, or for ever if nothing was being sent.
void drop_when_silent(asio::ip::tcp::socket& socket, std::chrono::seconds timeout) {
  const auto set = [&](int level, int name, int value) {
    ::setsockopt(socket.native_handle(), level, name, &value, sizeof value);
  };
  const auto seconds = static_cast<int>(timeout.count());
  set(SOL_SOCKET, SO_KEEPALIVE, 1);
  set(IPPROTO_TCP, TCP_KEEPIDLE, seconds / 3);
  set(IPPROTO_TCP, TCP_KEEPINTVL, seconds / 3);
  set(IPPROTO_TCP, TCP_USER_TIMEOUT, seconds * 1000);
}

// True if nobody had the route before.
template <typename Routes, typename Connection>
bool take_route(Routes& routes, std::set<std::uint64_t>& keys, std::uint64_t key,
                const std::shared_ptr<Connection>& connection) {
  const auto [route, added] = routes.try_emplace(key);
  if (route->second.lock() != connection) {
    route->second = connection;
    keys.insert(key);
  }
  return added;
}

template <typename Routes, typename Connection, typename Dropped>
void drop_routes(Routes& routes, const std::set<std::uint64_t>& keys,
                 const std::shared_ptr<Connection>& connection, Dropped dropped) {
  for (const std::uint64_t key : keys) {
    if (const auto found = routes.find(key);
        found != routes.end() && found->second.lock() == connection) {
      routes.erase(found);
      dropped(key);
    }
  }
}

}  // namespace

// Shared by the connections it goes out on, and counted once for as long as any of them needs it. A
// write under way keeps the bytes a little longer.
struct Gateway::SnapshotFrame {
  SnapshotFrame(const FeedSnapshot& snapshot, std::atomic<std::uint64_t>& unsent)
      : unsent_bytes(unsent) {
    std::vector<std::byte> encoded;
    encode_snapshot(snapshot, encoded);
    bytes = std::make_shared<const std::vector<std::byte>>(std::move(encoded));
    unsent_bytes.fetch_add(bytes->size(), std::memory_order_relaxed);
  }
  SnapshotFrame(const SnapshotFrame&) = delete;
  SnapshotFrame& operator=(const SnapshotFrame&) = delete;
  SnapshotFrame(SnapshotFrame&&) = delete;
  SnapshotFrame& operator=(SnapshotFrame&&) = delete;
  ~SnapshotFrame() { unsent_bytes.fetch_sub(bytes->size(), std::memory_order_relaxed); }

  std::shared_ptr<const std::vector<std::byte>> bytes;
  std::atomic<std::uint64_t>& unsent_bytes;
};

struct Gateway::Connection {
  explicit Connection(asio::ip::tcp::socket s)
      : socket(std::move(s)), wake(socket.get_executor()), caught_up(socket.get_executor()) {}

  [[nodiscard]] std::size_t unsent() const noexcept { return queued.size() + writing.size(); }
  [[nodiscard]] bool idle() const noexcept { return unsent() == 0 && !snapshot; }
  [[nodiscard]] bool owed_much() const noexcept {
    return !closed && (unsent() > kPauseUnsentBytes || snapshot);
  }
  [[nodiscard]] bool behind() const noexcept {
    return snapshot_requested || unsent() > kPauseUnsentBytes || in_flight.size() >= kMaxInFlight;
  }
  // Acks come in the order of their commands, so any skipped here were lost. Not so if a late ack
  // of the session's earlier connection names a command sent again here: then the acks of the ones
  // before it are still to come, and find nothing.
  bool answered(const CommandKey& command) {
    const auto found = std::ranges::find(in_flight, command);
    if (found == in_flight.end()) {
      return false;
    }
    in_flight.erase(in_flight.begin(), found + 1);
    return true;
  }
  // Bytes that have reached the client, ever: the kernel buffers megabytes for one that takes none.
  [[nodiscard]] std::uint64_t taken() {
    int in_kernel = 0;
    ::ioctl(socket.native_handle(), SIOCOUTQ, &in_kernel);  // NOLINT(*-vararg)
    return passed_on - std::min(passed_on, static_cast<std::uint64_t>(in_kernel));
  }
  void begin_sending() {
    sent_since = Clock::now();
    taken_before = taken();
  }
  // Bytes a second since then. Nobody can have taken any of what was only just sent, hence the head
  // start. It is small, or many that take nothing and keep coming back would pass for faster than
  // one on a slow link.
  [[nodiscard]] double speed(Clock::time_point now) {
    const std::chrono::duration<double> time = now - sent_since;
    // The kernel may have accepted bytes that are not counted yet.
    const std::uint64_t since = std::max(taken(), taken_before) - taken_before;
    return static_cast<double>(since + kHeadStart) / (time.count() + 1e-6);
  }
  void close() {
    closed = true;
    asio::error_code ignored;
    socket.close(ignored);
    caught_up.cancel();
  }

  asio::ip::tcp::socket socket;
  asio::steady_timer wake;
  asio::steady_timer caught_up;
  std::deque<CommandKey> in_flight;
  // Until the snapshot is written, so a client has one at a time.
  bool snapshot_requested = false;
  std::shared_ptr<const SnapshotFrame> snapshot;
  std::vector<std::byte> queued;
  std::vector<std::byte> writing;
  // Bytes the kernel has accepted for it, ever.
  std::uint64_t passed_on = 0;
  // Since when it is sent what it is owed now, and what it had taken before.
  Clock::time_point sent_since;
  std::uint64_t taken_before = 0;
  // Keys this connection was routed under; a newer connection may since have taken one over.
  std::set<std::uint64_t> registering;
  std::set<std::uint64_t> sessions;
  bool closed = false;
  // Its replies no longer count.
  bool cut_off = false;
};

// Clients and health checks are refused until start(), when the node has loaded its data.
Gateway::Gateway(const std::string& host, std::uint16_t port, GatewayLimits limits)
    : limits_(limits), acceptor_(io_) {
  if (const std::size_t files = files_for_clients(); files < limits_.clients) {
    spdlog::warn("only {} clients at a time instead of {}: the limit on open files is too low",
                 files, limits_.clients);
    limits_.clients = files;
  }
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
  // ack is dropped, and the client's resend of that seq gets the cached result back. The events
  // count too, because a ring of large acks holds gigabytes. Nothing is copied for an ack that will
  // not be queued: one entry can ask for a thousand copies of a 2.6 MB result.
  return [this](std::uint64_t index, const engine::LentOutcome& outcome) {
    if (outcome.result != engine::SessionResult::kRegistered &&
        live(outcome.client).load(std::memory_order_relaxed) == 0) {
      return;
    }
    const std::size_t bytes = event_bytes(outcome.events);
    if (ring_bytes_.load(std::memory_order_relaxed) + bytes > kMaxUnsentBytes || acks_.full()) {
      dropped_acks_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    ring_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    acks_.try_push(Ack{.index = index,
                       .client = outcome.client,
                       .seq = outcome.seq,
                       .result = outcome.result,
                       .events = {outcome.events.begin(), outcome.events.end()}});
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
  asio::steady_timer retry(io_);
  for (;;) {
    auto [error, socket] = co_await acceptor_.async_accept(kNoThrow);
    if (error == asio::error::operation_aborted) {
      co_return;
    }
    if (error) {
      // Out of files or memory: the client stays in the backlog, and accepting it again at once
      // would fail again.
      if (due(next_accept_report_)) {
        spdlog::error("cannot accept clients: {}", error.message());
      }
      retry.expires_after(kAcceptRetry);
      co_await retry.async_wait(kNoThrow);
      continue;
    }
    if (clients_.load(std::memory_order_relaxed) >= limits_.clients) {
      if (due(next_refusal_report_)) {
        spdlog::warn("refused a client: {} are connected, which is the limit", limits_.clients);
      }
      continue;
    }
    asio::error_code ignored;
    socket.set_option(asio::ip::tcp::no_delay(true), ignored);
    drop_when_silent(socket, limits_.silent_timeout);
    clients_.fetch_add(1, std::memory_order_relaxed);
    auto connection = std::make_shared<Connection>(std::move(socket));
    open_.insert(connection.get());
    asio::co_spawn(io_, write_loop(connection), asio::detached);
    asio::co_spawn(io_, serve(std::move(connection)), asio::detached);
  }
}

asio::awaitable<void> Gateway::serve(std::shared_ptr<Connection> connection) {
  io::FrameDecoder decoder(std::size_t{64} << 10U);
  while (!connection->closed) {
    if (connection->behind()) {
      paused_.fetch_add(1, std::memory_order_relaxed);
      connection->caught_up.expires_after(kLostAckTimeout);
      const auto [caught_up] = co_await connection->caught_up.async_wait(kNoThrow);
      paused_.fetch_sub(1, std::memory_order_relaxed);
      if (!caught_up) {
        connection->in_flight.clear();
      }
      continue;
    }
    if (const std::optional<io::Frame> frame = decoder.next()) {
      on_frame(connection, *frame);
      continue;
    }
    if (decoder.error() != io::FrameError::kNone || decoder.buffered() >= kMaxClientFrame) {
      break;
    }
    const std::span<std::byte> space = decoder.writable();
    auto [error, read] = co_await connection->socket.async_read_some(
        asio::buffer(space.data(), space.size()), kNoThrow);
    if (error) {
      break;
    }
    decoder.commit(read);
  }
  connection->closed = true;
  connection->wake.cancel();
  asio::error_code ignored;
  connection->socket.close(ignored);
  drop_routes(registering_, connection->registering, connection, [](std::uint64_t) {});
  drop_routes(sessions_, connection->sessions, connection, [this](std::uint64_t session) {
    live(session).fetch_sub(1, std::memory_order_relaxed);
  });
  count_routes();
  open_.erase(connection.get());
  clients_.fetch_sub(1, std::memory_order_relaxed);
}

void Gateway::on_frame(const std::shared_ptr<Connection>& connection, const io::Frame& frame) {
  if (frame.type == static_cast<std::uint16_t>(FrameType::kSnapshotRequest)) {
    on_snapshot_request(connection);
  } else if (frame.type == static_cast<std::uint16_t>(FrameType::kSubmit)) {
    on_submit(connection, frame.body);
  } else {
    connection->closed = true;
  }
}

template <typename Encode>
void Gateway::reply(Connection& connection, Encode encode) {
  if (connection.unsent() > kMaxUnsentBytes) {
    cut_off(connection);
    return;
  }
  if (connection.idle()) {
    connection.begin_sending();
  }
  const std::size_t before = connection.queued.size();
  encode(connection.queued);
  unsent_bytes_.fetch_add(connection.queued.size() - before, std::memory_order_relaxed);
  connection.wake.cancel();
  make_room(connection);
}

// Closes the slowest. By size, a client with one large result would go before many that each hold
// less; by age, one on a slow link before those that came after it and take nothing. To pass for
// faster than an honest client, one has to take more than that client does.
void Gateway::make_room(const Connection& served) {
  if (unsent_bytes_.load(std::memory_order_relaxed) <= limits_.unsent_bytes) {
    return;
  }
  // Asked once for each, since that takes a system call.
  std::vector<std::pair<double, Connection*>> owed;
  const Clock::time_point now = Clock::now();
  for (Connection* const each : open_) {
    // The snapshot that the one being served waits for stays, whoever else is closed.
    const bool frees = each->unsent() > kPauseUnsentBytes || each->snapshot != served.snapshot;
    if (each != &served && each->owed_much() && frees) {
      owed.emplace_back(each->speed(now), each);
    }
  }
  std::ranges::sort(owed);
  for (const auto& [speed, slowest] : owed) {
    if (unsent_bytes_.load(std::memory_order_relaxed) <= limits_.unsent_bytes) {
      return;
    }
    cut_off(*slowest);
  }
}

// Its replies are given up at once, though a write under way holds on to them until it ends.
void Gateway::cut_off(Connection& connection) {
  if (due(next_unsent_report_)) {
    spdlog::warn(
        "closed a client with {} bytes of replies it had not taken; all have {}",
        connection.unsent() + (connection.snapshot ? connection.snapshot->bytes->size() : 0),
        unsent_bytes_.load(std::memory_order_relaxed));
  }
  unsent_bytes_.fetch_sub(connection.unsent(), std::memory_order_relaxed);
  connection.cut_off = true;
  connection.queued = std::vector<std::byte>();
  connection.snapshot.reset();
  connection.close();
}

// Before the session's command goes to the core, so the core finds it live once it has applied it.
void Gateway::take_session(const std::shared_ptr<Connection>& connection, std::uint64_t session) {
  if (take_route(sessions_, connection->sessions, session, connection)) {
    live(session).fetch_add(1, std::memory_order_relaxed);
  }
}

void Gateway::count_routes() noexcept {
  routes_.store(registering_.size() + sessions_.size(), std::memory_order_relaxed);
}

void Gateway::on_snapshot_request(const std::shared_ptr<Connection>& connection) {
  connection->snapshot_requested = true;
  want_snapshot_.push_back(connection);
  if (!building_snapshot_) {
    build_snapshot();
  }
}

// For those that want one now. Whoever asks later waits for the next: a subscriber asks because it
// missed messages, and a snapshot from before those would leave it with the same hole.
void Gateway::build_snapshot() {
  std::erase_if(want_snapshot_, [](const std::weak_ptr<Connection>& wants) {
    const std::shared_ptr<Connection> connection = wants.lock();
    return !connection || connection->closed;
  });
  building_snapshot_ = !want_snapshot_.empty();
  if (!building_snapshot_) {
    return;
  }
  node_->request_snapshot(
      [this, waited = std::exchange(want_snapshot_, {})](
          std::uint64_t applied, std::uint64_t next_seq, std::vector<std::byte> image) mutable {
        asio::post(io_, [this, waited = std::move(waited),
                         snapshot = FeedSnapshot{
                             .applied = applied, .next_seq = next_seq, .image = std::move(image)}] {
          send_snapshot(waited, snapshot);
          build_snapshot();
        });
      });
}

void Gateway::send_snapshot(const std::vector<std::weak_ptr<Connection>>& waited,
                            const FeedSnapshot& snapshot) {
  const auto frame = std::make_shared<const SnapshotFrame>(snapshot, unsent_bytes_);
  for (const std::weak_ptr<Connection>& waiting : waited) {
    if (const std::shared_ptr<Connection> connection = waiting.lock();
        connection && !connection->closed) {
      if (connection->idle()) {
        connection->begin_sending();
      }
      connection->snapshot = frame;
      connection->wake.cancel();
      make_room(*connection);
    }
  }
}

void Gateway::on_submit(const std::shared_ptr<Connection>& connection,
                        std::span<const std::byte> body) {
  const std::optional<engine::ClientCommand> command = decode_submit(body);
  if (!command) {
    connection->closed = true;
    return;
  }
  if (const node::NodeStatus status = node_->status(); status.role != consensus::Role::kLeader) {
    reply(*connection, [&](std::vector<std::byte>& out) {
      encode_redirect(Redirect{.leader = status.leader}, out);
    });
    return;
  }
  if (command->client == engine::kRegisterClient) {
    take_route(registering_, connection->registering, command->seq, connection);
  } else {
    take_session(connection, command->client);
  }
  count_routes();
  if (connection->registering.size() + connection->sessions.size() > kMaxSessions) {
    if (due(next_sessions_report_)) {
      spdlog::warn("closed a client that used more than {} sessions", kMaxSessions);
    }
    connection->closed = true;
    return;
  }
  probe::mark_record(probe::kGateway, body);
  connection->in_flight.emplace_back(command->client, command->seq);
  // There is no room for as long as the node cannot commit, which must not keep stop() waiting.
  std::vector<std::byte> record(body.begin(), body.end());
  while (!node_->try_submit(record) && !io_.stopped()) {
    ::sched_yield();
  }
}

void Gateway::drain() {
  // Not a store: the ring could be read before the store is visible, and then a push in between
  // would find a drain already posted and wait for the next one.
  drain_posted_.exchange(false, std::memory_order_acq_rel);
  while (std::optional<Ack> ack = acks_.try_pop()) {
    probe::mark(probe::kAckPop, ack->seq, ack->index, static_cast<std::uint32_t>(ack->client));
    ring_bytes_.fetch_sub(event_bytes(ack->events), std::memory_order_relaxed);
    std::shared_ptr<Connection> connection;
    if (ack->result == engine::SessionResult::kRegistered) {
      if (const auto found = registering_.find(ack->seq); found != registering_.end()) {
        connection = found->second.lock();
        registering_.erase(found);
        if (connection) {
          connection->registering.erase(ack->seq);
          take_session(connection, ack->client);
        }
        count_routes();
      }
    } else if (const auto found = sessions_.find(ack->client); found != sessions_.end()) {
      connection = found->second.lock();
    }
    if (connection && !connection->closed) {
      // Acks that answer nothing in flight are such ones or the earlier connection's. They go out
      // up to half the limit. Two full windows come to 7 MB, since each fill uses up an order, so
      // none is lost to a client that reads; and the earlier connection's cannot close this one.
      const bool registered = ack->result == engine::SessionResult::kRegistered;
      if (!connection->answered({registered ? engine::kRegisterClient : ack->client, ack->seq}) &&
          connection->unsent() > kMaxUnsentBytes / 2) {
        dropped_acks_.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      reply(*connection, [&](std::vector<std::byte>& out) { encode_ack(*ack, out); });
      if (!connection->behind()) {
        connection->caught_up.cancel();
      }
    }
  }
}

asio::awaitable<void> Gateway::write_loop(std::shared_ptr<Connection> connection) {
  while (!connection->closed) {
    const bool acks = !connection->queued.empty();
    if (!acks && !connection->snapshot) {
      connection->wake.expires_at(asio::steady_timer::time_point::max());
      co_await connection->wake.async_wait(kNoThrow);
      continue;
    }
    if (acks) {
      std::swap(connection->queued, connection->writing);
    }
    // cut_off() may drop the snapshot meanwhile.
    const auto snapshot = acks ? nullptr : connection->snapshot->bytes;
    const asio::const_buffer bytes = asio::buffer(acks ? connection->writing : *snapshot);
    connection->begin_sending();
    const std::uint64_t before = connection->passed_on;
    const auto count = [&connection, before](const asio::error_code& failed, std::size_t so_far) {
      connection->passed_on = before + so_far;
      return failed ? 0 : kSendChunk;
    };
    auto [error, written] = co_await asio::async_write(connection->socket, bytes, count, kNoThrow);
    probe::mark(probe::kAckWrite, written);
    connection->passed_on = before + written;
    if (!acks) {
      connection->snapshot.reset();
      connection->snapshot_requested = false;
    }
    if (!connection->cut_off) {
      unsent_bytes_.fetch_sub(connection->writing.size(), std::memory_order_relaxed);
    }
    connection->writing.clear();
    if (connection->writing.capacity() > kPauseUnsentBytes) {
      connection->writing.shrink_to_fit();
    }
    if (error) {
      connection->closed = true;
    }
    connection->caught_up.cancel();
  }
  unsent_bytes_.fetch_sub(connection->queued.size(), std::memory_order_relaxed);
  connection->queued.clear();
  asio::error_code ignored;
  connection->socket.close(ignored);
}

}  // namespace rme::gateway
