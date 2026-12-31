#include "gateway/gateway.hpp"

#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <spdlog/spdlog.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <asio/connect.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "engine/event_words.hpp"
#include "io/frame.hpp"
#include "io/raft_codec.hpp"
#include "testing/command_stream.hpp"
#include "tests/node/cluster.hpp"

namespace rme::gateway {
namespace {

using node::LocalCluster;

// A blocking test client speaking the frame protocol to one gateway.
class Wire {
 public:
  explicit Wire(std::uint16_t port) : Wire() { connect(port); }
  // Has its file, but no connection yet.
  Wire() : socket_(io_, asio::ip::tcp::v4()) {}
  // Leaves little of what it is sent in its own buffer.
  static std::unique_ptr<Wire> slow(std::uint16_t port, int buffer = 4096) {
    auto wire = std::make_unique<Wire>();
    wire->socket_.set_option(asio::socket_base::receive_buffer_size(buffer));
    wire->connect(port);
    return wire;
  }

  void connect(std::uint16_t port) { socket_.connect({asio::ip::make_address("127.0.0.1"), port}); }

  void submit(const codec::ClientRecordBytes& record) {
    std::vector<std::byte> out;
    encode_submit(record, out);
    asio::write(socket_, asio::buffer(out));
  }

  // Returns how many were sent before the connection ended.
  std::uint64_t submit_all(std::span<const codec::ClientRecordBytes> records) {
    std::vector<std::byte> out;
    for (std::uint64_t sent = 0; sent < records.size();) {
      const std::size_t count = std::min<std::size_t>(256, records.size() - sent);
      out.clear();
      for (const codec::ClientRecordBytes& record : records.subspan(sent, count)) {
        encode_submit(record, out);
      }
      asio::error_code error;
      asio::write(socket_, asio::buffer(out), error);
      if (error) {
        return sent;
      }
      sent += count;
    }
    return records.size();
  }

  std::uint64_t open_session(std::uint64_t nonce) {
    submit(codec::encode_register(nonce));
    return next_ack().client;
  }

  void write(std::span<const std::byte> bytes) {
    asio::write(socket_, asio::buffer(bytes.data(), bytes.size()));
  }

  [[nodiscard]] bool answered() const { return socket_.available() != 0; }

  void ask_snapshot() {
    std::vector<std::byte> request;
    io::encode_frame(static_cast<std::uint16_t>(FrameType::kSnapshotRequest), {}, request);
    write(request);
  }

  FeedSnapshot next_snapshot() {
    const auto [type, body] = next_frame();
    EXPECT_EQ(type, static_cast<std::uint16_t>(FrameType::kSnapshot));
    return decode_snapshot(body).value_or(FeedSnapshot{});
  }

  // The gateway has read all that was sent before once this returns, committed or not. Only for a
  // connection that is owed nothing else.
  void await_snapshot() {
    ask_snapshot();
    next_snapshot();
  }

  void hang_up() {
    asio::error_code ignored;
    socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
  }

  [[nodiscard]] std::uint16_t port() const { return socket_.local_endpoint().port(); }

  // As over a link of 0.2 MB a second, until enough() is true.
  template <typename Enough>
  Ack next_ack_slowly(Enough enough) {
    for (;;) {
      if (const std::optional<io::Frame> frame = decoder_.next()) {
        return decode_ack(frame->body).value_or(Ack{});
      }
      const bool slowly = !enough();
      const std::span<std::byte> space = decoder_.writable();
      decoder_.commit(socket_.read_some(asio::buffer(
          space.data(), slowly ? std::min<std::size_t>(space.size(), 1024) : space.size())));
      if (slowly) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
  }

  Ack next_ack() {
    const auto [type, body] = next_frame();
    EXPECT_EQ(type, static_cast<std::uint16_t>(FrameType::kAck));
    return decode_ack(body).value_or(Ack{});
  }

  std::pair<std::uint16_t, std::vector<std::byte>> next_frame() {
    for (;;) {
      if (const std::optional<io::Frame> frame = decoder_.next()) {
        return {frame->type, {frame->body.begin(), frame->body.end()}};
      }
      const std::span<std::byte> space = decoder_.writable();
      decoder_.commit(socket_.read_some(asio::buffer(space.data(), space.size())));
    }
  }

 private:
  asio::io_context io_;
  asio::ip::tcp::socket socket_;
  io::FrameDecoder decoder_;
};

TEST(Gateway, AcksEveryCommandAfterApplyAndReplaysDuplicates) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  Wire wire(cluster.client_port(cluster.leader().value_or(1)));
  wire.submit(codec::encode_register(42));
  const Ack registered = wire.next_ack();
  ASSERT_EQ(registered.result, engine::SessionResult::kRegistered);
  ASSERT_EQ(registered.seq, 42U);
  const std::uint64_t session = registered.client;

