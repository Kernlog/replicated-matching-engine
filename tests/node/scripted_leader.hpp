#pragma once

#include <cstdint>
#include <filesystem>
#include <utility>

#include "consensus/types.hpp"
#include "io/transport.hpp"
#include "node/node.hpp"

namespace rme::node {

// Speaks for members 2 (the leader) and 3 to one real node, so a test decides exactly what that
// node hears and when.
class ScriptedLeader {
 public:
  static constexpr consensus::NodeId kNode{1};
  static constexpr consensus::NodeId kLeader{2};
  static constexpr consensus::NodeId kPeer{3};
  static constexpr consensus::Term kTerm{5};
  static constexpr consensus::Incarnation kRun{77};

  // Nothing listens on port 1, so whatever the node sends to member 3 is dropped.
  [[nodiscard]] NodeConfig follower(const std::filesystem::path& data_dir) const {
    NodeConfig config;
    config.id = kNode;
    config.members = {{kNode, "127.0.0.1", 0},
                      {kLeader, "127.0.0.1", transport_.port()},
                      {kPeer, "127.0.0.1", 1}};
    config.data_dir = data_dir;
    config.listen_host = "127.0.0.1";
    config.raft.election_ticks = 10'000;
    config.raft.incarnation = kRun;
    return config;
  }

  void connect(const Node& node) {
    transport_.add_peer({kNode, "127.0.0.1", node.port()});
    transport_.start();
  }

  // Dropped until the connection is up, so callers send until the node's status shows it arrived.
  void send(consensus::NodeId from, consensus::Body body) {
    transport_.send(consensus::Message{from, kNode, kTerm, std::move(body)});
    transport_.flush();
  }

  void append(std::uint64_t index, std::uint64_t commit) {
    const consensus::Index at(index);
    send(kLeader,
         consensus::AppendRequest{at - consensus::Index(1),
                                  index == 1 ? consensus::Term(0) : kTerm,
                                  {consensus::Entry{kTerm, at, consensus::EntryType::kNoop, {}}},
                                  consensus::Index(commit),
                                  kRun});
  }

 private:
  io::Transport transport_{kLeader, "127.0.0.1", 0, [](const consensus::Message&) {}};
};

}  // namespace rme::node
