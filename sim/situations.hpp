#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace rme::sim {

// Rare states where past bugs hid. The simulator counts how often it reaches each one, so a change
// to the swarm or to Raft that stops reaching one shows. Counting only reads the cluster: it draws
// no random number and stays out of the trace hash.
enum class Situation : std::uint8_t {
  kTwoLeadersAtOnce,
  kLeaderCrashedWithUncommittedEntries,
  kLeaderWiped,
  kMajorityDown,
  kConflictingEntriesReplaced,
  kSnapshotInstalledDuringElection,
  kSnapshotInstalledWhileRecovering,
  kCrashWhileSavingSnapshot,
  kCrashWhileRecovering,
  kLeaderElectedWhileANodeRecovers,
  kRecoveredDuringPartition,
  kSessionForgotten,
  kResultDropped,
  kLeaderAnsweredAheadOfItsDisk,
};

inline constexpr std::array<std::string_view, 14> kSituations{
    "two_leaders_at_once",
    "leader_crashed_with_uncommitted_entries",
    "leader_wiped",
    "majority_down",
    "conflicting_entries_replaced",
    "snapshot_installed_during_election",
    "snapshot_installed_while_recovering",
    "crash_while_saving_snapshot",
    "crash_while_recovering",
    "leader_elected_while_a_node_recovers",
    "recovered_during_partition",
    "session_forgotten",
    "result_dropped",
    "leader_answered_ahead_of_its_disk",
};

using SituationCounts = std::array<std::uint64_t, kSituations.size()>;

}  // namespace rme::sim