  testing::CommandStream stream(3);
  std::vector<codec::ClientRecordBytes> sent;
  for (std::uint64_t seq = 1; seq <= 300; ++seq) {
    sent.push_back(codec::encode(
        engine::ClientCommand{.client = session, .seq = seq, .command = stream.next()}));
    wire.submit(sent.back());
  }
  std::vector<Ack> acks;
  for (std::uint64_t seq = 1; seq <= 300; ++seq) {
    acks.push_back(wire.next_ack());
    EXPECT_EQ(acks.back().seq, seq);
    EXPECT_EQ(acks.back().result, engine::SessionResult::kApplied);
    EXPECT_GT(acks.back().index, registered.index);
  }
  wire.submit(sent[299]);
  const Ack duplicate = wire.next_ack();
  EXPECT_EQ(duplicate.result, engine::SessionResult::kDuplicate);
  EXPECT_EQ(duplicate.events, acks.back().events);
  for (std::uint32_t id = 1; id <= 3; ++id) {
    EXPECT_TRUE(LocalCluster::eventually(
        [&] { return cluster.node(id).status().commit >= acks.back().index; }));
  }
}

TEST(Gateway, FollowerRedirectsToTheLeaderWithoutSubmitting) {
  LocalCluster cluster(3);
  ASSERT_TRUE(LocalCluster::eventually([&] {
    const auto leader = cluster.leader();
    return leader &&
           cluster.node(leader.value_or(1) % 3 + 1).status().leader == leader.value_or(0) &&
           cluster.node(leader.value_or(1)).status().commit != 0;
  }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const std::uint64_t commit = cluster.node(leader).status().commit;
  Wire wire(cluster.client_port(leader % 3 + 1));
  wire.submit(codec::encode_register(1));
  const auto [type, body] = wire.next_frame();
  ASSERT_EQ(type, static_cast<std::uint16_t>(FrameType::kRedirect));
  EXPECT_EQ(decode_redirect(body), Redirect{.leader = leader});
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(cluster.node(leader).status().commit, commit);
}

TEST(Gateway, RefusesClientsUntilItsNodeIsStarted) {
  const io::MemoryDir dir;
  Gateway gateway("127.0.0.1", 0);
  const auto connects = [&] {
    asio::io_context io;
    asio::ip::tcp::socket socket(io);
    asio::error_code error;
    socket.connect({asio::ip::make_address("127.0.0.1"), gateway.port()}, error);
    return !error;
  };
  node::NodeConfig config;
  config.id = consensus::NodeId(1);
  config.data_dir = dir.path();
  config.members = {{.id = config.id, .host = "127.0.0.1", .port = 0}};
  node::Node node(config, gateway.outcome_handler());
  EXPECT_FALSE(connects());
  node.start();
  gateway.start(node);
  EXPECT_TRUE(connects());
  gateway.stop();
  node.stop();
}

// A gateway that drains nothing any more but still has a client, and no core that hands it acks but
// the test.
struct StalledGateway : ::testing::Test {
  StalledGateway() : gateway("127.0.0.1", 0) {
    node::NodeConfig config;
    config.id = consensus::NodeId(1);
    config.data_dir = dir.path();
    config.members = {{.id = config.id, .host = "127.0.0.1", .port = 0}};
    node::Node node(config, gateway.outcome_handler());
    node.start();
    gateway.start(node);
    EXPECT_TRUE(LocalCluster::eventually([&] {
      return node.status().role == consensus::Role::kLeader && node.status().applied > 0;
    }));
    client.emplace(gateway.port());
    session = client->open_session(1);
    gateway.stop();
    node.stop();
  }

  void ack(std::uint64_t to, std::uint64_t seq, const std::vector<engine::Event>& events) {
    gateway.outcome_handler()(
        seq, engine::LentOutcome(to, seq, engine::SessionResult::kApplied, events));
  }

  io::MemoryDir dir;
  Gateway gateway;
  std::optional<Wire> client;
  std::uint64_t session = 0;
};

// The core must keep going instead of spinning on a full ring.
TEST_F(StalledGateway, DropsAcksInsteadOfBlockingTheCore) {
  constexpr std::uint64_t kOutcomes = 4 * Gateway::kMaxInFlight;
  for (std::uint64_t seq = 1; seq <= kOutcomes; ++seq) {
    ack(session, seq, {});
  }
  EXPECT_GT(gateway.dropped_acks(), 0U);
  EXPECT_LT(gateway.dropped_acks(), kOutcomes);
}

// The ring has room for thousands of acks, and one can hold a fill for every order of the book.
TEST_F(StalledGateway, LargeAcksCannotFillTheRing) {
  constexpr std::uint64_t kLarge = 200;
  const std::vector<engine::Event> fills(10'000, engine::Fill{});
  for (std::uint64_t seq = 1; seq <= kLarge; ++seq) {
    ack(session, seq, fills);
  }
  const std::uint64_t dropped = gateway.dropped_acks();
  EXPECT_GE(dropped, kLarge - Gateway::kMaxUnsentBytes / (fills.size() * sizeof(engine::Event)));
  EXPECT_LT(dropped, kLarge);
  ack(session, kLarge + 1, {engine::Accepted{}});
  EXPECT_EQ(gateway.dropped_acks(), dropped);
}

// Every follower applies every command, and none of its clients wait for them.
TEST_F(StalledGateway, QueuesNothingForASessionWithoutAConnection) {
  for (std::uint64_t seq = 1; seq <= 4 * Gateway::kMaxInFlight; ++seq) {
    ack(session + 1, seq, {});
  }
  EXPECT_EQ(gateway.dropped_acks(), 0U);
}

TEST(Gateway, ClosedConnectionsLeaveNoRoutes) {
  const Gateway* gateway = nullptr;
  LocalCluster cluster(1,
                       [&](std::uint32_t, node::Node&, Gateway& started) { gateway = &started; });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  {
    std::vector<std::unique_ptr<Wire>> wires;
    for (std::uint64_t nonce = 1; nonce <= 50; ++nonce) {
      wires.push_back(std::make_unique<Wire>(cluster.client_port(1)));
      wires.back()->submit(codec::encode_register(nonce));
      ASSERT_EQ(wires.back()->next_ack().result, engine::SessionResult::kRegistered);
    }
    EXPECT_EQ(gateway->routes(), 50U);
  }
  EXPECT_TRUE(
      LocalCluster::eventually([&] { return gateway->routes() == 0; }, std::chrono::seconds(5)))
      << gateway->routes();
}

// Enough sessions to share every slot of the table the core reads.
TEST(Gateway, ClosingOtherSessionsConnectionsKeepsASessionsAcks) {
  const Gateway* gateway = nullptr;
  LocalCluster cluster(1,
                       [&](std::uint32_t, node::Node&, Gateway& started) { gateway = &started; });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  Wire wire(cluster.client_port(1));
  const std::uint64_t session = wire.open_session(1);
  constexpr std::uint64_t kOthers = 60'000;
  constexpr std::uint64_t kEach = 4000;
  {
    std::vector<std::unique_ptr<Wire>> others;
    for (std::uint64_t first = 1; first <= kOthers; first += kEach) {
      Wire& other = *others.emplace_back(std::make_unique<Wire>(cluster.client_port(1)));
      std::vector<codec::ClientRecordBytes> records;
      for (std::uint64_t id = first; id < first + kEach; ++id) {
        records.push_back(codec::encode(
            engine::ClientCommand{.client = id, .seq = 1, .command = engine::Cancel{OrderId(1)}}));
      }
      other.submit_all(records);
      for (std::size_t i = 0; i < records.size(); ++i) {
        other.next_ack();
      }
    }
    EXPECT_EQ(gateway->routes(), kOthers + 1);
  }
  ASSERT_TRUE(LocalCluster::eventually([&] { return gateway->routes() == 1; }));
  wire.submit(codec::encode(
      engine::ClientCommand{.client = session, .seq = 1, .command = engine::Cancel{OrderId(1)}}));
  EXPECT_EQ(wire.next_ack().result, engine::SessionResult::kApplied);
}

TEST(Gateway, QueuesNothingForASessionWhoseConnectionClosed) {
  const io::MemoryDir dir;
  Gateway gateway("127.0.0.1", 0);
  node::NodeConfig config;
  config.id = consensus::NodeId(1);
  config.data_dir = dir.path();
  config.members = {{.id = config.id, .host = "127.0.0.1", .port = 0}};
  node::Node node(config, gateway.outcome_handler());
  node.start();
  gateway.start(node);
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return node.status().role == consensus::Role::kLeader && node.status().applied > 0; }));
  std::uint64_t session = 0;
  {
    Wire old(gateway.port());
    session = old.open_session(1);
    Wire wire(gateway.port());
    wire.submit(codec::encode(
        engine::ClientCommand{.client = session, .seq = 1, .command = engine::Cancel{OrderId(1)}}));
    wire.next_ack();
  }
  ASSERT_TRUE(LocalCluster::eventually([&] { return gateway.routes() == 0; }));
  gateway.stop();
  node.stop();
  for (std::uint64_t seq = 1; seq <= 4 * Gateway::kMaxInFlight; ++seq) {
    gateway.outcome_handler()(
        seq, engine::LentOutcome(session, seq, engine::SessionResult::kApplied, {}));
  }
  EXPECT_EQ(gateway.dropped_acks(), 0U);
}

TEST(Gateway, RegistrationThatNeverCommitsIsFreedWithItsConnection) {
  std::array<const Gateway*, 3> gateways{};
  node::NodeConfig config;
  config.raft.check_quorum = false;
  config.raft.election_ticks = 100;
  LocalCluster cluster(
      3, [&](std::uint32_t id, node::Node&, Gateway& started) { gateways.at(id - 1) = &started; },
      config);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  cluster.stop(leader % 3 + 1);
  cluster.stop((leader + 1) % 3 + 1);
  const Gateway& gateway = *gateways.at(leader - 1);
  {
    Wire wire(cluster.client_port(leader));
    wire.submit(codec::encode_register(1));
    ASSERT_TRUE(LocalCluster::eventually([&] { return gateway.routes() == 1; }));
  }
  EXPECT_TRUE(
      LocalCluster::eventually([&] { return gateway.routes() == 0; }, std::chrono::seconds(5)))
      << gateway.routes();
}

TEST(Gateway, ClosingTheOldConnectionKeepsAMovedSessionsRoute) {
  const Gateway* gateway = nullptr;
  LocalCluster cluster(1,
                       [&](std::uint32_t, node::Node&, Gateway& started) { gateway = &started; });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  auto old = std::make_unique<Wire>(cluster.client_port(1));
  old->submit(codec::encode_register(1));
  const std::uint64_t moved = old->next_ack().client;
  old->submit(codec::encode_register(2));
  old->next_ack();
  Wire wire(cluster.client_port(1));
  const auto submit = [&](std::uint64_t seq) {
    wire.submit(codec::encode(
        engine::ClientCommand{.client = moved, .seq = seq, .command = engine::Cancel{OrderId(1)}}));
  };
  submit(1);
  EXPECT_EQ(wire.next_ack().seq, 1U);
  EXPECT_EQ(gateway->routes(), 2U);
  old.reset();
  ASSERT_TRUE(
      LocalCluster::eventually([&] { return gateway->routes() < 2; }, std::chrono::seconds(5)));
  ASSERT_EQ(gateway->routes(), 1U);
  submit(2);
  EXPECT_EQ(wire.next_ack().seq, 2U);
}

codec::ClientRecordBytes command(std::uint64_t session, std::uint64_t seq,
                                 const engine::Command& body) {
  return codec::encode(engine::ClientCommand{.client = session, .seq = seq, .command = body});
}

// Sells of one lot each, with ids from first_id on. Waiting for each ack before the next order
// would cost a sync apiece.
void rest_orders(Wire& wire, std::uint64_t session, std::uint64_t first_seq, std::uint64_t first_id,
                 std::uint64_t count) {
  constexpr std::uint64_t kBatch = 1000;
  for (std::uint64_t from = 0; from < count; from += kBatch) {
    const std::uint64_t to = std::min(from + kBatch, count);
    std::vector<codec::ClientRecordBytes> batch;
    for (std::uint64_t i = from; i < to; ++i) {
      batch.push_back(
          command(session, first_seq + i,
                  engine::LimitOrder{OrderId(first_id + i), Side::kSell, Price(100), Qty(1)}));
    }
    ASSERT_EQ(wire.submit_all(batch), batch.size());
    for (std::uint64_t i = from; i < to; ++i) {
      ASSERT_EQ(wire.next_ack().seq, first_seq + i);
    }
  }
}

// Cancels of an unknown order: each is acked with one event, so every ack has the same size.
std::vector<codec::ClientRecordBytes> cancels(std::uint64_t session, std::uint64_t count) {
  std::vector<codec::ClientRecordBytes> records;
  records.reserve(count);
  for (std::uint64_t seq = 1; seq <= count; ++seq) {
    records.push_back(command(session, seq, engine::Cancel{OrderId(1)}));
  }
  return records;
}

std::size_t cancel_ack_size() {
  std::vector<std::byte> out;
  encode_ack(Ack{.events = {engine::Rejected{}}}, out);
  return out.size();
}

// More acks than both kernel socket buffers hold, so the rest waits in the gateway or is not asked
// for yet.
constexpr std::uint64_t kFlood = 150'000;

// Reads acks on its own thread, so that a test can wait for one with a limit. Hang up the wire
// first.
class Reader {
 public:
  explicit Reader(Wire& wire) : thread_([this, &wire] { run(wire); }) {}

