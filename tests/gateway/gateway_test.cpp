#include "gateway/gateway.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <asio/connect.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "io/frame.hpp"
#include "testing/command_stream.hpp"
#include "tests/node/cluster.hpp"

namespace rme::gateway {
namespace {

using node::LocalCluster;

// A blocking test client speaking the frame protocol to one gateway.
class Wire {
 public:
  explicit Wire(std::uint16_t port) : socket_(io_) {
    socket_.connect({asio::ip::make_address("127.0.0.1"), port});
  }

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

  void hang_up() {
    asio::error_code ignored;
    socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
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
  const io::TempDir dir;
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

  io::TempDir dir;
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

struct GatewayBacklog : ::testing::Test {
  GatewayBacklog()
      : cluster(1, [this](std::uint32_t, node::Node&, Gateway& started) { gateway = &started; }) {
    EXPECT_TRUE(LocalCluster::eventually([&] { return cluster.leader().has_value(); }));
  }

  const Gateway* gateway = nullptr;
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
  for (std::uint64_t seq = 1; seq <= kMakers; ++seq) {
    maker.submit(
        command(makers, seq, engine::LimitOrder{OrderId(seq), Side::kSell, Price(100), Qty(1)}));
    ASSERT_EQ(maker.next_ack().seq, seq);
  }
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

TEST_F(GatewayBacklog, ClosesAConnectionThatAnnouncesAFrameNoClientSends) {
  Wire wire(cluster.client_port(1));
  std::vector<std::byte> frame;
  io::encode_frame(static_cast<std::uint16_t>(FrameType::kSubmit),
                   std::vector<std::byte>(std::size_t{1} << 20U), frame);
  frame.resize(4096);
  wire.write(frame);
  EXPECT_THROW(wire.next_frame(), std::system_error);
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
