#include "gateway/gateway.hpp"

#include <gtest/gtest.h>

#include <array>
#include <asio/connect.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <cstdint>
#include <memory>
#include <optional>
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

// A stopped gateway drains nothing; the core must keep going instead of spinning on a full ring.
TEST(Gateway, StoppedGatewayDropsAcksInsteadOfBlockingTheCore) {
  Gateway gateway("127.0.0.1", 0);
  const node::Node::OutcomeHandler handler = gateway.outcome_handler();
  constexpr std::uint64_t kOutcomes = 20'000;
  for (std::uint64_t i = 1; i <= kOutcomes; ++i) {
    handler(i, engine::Outcome{
                   .client = 1, .seq = i, .result = engine::SessionResult::kApplied, .events = {}});
  }
  EXPECT_GT(gateway.dropped_acks(), 0U);
  EXPECT_LT(gateway.dropped_acks(), kOutcomes);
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