  // How many commands were answered, each counted once.
  [[nodiscard]] std::size_t answered() {
    const std::scoped_lock lock(mutex_);
    return answered_.size();
  }
  [[nodiscard]] std::size_t answered(std::uint64_t client) {
    const std::scoped_lock lock(mutex_);
    return static_cast<std::size_t>(
        std::ranges::count(answered_, client, &std::pair<std::uint64_t, std::uint64_t>::first));
  }

 private:
  void run(Wire& wire) {
    try {
      for (;;) {
        const Ack ack = wire.next_ack();
        const std::scoped_lock lock(mutex_);
        answered_.emplace(ack.client, ack.seq);
      }
    } catch (const std::system_error&) {
      return;
    }
  }

  std::mutex mutex_;
  std::set<std::pair<std::uint64_t, std::uint64_t>> answered_;
  std::jthread thread_;
};

struct GatewayBacklog : ::testing::Test {
  GatewayBacklog()
      : cluster(
            1,
            [this](std::uint32_t, node::Node& node, Gateway& started) {
              gateway = &started;
              node.on_entry([this](const consensus::Entry& entry, std::uint64_t) {
                applied.fetch_add(entry.data.size() / codec::kClientRecordSize);
              });
              node.before_sync([this] {
                if (disk_held.load()) {
                  waiting.store(true);
                  disk_held.wait(true);
                  waiting.store(false);
                }
              });
            },
            roomy()) {
    EXPECT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  }
  void TearDown() override { release_disk(); }

  void release_disk() {
    disk_held.store(false);
    disk_held.notify_all();
  }

  // The gateway has passed on every ack of what was applied before.
  void await_acks() const { Wire(cluster.client_port(1)).await_snapshot(); }

  // Sells for kHeld market orders of kFills each.
  void fill_book() const {
    Wire maker(cluster.client_port(1));
    const std::uint64_t session = maker.open_session(999'999);
    std::vector<codec::ClientRecordBytes> orders;
    for (std::uint64_t seq = 1; seq <= kFills * kHeld; ++seq) {
      orders.push_back(
          command(session, seq, engine::LimitOrder{OrderId(seq), Side::kSell, Price(100), Qty(1)}));
    }
    Reader reader(maker);
    EXPECT_EQ(maker.submit_all(orders), orders.size());
    EXPECT_TRUE(LocalCluster::eventually([&] { return reader.answered() == orders.size(); }));
    maker.hang_up();
  }

  static codec::ClientRecordBytes buy(std::uint64_t session, std::uint64_t seq, std::uint64_t id) {
    return command(session, seq,
                   engine::MarketOrder{OrderId(1'000'000 + id), Side::kBuy, Qty(kFills)});
  }

  // While the disk is held nothing commits, and a core that keeps up makes an entry of each
  // command. It takes 1,000 beyond what waits in its ring; the disk's queue would block it at
  // 1,024.
  static node::NodeConfig roomy() {
    node::NodeConfig config;
    config.raft.max_uncommitted_entries = 1000;
    return config;
  }

  // What a node with a held disk surely takes in: the ring to its core has 8,192 slots.
  static constexpr std::uint64_t kHeld = 8000;
  static constexpr std::uint64_t kFills = 3;
  const Gateway* gateway = nullptr;
  std::atomic<std::uint64_t> applied{0};
  std::atomic<bool> disk_held{false};
  std::atomic<bool> waiting{false};
  LocalCluster cluster;
};

TEST_F(GatewayBacklog, StaysBoundedForAClientThatNeverReads) {
  auto deaf = std::make_unique<Wire>(cluster.client_port(1));
  const std::vector<codec::ClientRecordBytes> flood = cancels(deaf->open_session(1), kFlood);
  std::atomic<bool> all_sent{false};
  std::jthread sender([&] { all_sent.store(deaf->submit_all(flood) == kFlood); });
  EXPECT_TRUE(LocalCluster::eventually([&] {
    return all_sent.load() ||
           (gateway->paused() == 1 && gateway->unsent_bytes() > Gateway::kPauseUnsentBytes);
  }));
  // Acks come in log order, so with the last of these the flood's own are all in.
  Wire other(cluster.client_port(1));
  const std::uint64_t session = other.open_session(2);
  for (std::uint64_t seq = 1; seq <= 100; ++seq) {
    other.submit(command(session, seq, engine::Cancel{OrderId(1)}));
    EXPECT_EQ(other.next_ack().result, engine::SessionResult::kApplied);
  }
  EXPECT_LE(gateway->unsent_bytes(),
            Gateway::kPauseUnsentBytes + (Gateway::kMaxInFlight + 1) * cancel_ack_size());
  deaf->hang_up();
  sender.join();
  deaf.reset();
  EXPECT_TRUE(LocalCluster::eventually([&] { return gateway->unsent_bytes() == 0; }));
}

TEST_F(GatewayBacklog, LosesNoAckOfASlowClientThatCatchesUp) {
  Wire slow(cluster.client_port(1));
  const std::vector<codec::ClientRecordBytes> flood = cancels(slow.open_session(1), kFlood);
  const std::jthread sender([&] { EXPECT_EQ(slow.submit_all(flood), kFlood); });
  EXPECT_TRUE(LocalCluster::eventually([&] {
    return gateway->paused() == 1 && gateway->unsent_bytes() > Gateway::kPauseUnsentBytes;
  }));
  std::uint64_t in_order = 0;
  for (std::uint64_t seq = 1; seq <= kFlood; ++seq) {
    const Ack ack = slow.next_ack();
    in_order += ack.seq == seq && ack.result == engine::SessionResult::kApplied ? 1U : 0U;
  }
  EXPECT_EQ(in_order, kFlood);
  EXPECT_EQ(gateway->dropped_acks(), 0U);
}

// One ack can carry thousands of fills, and resending its command asks for all of them again.
TEST_F(GatewayBacklog, DisconnectsAClientWhoseFewCommandsOweTooMuch) {
  constexpr std::uint64_t kMakers = 10'000;
  constexpr std::uint64_t kResends = 200;
  Wire maker(cluster.client_port(1));
  const std::uint64_t makers = maker.open_session(1);
  ASSERT_NO_FATAL_FAILURE(rest_orders(maker, makers, 1, 1, kMakers));
  Wire greedy(cluster.client_port(1));
  const std::uint64_t session = greedy.open_session(2);
  const codec::ClientRecordBytes sweep =
      command(session, 1, engine::MarketOrder{OrderId(kMakers + 1), Side::kBuy, Qty(kMakers)});
  greedy.submit_all(std::vector<codec::ClientRecordBytes>(kResends, sweep));
  EXPECT_TRUE(LocalCluster::eventually(
      [&] { return gateway->routes() == 1 && gateway->unsent_bytes() == 0; }));

  // The acks still owed to the old connection follow the session, but must not cost it the new one.
  Wire again(cluster.client_port(1));
  again.submit(sweep);
  const Ack ack = again.next_ack();
  EXPECT_EQ(ack.result, engine::SessionResult::kDuplicate);
  EXPECT_GE(ack.events.size(), kMakers);
  again.submit(command(session, 2, engine::Cancel{OrderId(1)}));
  while (again.next_ack().seq != 2) {
  }
}

// One command of the second session is in the pipeline when the client reconnects. It sends many
// commands of the first and then that one, whose late ack comes before the acks of all the others.
TEST_F(GatewayBacklog, ReconnectLosesNoAckOfAnotherSession) {
  fill_book();
  auto old = std::make_unique<Wire>(cluster.client_port(1));
  const std::uint64_t busy = old->open_session(1);
  const std::uint64_t other = old->open_session(2);
  const codec::ClientRecordBytes late = command(other, 1, engine::Cancel{OrderId(1)});
  disk_held.store(true);
  old->submit(late);
  EXPECT_TRUE(LocalCluster::eventually([&] { return waiting.load(); }));
  old.reset();
  EXPECT_TRUE(LocalCluster::eventually([&] { return gateway->routes() == 0; }));

  Wire wire(cluster.client_port(1));
  std::vector<codec::ClientRecordBytes> window;
  for (std::uint64_t seq = 1; seq < kHeld; ++seq) {
    window.push_back(buy(busy, seq, seq));
  }
  window.push_back(late);
  EXPECT_EQ(wire.submit_all(window), window.size());
  wire.await_snapshot();
  release_disk();
  Reader reader(wire);
  EXPECT_TRUE(LocalCluster::eventually([&] { return reader.answered() == window.size(); },
                                       std::chrono::seconds(20)))
      << reader.answered() << " of " << window.size() << " answered";
  EXPECT_EQ(gateway->dropped_acks(), 0U);
  wire.hang_up();
}

// Many sessions with one command each, as behind a proxy. Most were answered, but the client has
// not read that; the rest are in the pipeline when it reconnects and sends all of them again.
TEST_F(GatewayBacklog, ReconnectLosesNoAckOfManySessions) {
  constexpr std::uint64_t kSessions = kHeld;
  constexpr std::uint64_t kAnswered = kSessions - 1000;
  fill_book();
  auto old = std::make_unique<Wire>(cluster.client_port(1));
  std::vector<codec::ClientRecordBytes> window;
  std::vector<codec::ClientRecordBytes> registrations;
  for (std::uint64_t nonce = 1; nonce <= kSessions; ++nonce) {
    registrations.push_back(codec::encode_register(nonce));
  }
  EXPECT_EQ(old->submit_all(registrations), kSessions);
  for (std::uint64_t nonce = 1; nonce <= kSessions; ++nonce) {
    const Ack ack = old->next_ack();
    ASSERT_EQ(ack.seq, nonce);
    window.push_back(buy(ack.client, 1, nonce));
  }
  EXPECT_EQ(old->submit_all(std::span(window).first(kAnswered)), kAnswered);
  // The maker's registration and orders, then this client's.
  constexpr std::uint64_t kThrough = 1 + kFills * kHeld + kSessions + kAnswered;
  EXPECT_TRUE(LocalCluster::eventually([&] { return applied.load() == kThrough; }));
  disk_held.store(true);
  EXPECT_EQ(old->submit_all(std::span(window).subspan(kAnswered)), kSessions - kAnswered);
  EXPECT_TRUE(LocalCluster::eventually([&] { return waiting.load(); }));
  old.reset();
  EXPECT_TRUE(LocalCluster::eventually([&] { return gateway->routes() == 0; }));

  Wire wire(cluster.client_port(1));
  EXPECT_EQ(wire.submit_all(window), kSessions);
  wire.await_snapshot();
  release_disk();
  Reader reader(wire);
  EXPECT_TRUE(LocalCluster::eventually([&] { return reader.answered() == kSessions; },
                                       std::chrono::seconds(20)))
      << reader.answered() << " of " << kSessions << " answered";
  EXPECT_EQ(gateway->dropped_acks(), 0U);
  wire.hang_up();
}

// Other connections take a session over and get the acks this one waits for, until it waits for a
// full window of them.
TEST_F(GatewayBacklog, GoesOnAfterLostAcks) {
  constexpr std::uint64_t kMore = 50'000;
  Wire wire(cluster.client_port(1));
  const std::uint64_t taken = wire.open_session(1);
  const std::uint64_t kept = wire.open_session(2);
  const std::vector<codec::ClientRecordBytes> lost = cancels(taken, Gateway::kMaxInFlight);
  std::uint64_t through = 2;
  for (std::uint64_t from = 0; from < lost.size(); from += kHeld) {
    const auto part = std::span(lost).subspan(from).first(std::min(kHeld, lost.size() - from));
    const bool full = from + part.size() == lost.size();
    disk_held.store(true);
    EXPECT_EQ(wire.submit_all(part), part.size());
    if (full) {
      EXPECT_TRUE(LocalCluster::eventually([&] { return gateway->paused() == 1; }));
    } else {
      wire.await_snapshot();
    }
    Wire thief(cluster.client_port(1));
    thief.submit(lost.front());
    thief.await_snapshot();
    release_disk();
    through += part.size() + 1;
    EXPECT_TRUE(LocalCluster::eventually([&] { return applied.load() == through; }));
    await_acks();
  }
  Reader reader(wire);
  const std::vector<codec::ClientRecordBytes> more = cancels(kept, kMore);
  const std::jthread sender([&] { wire.submit_all(more); });
  // A few acks for the other session may have come before the disk was held.
  EXPECT_TRUE(LocalCluster::eventually([&] { return reader.answered(kept) == kMore; },
                                       std::chrono::seconds(60)))
      << reader.answered(kept);
  wire.hang_up();
}

TEST_F(GatewayBacklog, GoesOnAfterASnapshot) {
  Wire wire(cluster.client_port(1));
  const std::uint64_t session = wire.open_session(1);
  wire.await_snapshot();
  Reader reader(wire);
  wire.submit(command(session, 1, engine::Cancel{OrderId(1)}));
  EXPECT_TRUE(
      LocalCluster::eventually([&] { return reader.answered() == 1; }, std::chrono::seconds(20)));
  wire.hang_up();
}

TEST(Gateway, StopsWhileTheNodeHasNoRoomForCommands) {
  std::atomic<bool> held{false};
  Gateway* gateway = nullptr;
  node::NodeConfig config;
  // One entry waits for the disk, and all commands after it wait for that one.
  config.raft.max_uncommitted_entries = 1;
  LocalCluster cluster(
      1,
      [&](std::uint32_t, node::Node& node, Gateway& started) {
        gateway = &started;
        node.before_sync([&] { held.wait(true); });
      },
      config);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  Wire wire(cluster.client_port(1));
  Wire other(cluster.client_port(1));
  const std::vector<codec::ClientRecordBytes> flood = cancels(wire.open_session(1), 12'000);
  held.store(true);
  EXPECT_EQ(wire.submit_all(flood), flood.size());
  // The gateway answers nobody once it waits for room.
  const auto answers = [&] {
    other.ask_snapshot();
    if (!LocalCluster::eventually([&] { return other.answered(); }, std::chrono::seconds(1))) {
      return false;
    }
    other.next_snapshot();
    return true;
  };
  EXPECT_TRUE(LocalCluster::eventually([&] { return !answers(); }));
  const std::future<void> stopped = std::async(std::launch::async, [&] { gateway->stop(); });
  EXPECT_EQ(stopped.wait_for(std::chrono::seconds(20)), std::future_status::ready);
  held.store(false);
  held.notify_all();
}

// A leader that loses its place never answers what it had taken, and the client has to hear where
// to go instead.
TEST(Gateway, UnansweredCommandsDoNotKeepAClientFromItsRedirect) {
  std::array<const Gateway*, 3> gateways{};
  node::NodeConfig config;
  config.raft.max_uncommitted_entries = Gateway::kMaxInFlight + 1;
  LocalCluster cluster(
      3, [&](std::uint32_t id, node::Node&, Gateway& started) { gateways.at(id - 1) = &started; },
      config);
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t leader = cluster.leader().value_or(1);
  const Gateway& gateway = *gateways.at(leader - 1);
  Wire wire(cluster.client_port(leader));
  const std::vector<codec::ClientRecordBytes> records =
      cancels(wire.open_session(1), Gateway::kMaxInFlight);
  cluster.stop(leader % 3 + 1);
  cluster.stop((leader + 1) % 3 + 1);
  wire.submit_all(records);
  EXPECT_TRUE(LocalCluster::eventually([&] { return gateway.paused() == 1; }));
  EXPECT_TRUE(LocalCluster::eventually([&] {
    return cluster.node(leader).status().role != consensus::Role::kLeader && gateway.paused() == 0;
  }));
  wire.submit(records.back());
  EXPECT_EQ(wire.next_frame().first, static_cast<std::uint16_t>(FrameType::kRedirect));
}

// Every command is a write of its own, so the hung disk soon has no room for the next one. The
// leader has to notice all the same that another took over, or its clients wait for the disk.
TEST(Gateway, RedirectsWhileTheLeadersDiskHangsUnderLoad) {
  std::array<std::atomic<bool>, 3> held{};
  LocalCluster cluster(3, [&](std::uint32_t id, node::Node& node, Gateway&) {
    node.before_sync([&disk = held.at(id - 1)] { disk.wait(true); });
  });
  ASSERT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  const std::uint32_t stalled = cluster.leader().value_or(1);
  Wire wire(cluster.client_port(stalled));
  const std::uint64_t session = wire.open_session(1);
  auto& disk = held.at(stalled - 1);
  disk.store(true);
  std::atomic<bool> redirected{false};
  const std::jthread reads([&] {
    try {
      while (wire.next_frame().first != static_cast<std::uint16_t>(FrameType::kRedirect)) {
      }
      redirected.store(true);
    } catch (const std::system_error&) {
      return;
    }
  });
  // Fewer than the node's ring of commands takes, so that none is left to block the gateway.
  for (std::uint64_t seq = 1; !redirected && seq <= 8000; ++seq) {
    wire.submit(command(session, seq, engine::Cancel{OrderId(1)}));
    std::this_thread::sleep_for(std::chrono::microseconds(seq <= 6000 ? 100 : 10'000));
  }
  EXPECT_TRUE(redirected);
  EXPECT_NE(cluster.node(stalled).status().role, consensus::Role::kLeader);
  const auto other = [&] {
    const std::optional<std::uint32_t> leader = cluster.leader();
    return leader && *leader != stalled;
  };
  EXPECT_TRUE(LocalCluster::eventually(other, std::chrono::seconds(20)));
  if (other()) {
    Wire served(cluster.client_port(cluster.leader().value_or(1)));
    EXPECT_NE(served.open_session(2), 0U);
  }
  disk.store(false);
  disk.notify_all();
  wire.hang_up();
}

TEST_F(GatewayBacklog, ClosesAConnectionThatAnnouncesAFrameNoClientSends) {
  Wire wire(cluster.client_port(1));
  std::vector<std::byte> frame;
  io::encode_frame(static_cast<std::uint16_t>(FrameType::kSubmit),
                   std::vector<std::byte>(std::size_t{1} << 20U), frame);
  frame.resize(4096);
  wire.write(frame);
  EXPECT_THROW(wire.next_frame(), std::system_error);
}

// One node and its gateway, with limits a test can reach.
struct Limited {
  explicit Limited(GatewayLimits limits) : gateway("127.0.0.1", 0, limits) {
    node::NodeConfig config;
    config.id = consensus::NodeId(1);
    config.data_dir = dir.path();
    config.members = {{.id = config.id, .host = "127.0.0.1", .port = 0}};
    node = std::make_unique<node::Node>(config, gateway.outcome_handler());
    node->on_entry([this](const consensus::Entry& entry, std::uint64_t) {
      applied.fetch_add(entry.data.size() / codec::kClientRecordSize);
    });
    node->start();
    gateway.start(*node);
    EXPECT_TRUE(LocalCluster::eventually([&] {
      return node->status().role == consensus::Role::kLeader && node->status().applied > 0;
    }));
  }
  Limited(const Limited&) = delete;
  Limited& operator=(const Limited&) = delete;
  Limited(Limited&&) = delete;
  Limited& operator=(Limited&&) = delete;
  ~Limited() {
    gateway.stop();
    node->stop();
  }

  io::MemoryDir dir;
  std::atomic<std::uint64_t> applied{0};
  Gateway gateway;
  std::unique_ptr<node::Node> node;
};

bool answers(Wire& wire, std::uint64_t session, std::uint64_t seq) {
  wire.submit(command(session, seq, engine::Cancel{OrderId(1)}));
  return wire.next_ack().seq == seq;
}

TEST(GatewayLimits, RefusesOneClientTooManyAndKeepsTheOthers) {
  Limited limited(GatewayLimits{.clients = 2});
  const std::uint16_t port = limited.gateway.port();
  Wire first(port);
  auto second = std::make_unique<Wire>(port);
  const std::uint64_t one = first.open_session(1);
  const std::uint64_t two = second->open_session(2);
  for (int i = 0; i < 10; ++i) {
    Wire refused(port);
    EXPECT_THROW(refused.next_frame(), std::system_error);
  }
  EXPECT_TRUE(answers(first, one, 1));
  EXPECT_TRUE(answers(*second, two, 1));

  // Its client is gone, so its place is free for the next.
  second.reset();
  ASSERT_TRUE(LocalCluster::eventually([&] { return limited.gateway.clients() == 1; }));
  Wire back(port);
  back.submit(command(two, 1, engine::Cancel{OrderId(1)}));
  EXPECT_EQ(back.next_ack().result, engine::SessionResult::kDuplicate);
  EXPECT_TRUE(answers(first, one, 2));
}

TEST(GatewayLimits, ClosesAConnectionThatNamesTooManySessions) {
  Limited limited(GatewayLimits{});
  Wire honest(limited.gateway.port());
  const std::uint64_t session = honest.open_session(1);
  Wire greedy(limited.gateway.port());
  std::vector<codec::ClientRecordBytes> records;
  for (std::uint64_t id = 1; id <= Gateway::kMaxSessions; ++id) {
    records.push_back(command(1'000'000 + id, 1, engine::Cancel{OrderId(1)}));
  }
  EXPECT_EQ(greedy.submit_all(records), records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    greedy.next_ack();
  }
  EXPECT_EQ(limited.gateway.routes(), Gateway::kMaxSessions + 1);
  greedy.submit(records.front());
  EXPECT_EQ(greedy.next_ack().seq, 1U);
  greedy.submit(codec::encode_register(2));
  EXPECT_THROW(greedy.next_frame(), std::system_error);
  EXPECT_TRUE(LocalCluster::eventually([&] { return limited.gateway.routes() == 1; }));
  EXPECT_TRUE(answers(honest, session, 1));
}

// Each is owed less than would close its connection, but together they pass the limit.
TEST(GatewayLimits, BoundsTheRepliesThatAllClientsLeaveUnread) {
  constexpr std::uint64_t kMakers = 10'000;
  constexpr std::uint64_t kResends = 28;
  constexpr std::size_t kDeaf = 6;
  constexpr std::size_t kAckBytes = kMakers * sizeof(engine::Event);
  constexpr std::size_t kUnsent = std::size_t{12} << 20U;
  Limited limited(GatewayLimits{.unsent_bytes = kUnsent});
  const Gateway& gateway = limited.gateway;
  Wire honest(gateway.port());
  const std::uint64_t session = honest.open_session(1);
  ASSERT_NO_FATAL_FAILURE(rest_orders(honest, session, 1, 1, kMakers));
  std::vector<std::unique_ptr<Wire>> deaf;
  deaf.push_back(std::make_unique<Wire>(gateway.port()));
  const codec::ClientRecordBytes sweep =
      command(deaf.back()->open_session(2), 1,
              engine::MarketOrder{OrderId(kMakers + 1), Side::kBuy, Qty(kMakers)});
  std::uint64_t seq = kMakers;
  std::uint64_t most = 0;
  // The makers and two registrations. An ack leaves before its command is counted, so the counter
  // itself may still be behind here.
  std::uint64_t applied = kMakers + 2;
  while (deaf.size() <= kDeaf) {
    deaf.back()->submit_all(std::vector<codec::ClientRecordBytes>(kResends, sweep));
    applied += kResends;
    ASSERT_TRUE(LocalCluster::eventually([&] { return limited.applied.load() >= applied; }));
    // With the ack of this, those of all the resends have been through the gateway.
    ASSERT_TRUE(answers(honest, session, ++seq));
    ++applied;
    most = std::max(most, gateway.unsent_bytes());
    deaf.push_back(std::make_unique<Wire>(gateway.port()));
  }
  EXPECT_GT(most, kUnsent / 2);
  EXPECT_LE(most, kUnsent + kAckBytes + (kDeaf + 1) * Gateway::kPauseUnsentBytes);
}

// Rests orders and has one session sweep them all, so that a connection can ask for that large
// result again. The ack goes to the last connection to use the session, so clients that ask at the
// same time need one each.
codec::ClientRecordBytes large_result(Wire& wire, std::uint64_t maker, std::uint64_t& seq,
                                      std::uint64_t orders) {
  const std::uint64_t first = 1'000'000 * (seq + 1);
  rest_orders(wire, maker, seq + 1, first, orders);
  seq += orders;
  const std::uint64_t taker = wire.open_session(1'000'000 + seq);
  const codec::ClientRecordBytes sweep =
      command(taker, 1,
              engine::MarketOrder{OrderId(first + orders), Side::kBuy,
                                  Qty(static_cast<std::int64_t>(orders))});
  wire.submit(sweep);
  EXPECT_GT(wire.next_ack().events.size(), orders);
  return sweep;
}

// Clients that ask for a large result several times and take next to none of it.
class Hoarders {
 public:
  Hoarders(const Limited& limited, codec::ClientRecordBytes ask) : limited_(&limited), ask_(ask) {}

  // One request after the other, so that the kernel has taken what it takes of the first before the
  // second counts. A client that is owed too much already is not read, and its next does not come
  // through. Returns what the gateway then holds.
  std::uint64_t add(std::size_t times) {
    wires_.push_back(Wire::slow(limited_->gateway.port()));
    std::uint64_t held = 0;
    for (std::size_t asked = 0; asked < times; ++asked) {
      const std::uint64_t applied = limited_->applied.load();
      wires_.back()->submit_all(std::span(&ask_, 1));
      LocalCluster::eventually([&] { return limited_->applied.load() > applied; },
                               std::chrono::seconds(1));
      for (int same = 0; same < 3;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const std::uint64_t now = limited_->gateway.unsent_bytes();
        same = now == held ? same + 1 : 0;
        held = now;
      }
    }
    return held;
  }

 private:
  const Limited* limited_;
  codec::ClientRecordBytes ask_;
  std::vector<std::unique_ptr<Wire>> wires_;
};

TEST(GatewayLimits, AClientThatReadsGetsALargeResultWhileOthersHoldTheLimit) {
  constexpr std::uint64_t kOrders = 40'000;
  constexpr std::size_t kResult = kOrders * sizeof(engine::EventWords);
  constexpr std::size_t kUnsent = std::size_t{8} << 20U;
  const Limited limited(GatewayLimits{.unsent_bytes = kUnsent});
  Wire honest(limited.gateway.port());
  const std::uint64_t maker = honest.open_session(1);
  std::uint64_t seq = 0;
  const codec::ClientRecordBytes large = large_result(honest, maker, seq, kOrders);
  auto hoarders = std::make_unique<Hoarders>(limited, large_result(honest, maker, seq, kOrders));
  for (int round = 0; round < 5; ++round) {
    // The kernel takes the first result of each, and the gateway keeps the second.
    std::uint64_t held = 0;
    for (int added = 0; added < 40 && held + kResult <= kUnsent; ++added) {
      held = hoarders->add(2);
    }
    ASSERT_GT(held + kResult, kUnsent);
    honest.submit(large);
    EXPECT_GT(honest.next_ack().events.size(), kOrders);
  }
  hoarders.reset();
  EXPECT_TRUE(LocalCluster::eventually([&] { return limited.gateway.unsent_bytes() == 0; }));
}

// It is owed as much as any of them, and for longer, but it is the only one that takes any.
TEST(GatewayLimits, AClientOnASlowLinkOutlastsThoseThatTakeNothing) {
  constexpr std::uint64_t kOrders = 40'000;
  constexpr int kAsked = 4;
  // Room for several of the others beside it. A new one counts as fast at first, so with room for
  // only one or two the client could be the slowest there is.
  constexpr std::size_t kUnsent = std::size_t{16} << 20U;
  const Limited limited(GatewayLimits{.unsent_bytes = kUnsent});
  Wire maker(limited.gateway.port());
  const std::uint64_t session = maker.open_session(1);
  std::uint64_t seq = 0;
  const codec::ClientRecordBytes large = large_result(maker, session, seq, kOrders);
  const codec::ClientRecordBytes others_ask = large_result(maker, session, seq, kOrders);
  const std::unique_ptr<Wire> slow = Wire::slow(limited.gateway.port(), 65'536);
  // More than the kernel takes, so that the gateway holds some of it all along.
  slow->submit_all(std::vector<codec::ClientRecordBytes>(kAsked, large));
  ASSERT_TRUE(LocalCluster::eventually(
      [&] { return limited.gateway.unsent_bytes() > Gateway::kPauseUnsentBytes; }));
  std::atomic<int> added{0};
  const std::jthread others([&](const std::stop_token& stop) {
    Hoarders hoarders(limited, others_ask);
    while (!stop.stop_requested()) {
      hoarders.add(2);
      ++added;
    }
  });
  // Three times as many of them as fit.
  const auto outnumbered = [&] { return added.load() > 30; };
  for (int i = 0; i < kAsked; ++i) {
    ASSERT_GT(slow->next_ack_slowly(outnumbered).events.size(), kOrders);
  }
  EXPECT_TRUE(outnumbered());
}

TEST(GatewayLimits, AReplyLargerThanTheLimitGoesOut) {
  const Limited limited(GatewayLimits{.unsent_bytes = 1});
  Wire honest(limited.gateway.port());
  const std::uint64_t maker = honest.open_session(1);
  std::uint64_t seq = 0;
  honest.submit(large_result(honest, maker, seq, 20'000));
  EXPECT_GT(honest.next_ack().events.size(), 20'000U);
}

// Even if nobody else is left to close.
TEST(GatewayLimits, KeepsAClientOwedLittlePastTheLimit) {
  const Limited limited(GatewayLimits{.unsent_bytes = 1});
  Wire honest(limited.gateway.port());
  const std::uint64_t session = honest.open_session(1);
  const std::unique_ptr<Wire> idle = Wire::slow(limited.gateway.port());
  const std::uint64_t other = idle->open_session(2);
  std::uint64_t seq = 0;
  std::uint64_t asked = 0;
  // The kernel's buffer grows a few times before it is full.
  for (int held = 0; held < 5;) {
    if (limited.gateway.unsent_bytes() > 0) {
      ++held;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    held = 0;
    ASSERT_LT(asked, 1'000'000U);
    std::vector<codec::ClientRecordBytes> more;
    more.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
      more.push_back(command(other, ++asked, engine::Cancel{OrderId(1)}));
    }
    ASSERT_EQ(idle->submit_all(more), more.size());
    ASSERT_TRUE(answers(honest, session, ++seq));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(answers(honest, session, ++seq));
  }
  EXPECT_GT(limited.gateway.unsent_bytes(), 0U);
  for (std::uint64_t i = 1; i <= asked; ++i) {
    ASSERT_EQ(idle->next_ack().seq, i);
  }
}

// The gateway's end of a client's connection, found among this process's own files.
int gateway_end(const Gateway& gateway, const Wire& wire) {
  const auto port = [](int fd, auto name) {
    sockaddr_in address{};
    socklen_t size = sizeof address;
    auto* raw = reinterpret_cast<sockaddr*>(&address);  // NOLINT(*-reinterpret-cast)
    return name(fd, raw, &size) == 0 && address.sin_family == AF_INET ? ntohs(address.sin_port) : 0;
  };
  for (int fd = 0; fd < 4096; ++fd) {
    if (port(fd, ::getsockname) == gateway.port() && port(fd, ::getpeername) == wire.port()) {
      return fd;
    }
  }
  return -1;
}

// An idle client whose host vanishes sends nothing, and making one vanish takes privileges, so this
// checks what the kernel was asked to do about it.
TEST(GatewayLimits, AsksTheKernelToProbeIdleClients) {
  const Limited limited(GatewayLimits{});
  const Wire idle(limited.gateway.port());
  ASSERT_TRUE(LocalCluster::eventually([&] { return limited.gateway.clients() == 1; }));
  const int fd = gateway_end(limited.gateway, idle);
  ASSERT_GE(fd, 0);
  const auto option = [&](int level, int name) {
    int value = -1;
    socklen_t size = sizeof value;
    return ::getsockopt(fd, level, name, &value, &size) == 0 ? value : -1;
  };
  constexpr int kSeconds = GatewayLimits{}.silent_timeout.count();
  EXPECT_EQ(option(SOL_SOCKET, SO_KEEPALIVE), 1);
  EXPECT_EQ(option(IPPROTO_TCP, TCP_USER_TIMEOUT), kSeconds * 1000);
  // A probe has to go unanswered before the timeout can close the connection.
  EXPECT_LT(option(IPPROTO_TCP, TCP_KEEPIDLE), kSeconds);
  EXPECT_LE(option(IPPROTO_TCP, TCP_KEEPIDLE) + 2 * option(IPPROTO_TCP, TCP_KEEPINTVL), kSeconds);
}

TEST(GatewayLimits, ClosesAConnectionWhoseClientTakesNothing) {
  Limited limited(GatewayLimits{.silent_timeout = std::chrono::seconds(3)});
  Wire honest(limited.gateway.port());
  const std::uint64_t session = honest.open_session(1);
  Wire deaf(limited.gateway.port());
  const std::vector<codec::ClientRecordBytes> flood = cancels(deaf.open_session(2), kFlood);
  const std::jthread sender([&] { deaf.submit_all(flood); });
  EXPECT_TRUE(LocalCluster::eventually([&] { return limited.gateway.paused() == 1; }));
  EXPECT_TRUE(LocalCluster::eventually([&] { return limited.gateway.clients() == 1; },
                                       std::chrono::seconds(45)));
  EXPECT_TRUE(answers(honest, session, 1));
  deaf.hang_up();
}

// A gateway whose snapshots are about 1 MB.
struct GatewaySnapshots : ::testing::Test {
  void start(GatewayLimits limits = {}) {
    limited = std::make_unique<Limited>(limits);
    Wire maker(port());
    const std::uint64_t session = maker.open_session(1);
    ASSERT_NO_FATAL_FAILURE(rest_orders(maker, session, 1, 1, kOrders));
    maker.ask_snapshot();
    const FeedSnapshot snapshot = maker.next_snapshot();
    image = snapshot.image;
    ASSERT_GT(image.size(), std::size_t{900'000});
    ASSERT_TRUE(LocalCluster::eventually([&] { return unsent() == 0; }));
  }
  [[nodiscard]] std::uint16_t port() const { return limited->gateway.port(); }
  [[nodiscard]] std::uint64_t unsent() const { return limited->gateway.unsent_bytes(); }

  // Asks without reading for more than the kernel's buffers take, so the gateway keeps the rest.
  [[nodiscard]] std::unique_ptr<Wire> deaf_client() const {
    std::unique_ptr<Wire> wire = Wire::slow(port());
    for (std::size_t i = 0; i < kAsked; ++i) {
      wire->ask_snapshot();
    }
    return wire;
  }
  // What the gateway keeps once the kernel takes no more, or 0 if it takes everything.
  [[nodiscard]] std::uint64_t settled() const {
    std::uint64_t kept = 0;
    int same = 0;
    LocalCluster::eventually(
        [&] {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
          const std::uint64_t now = unsent();
          same = now == kept && now != 0 ? same + 1 : 0;
          kept = now;
          return same == 25;
        },
        std::chrono::seconds(20));
    return kept;
  }

  static constexpr std::uint64_t kOrders = 40'000;
  static constexpr std::size_t kAsked = 10;
  std::unique_ptr<Limited> limited;
  std::vector<std::byte> image;
};

TEST_F(GatewaySnapshots, OneServesAllThatWait) {
  start();
  std::vector<std::unique_ptr<Wire>> clients;
  while (clients.size() < 20) {
    clients.push_back(deaf_client());
  }
  const std::uint64_t kept = settled();
  EXPECT_GE(kept, image.size());
  // How many share one depends on what the kernel took from each. Without sharing each has its own.
  EXPECT_LT(kept, clients.size() * image.size());
  EXPECT_EQ(clients.front()->next_snapshot().image, image);
  EXPECT_EQ(clients.back()->next_snapshot().image, image);
  clients.clear();
  EXPECT_TRUE(LocalCluster::eventually([&] { return unsent() == 0; }));
}

// None of them is closed to make room for what all of them wait for.
TEST_F(GatewaySnapshots, OneLargerThanTheLimitReachesAllThatWait) {
  start(GatewayLimits{.unsent_bytes = 1});
  // The first gets a snapshot of its own, and the others ask while the core rests from building it.
  // On a busy machine that may be too short: some then wait for another, and one is rightly closed.
  const auto all_served = [&] {
    std::vector<std::unique_ptr<Wire>> clients;
    while (clients.size() < 6) {
      clients.push_back(std::make_unique<Wire>(port()));
    }
    try {
      for (const auto& client : clients) {
        client->ask_snapshot();
      }
      return std::ranges::all_of(
          clients, [&](const auto& client) { return client->next_snapshot().image == image; });
    } catch (const std::system_error&) {
      return false;
    }
  };
  bool served = false;
  for (int round = 0; !served && round < 5; ++round) {
    served = all_served();
  }
  EXPECT_TRUE(served);
}

// A feed subscriber asks because it missed messages, so one from before them is no use to it.
TEST_F(GatewaySnapshots, NoneIsOlderThanItsRequest) {
  start();
  std::atomic<bool> stop{false};
  const std::jthread others([&] {
    Wire wire(port());
    while (!stop.load()) {
      wire.await_snapshot();
    }
  });
  Wire wire(port());
  const std::uint64_t session = wire.open_session(2);
  for (std::uint64_t seq = 1; seq <= 50; ++seq) {
    wire.submit(command(session, seq, engine::Cancel{OrderId(kOrders + 1)}));
    const Ack ack = wire.next_ack();
    wire.ask_snapshot();
    EXPECT_GE(wire.next_snapshot().applied, ack.index);
  }
  stop.store(true);
}

TEST_F(GatewaySnapshots, ThoseLeftUnreadStayWithinTheLimit) {
  constexpr std::size_t kUnsent = std::size_t{4} << 20U;
  start(GatewayLimits{.unsent_bytes = kUnsent});
  std::vector<std::unique_ptr<Wire>> deaf;
  std::uint64_t most = 0;
  while (deaf.size() < 8) {
    deaf.push_back(deaf_client());
    const std::uint64_t kept = settled();
    // Whoever is closed for it, the last to ask has its snapshot.
    EXPECT_GE(kept, image.size());
    most = std::max(most, kept);
  }
  EXPECT_GT(most, kUnsent / 2);
  EXPECT_LE(most, kUnsent + image.size() + 1024);
  EXPECT_EQ(deaf.back()->next_snapshot().image, image);
}

// Building one holds the core, and nothing else is done meanwhile.
TEST_F(GatewaySnapshots, LeaveTheCoreMostOfItsTime) {
  start();
  const std::optional<engine::Replica> replica = engine::Replica::restore(image);
  ASSERT_TRUE(replica.has_value());
  using Clock = std::chrono::steady_clock;
  Clock::duration each = std::chrono::hours(1);
  for (int i = 0; i < 20; ++i) {
    const auto begun = Clock::now();
    EXPECT_EQ(replica->snapshot().size(), image.size());  // NOLINT(*-unchecked-optional-access)
    each = std::min(each, Clock::now() - begun);
  }
  int built = 0;
  const auto begun = Clock::now();
  while (Clock::now() - begun < std::chrono::seconds(1)) {
    std::atomic<bool> done{false};
    limited->node->request_snapshot(
        [&](std::uint64_t, std::uint64_t, const std::vector<std::byte>&) { done.store(true); });
    while (!done.load()) {
      std::this_thread::yield();
    }
    ++built;
  }
  EXPECT_GT(built, 0);
  EXPECT_LT(built * each, (Clock::now() - begun) / 4);
}

// Lowers the limit on open files to those open now.
class NoFilesLeft {
 public:
  NoFilesLeft() {
    ::getrlimit(RLIMIT_NOFILE, &before_);
    const int next = ::dup(STDERR_FILENO);
    ::close(next);
    rlimit now = before_;
    now.rlim_cur = static_cast<rlim_t>(next);
    EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &now), 0);
  }
  NoFilesLeft(const NoFilesLeft&) = delete;
  NoFilesLeft& operator=(const NoFilesLeft&) = delete;
  NoFilesLeft(NoFilesLeft&&) = delete;
  NoFilesLeft& operator=(NoFilesLeft&&) = delete;
  ~NoFilesLeft() { ::setrlimit(RLIMIT_NOFILE, &before_); }

 private:
  rlimit before_{};
};

TEST(GatewayLimits, WaitsForAFreeFileWithoutSpinning) {
  const Limited limited(GatewayLimits{});
  Wire honest(limited.gateway.port());
  const std::uint64_t session = honest.open_session(1);
  Wire late;
  const auto cpu_in_a_second = [] {
    const std::clock_t before = std::clock();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    return std::clock() - before;
  };
  const std::clock_t idle = cpu_in_a_second();
  // UBSan opens a pipe when it first meets a type, so it has to meet those of the report before.
  spdlog::error("{}", asio::error_code(asio::error::no_descriptors).message());
  {
    const NoFilesLeft none;
    late.connect(limited.gateway.port());
    EXPECT_LT(cpu_in_a_second(), idle + CLOCKS_PER_SEC / 2);
    EXPECT_EQ(limited.gateway.clients(), 1U);
    EXPECT_TRUE(answers(honest, session, 1));
  }
  EXPECT_NE(late.open_session(2), 0U);
}

TEST(GatewayLimits, LeavesFilesForTheNode) {
  rlimit before{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &before), 0);
  rlimit low = before;
  low.rlim_cur = 128;
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
  const Limited limited(GatewayLimits{.clients = 1000});
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &before), 0);
  std::vector<std::unique_ptr<Wire>> wires;
  wires.reserve(64);
  for (int i = 0; i < 64; ++i) {
    wires.push_back(std::make_unique<Wire>(limited.gateway.port()));
  }
  EXPECT_TRUE(LocalCluster::eventually([&] { return limited.gateway.clients() == 64; }));
  Wire refused(limited.gateway.port());
  EXPECT_THROW(refused.next_frame(), std::system_error);
}

// Encoding a frame that is too long ends the process. The state is built from commands, so that one
// which grows in a new way shows here too.
TEST(Protocol, TheLargestStateFitsAFrame) {
  constexpr engine::ReplicaConfig kConfig;
  constexpr std::uint64_t kOrders = kConfig.book.max_orders;
  engine::Replica replica;
  std::uint64_t opened = 0;
  std::vector<std::byte> entry;
  const auto apply = [&] {
    replica.apply(replica.applied_index() + 1, entry,
                  [&](const engine::LentOutcome& outcome) { opened = outcome.client; });
    entry.clear();
  };
  const auto add = [&](const codec::ClientRecordBytes& record) {
    entry.insert(entry.end(), record.begin(), record.end());
    if (entry.size() >= 1000 * codec::kClientRecordSize) {
      apply();
    }
  };
  const auto open_session = [&] {
    apply();
    add(codec::encode_register());
    apply();
    return opened;
  };
  for (std::uint64_t i = 0; i < kConfig.max_sessions; ++i) {
    add(codec::encode_register());
  }
  const std::uint64_t maker = open_session();
  std::uint64_t seq = 0;
  std::uint64_t order = 0;
  const auto rest = [&](std::uint64_t orders) {
    for (std::uint64_t i = 0; i < orders; ++i) {
      add(command(maker, ++seq,
                  engine::LimitOrder{OrderId(++order), Side::kSell, Price(100), Qty(1)}));
    }
  };
  // The maker's result is one event, and a sweep's one for each order and one more.
  for (std::uint64_t left = kConfig.max_result_events - 1; left > 1;) {
    const std::uint64_t swept = std::min(kOrders, left - 1);
    rest(swept);
    add(command(
        open_session(), 1,
        engine::MarketOrder{OrderId(++order), Side::kBuy, Qty(static_cast<std::int64_t>(swept))}));
    left -= swept + 1;
  }
  rest(kOrders);
  apply();

  const std::vector<std::byte> image = replica.snapshot();
  EXPECT_EQ(image.size(), engine::max_snapshot_bytes(kConfig));
  EXPECT_TRUE(engine::Replica::restore(image).has_value());
  std::vector<std::byte> feed;
  encode_snapshot({.applied = replica.applied_index(), .next_seq = 1, .image = image}, feed);
  std::vector<std::byte> body;
  io::encode_message({consensus::NodeId(1), consensus::NodeId(2), consensus::Term(1),
                      consensus::InstallSnapshot{
                          {consensus::Index(replica.applied_index()), consensus::Term(1), image},
                          consensus::Incarnation(0)}},
                     body);
  std::vector<std::byte> peers;
  io::encode_frame(io::kRaftFrame, body, peers);
}

TEST(Protocol, RedirectRoundTripsAndRejectsNonzeroPadding) {
  std::vector<std::byte> frame;
  encode_redirect(Redirect{.leader = 3}, frame);
  std::vector<std::byte> body(frame.begin() + sizeof(io::FrameHeader), frame.end());
  EXPECT_EQ(decode_redirect(body), Redirect{.leader = 3});
  body[4] = std::byte{1};
  EXPECT_FALSE(decode_redirect(body).has_value());
}

TEST(Protocol, AckRoundTripsAndRejectsMalformedBodies) {
  const Ack ack{.index = 9,
                .client = 3,
                .seq = 4,
                .result = engine::SessionResult::kApplied,
                .events = {engine::Accepted{OrderId(5)}}};
  std::vector<std::byte> frame;
  encode_ack(ack, frame);
  const std::vector<std::byte> body(frame.begin() + sizeof(io::FrameHeader), frame.end());
  EXPECT_EQ(decode_ack(body), ack);
  for (std::size_t size = 0; size < body.size(); ++size) {
    EXPECT_FALSE(decode_ack(std::span(body).first(size)).has_value()) << size;
  }
  std::vector<std::byte> bad_result = body;
  bad_result[24] = std::byte{99};
  EXPECT_FALSE(decode_ack(bad_result).has_value());
}

}  // namespace
}  // namespace rme::gateway
