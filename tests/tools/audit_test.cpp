#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <sys/wait.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>
#include <vector>

#include "codec/client_record.hpp"
#include "core/hash.hpp"
#include "engine/event_words.hpp"
#include "engine/replica.hpp"
#include "io/disk_storage.hpp"
#include "testing/command_stream.hpp"
#include "tests/io/temp_dir.hpp"

namespace rme {
namespace {

using consensus::Entry;
using consensus::EntryType;
using consensus::Index;
using consensus::Snapshot;
using consensus::Term;
using engine::ClientCommand;
using engine::Outcome;
using engine::Replica;
using engine::SessionResult;
using ::testing::HasSubstr;

constexpr std::uint64_t kEntries = 400;
constexpr std::uint64_t kClean = 0;
constexpr std::uint64_t kViolated = 1;
constexpr std::uint64_t kUnaudited = 2;
constexpr const char* kAllowGaps = " --allow-gaps";

struct Report {
  std::uint64_t exit = 0;
  std::string text;
};

struct Ack {
  std::uint64_t session = 0;
  std::uint64_t seq = 0;
  std::string outcome;
  std::uint64_t index = 0;
  std::uint64_t digest = 0;
};

// How one node's disk came to be: it holds the log up to `last`, started from an installed
// snapshot at `installed_at`, and compacted at each index of `compacted_at`.
struct Disk {
  std::uint64_t last = kEntries;
  std::uint64_t installed_at = 0;
  std::vector<std::uint64_t> compacted_at;
  // Large enough by default that no segment ever closes, as in a chaos run.
  std::uint64_t segment_bytes = std::uint64_t{1} << 16U;
};

// At least as new as any entry here; storage refuses a log that is ahead of it.
const consensus::HardState kState{.term = Term(9), .vote = std::nullopt};

Entry entry_of(std::uint64_t index, const ClientCommand& command) {
  const codec::ClientRecordBytes bytes = codec::encode(command);
  return {.term = Term(1),
          .index = Index(index),
          .type = EntryType::kCommand,
          .data = {bytes.begin(), bytes.end()}};
}

std::uint64_t digest_of(const std::vector<engine::Event>& events) {
  Hasher hasher;
  for (const engine::Event& event : events) {
    for (const std::uint64_t word : engine::to_words(event)) {
      hasher.add(word);
    }
  }
  return hasher.digest();
}

std::vector<Outcome> run(const std::vector<Entry>& log, std::uint64_t through, Replica& replica) {
  std::vector<Outcome> outcomes;
  for (std::uint64_t i = replica.applied_index(); i < through; ++i) {
    replica.apply(log[i].index.value(), log[i].data, outcomes);
  }
  return outcomes;
}

// Two sessions opened at indexes 1 and 2, then one command per entry, alternating.
class AuditTest : public ::testing::Test {
 protected:
  AuditTest() {
    log_.push_back({Term(1), Index(1), EntryType::kCommand, registration(1)});
    log_.push_back({Term(1), Index(2), EntryType::kCommand, registration(2)});
    Replica replica;
    const std::vector<Outcome> opened = run(log_, 2, replica);
    std::array<testing::CommandStream, 2> streams{testing::CommandStream(1),
                                                  testing::CommandStream(2)};
    std::array<std::uint64_t, 2> seqs{};
    for (std::uint64_t index = 3; index <= kEntries; ++index) {
      const std::size_t who = index % 2;
      log_.push_back(entry_of(index, {.client = opened[who].client,
                                      .seq = ++seqs.at(who),
                                      .command = streams.at(who).next()}));
      const Outcome outcome = run(log_, index, replica).front();
      EXPECT_EQ(outcome.result, SessionResult::kApplied);
      acks_.push_back({outcome.client, outcome.seq, "ok", index, digest_of(outcome.events)});
    }
  }

  [[nodiscard]] std::filesystem::path node(int id) const {
    return dir_.path() / ("node" + std::to_string(id));
  }

  [[nodiscard]] static Snapshot image(const std::vector<Entry>& log, std::uint64_t at) {
    Replica replica;
    run(log, at, replica);
    return {.index = Index(at), .term = log.at(at - 1).term, .data = replica.snapshot()};
  }

  static void append(io::DiskStorage& storage, const std::vector<Entry>& log, std::uint64_t from,
                     std::uint64_t to) {
    const std::vector<Entry> part(log.begin() + static_cast<std::ptrdiff_t>(from),
                                  log.begin() + static_cast<std::ptrdiff_t>(to));
    storage.append(part);
    storage.sync();
  }

  // Snapshots are taken of `state`, which differs from `log` when a node's live state went wrong.
  void write(int id, const Disk& disk, const std::vector<Entry>& log,
             const std::vector<Entry>& state) const {
    std::filesystem::create_directories(node(id));
    io::DiskStorage storage(node(id), {.segment_bytes = disk.segment_bytes});
    storage.save(kState);
    std::uint64_t at = disk.installed_at;
    if (at != 0) {
      storage.save_snapshot(image(state, at));
      storage.sync();
    }
    for (const std::uint64_t compact : disk.compacted_at) {
      append(storage, log, at, compact);
      storage.save_snapshot(image(state, compact));
      storage.sync();
      at = compact;
    }
    append(storage, log, at, disk.last);
  }

  void write(int id, const Disk& disk) const { write(id, disk, log_, log_); }

  void write_all(const Disk& disk) const {
    for (const int id : {1, 2, 3}) {
      write(id, disk);
    }
  }

  void write_history() const {
    std::ofstream out(dir_.path() / "history.tsv");
    for (const Ack& ack : acks_) {
      out << "0\t" << ack.session << '\t' << ack.seq << "\t0\t1\t" << ack.outcome << '\t'
          << ack.index << '\t' << ack.digest << '\n';
    }
  }

  [[nodiscard]] Report audit(std::uint64_t snapshot_every, const std::string& extra = "") const {
    std::string command = std::string(RME_AUDIT_PATH) + " --history " +
                          (dir_.path() / "history.tsv").string() + " --snapshot-every " +
                          std::to_string(snapshot_every) + extra;
    for (const int id : {1, 2, 3}) {
      command += " --data " + node(id).string();
    }
    command += " 2>&1";
    Report report;
    std::FILE* pipe = ::popen(command.c_str(), "r");  // NOLINT(cert-env33-c)
    std::array<char, 4096> chunk{};
    for (std::size_t got = 0; (got = std::fread(chunk.data(), 1, chunk.size(), pipe)) != 0;) {
      report.text.append(chunk.data(), got);
    }
    const int status = ::pclose(pipe);
    EXPECT_TRUE(WIFEXITED(status)) << "the audit died on a signal: " << report.text;
    report.exit = static_cast<std::uint64_t>(WEXITSTATUS(status));
    return report;
  }

  // The first ack at or after index, for a test to falsify.
  [[nodiscard]] Ack& ack_at(std::uint64_t index) { return acks_.at(index - 3); }

  // The log as it is, but with the limit order at or after index resting one lot larger: the ack
  // and the session stay the same and only the book differs.
  [[nodiscard]] std::vector<Entry> with_other_book(std::uint64_t index) const {
    std::vector<Entry> log = log_;
    for (;; ++index) {
      ClientCommand command =
          codec::decode_client(log.at(index - 1).data).value_or(ClientCommand{});
      Replica before;
      run(log_, index - 1, before);
      const std::size_t resting = before.book().size();
      run(log_, index, before);
      auto* order = std::get_if<engine::LimitOrder>(&command.command);
      if (order == nullptr || before.book().size() != resting + 1) {
        continue;
      }
      order->qty = order->qty + Qty(1);
      log[index - 1] = entry_of(index, command);
      Replica after;
      run(log, index, after);
      if (after.book().size() == resting + 1) {
        return log;
      }
    }
  }

  [[nodiscard]] static std::vector<Entry> with_term(std::vector<Entry> log, std::uint64_t from,
                                                    std::uint64_t to, std::uint64_t term) {
    for (std::uint64_t index = from; index <= to; ++index) {
      log.at(index - 1).term = Term(term);
    }
    return log;
  }

  // The log a deposed leader kept from index 251 on, where the others committed term 2.
  [[nodiscard]] std::vector<Entry> with_stale_tail() const {
    std::vector<Entry> log = log_;
    for (std::size_t i = 250; i < log.size(); ++i) {
      log[i].data.clear();
    }
    return log;
  }

  // Replaces a node's snapshot file as a crash before the WAL mark leaves it.
  void replace_snapshot(int id, std::uint64_t at) const {
    const io::TempDir other;
    {
      io::DiskStorage storage(other.path(), {.segment_bytes = 4096});
      storage.save_snapshot(image(log_, at));
      storage.sync();
    }
    std::filesystem::copy_file(other.path() / "snapshot", node(id) / "snapshot",
                               std::filesystem::copy_options::overwrite_existing);
  }

  [[nodiscard]] static std::vector<std::byte> registration(std::uint64_t nonce) {
    const codec::ClientRecordBytes bytes = codec::encode_register(nonce);
    return {bytes.begin(), bytes.end()};
  }

  Disk whole_;
  Disk compacted_{.compacted_at = {100, 200, 300}};
  // Installed a snapshot after losing its disk, so nothing up to 250 survives on it.
  Disk installed_{.installed_at = 250, .compacted_at = {300}};
  io::TempDir dir_;
  std::vector<Entry> log_;
  std::vector<Ack> acks_;
};

TEST_F(AuditTest, FullLogRunPassesWithALaggingNode) {
  write(1, whole_);
  write(2, whole_);
  write(3, {.last = 350, .compacted_at = {}});
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=0"));
}

TEST_F(AuditTest, FullLogRunCatchesALostAck) {
  write(1, whole_);
  write(2, {.last = kEntries - 1, .compacted_at = {}});
  write(3, {.last = kEntries - 1, .compacted_at = {}});
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("at index 400 is held by 1 nodes"));
}

// A node that deduplicated correctly answers a second copy as a duplicate; an "ok" at the second
// copy's index means it ran the command again.
TEST_F(AuditTest, FullLogRunCatchesADoubleExecution) {
  log_.push_back(log_.at(199));
  log_.back().index = Index(kEntries + 1);
  write_all({.last = kEntries + 1, .compacted_at = {}});
  Ack again = ack_at(200);
  again.index = kEntries + 1;
  acks_.push_back(again);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("at index 401 is held by 0 nodes"));
}

TEST_F(AuditTest, FullLogRunAcceptsAResendAnsweredAsADuplicate) {
  log_.push_back(log_.back());
  log_.back().index = Index(kEntries + 1);
  write_all({.last = kEntries + 1, .compacted_at = {}});
  acks_.back().outcome = "dup";
  acks_.back().index = kEntries + 1;
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kClean) << report.text;
}

// Without snapshots only the leader's acks show its live book.
TEST_F(AuditTest, FullLogRunCatchesALeaderThatMatchedOnADivergedBook) {
  write_all(whole_);
  Replica diverged;
  const std::vector<Outcome> outcomes = run(with_other_book(50), kEntries, diverged);
  std::uint64_t changed = 0;
  for (Ack& ack : acks_) {
    const std::uint64_t digest = digest_of(outcomes.at(ack.index - 1).events);
    changed += digest != ack.digest ? 1U : 0U;
    ack.digest = digest;
  }
  ASSERT_GT(changed, 0U);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("violations=" + std::to_string(changed)));
}

TEST_F(AuditTest, FullLogRunWithASnapshotIsRefused) {
  write(1, whole_);
  write(2, whole_);
  write(3, compacted_);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kUnaudited);
  EXPECT_THAT(report.text, HasSubstr("the run had snapshots off"));
}

TEST_F(AuditTest, CompactingRunIsCheckedInFullFromWhatTheWalFilesStillHold) {
  write(1, compacted_);
  write(2, {.compacted_at = {150, 390}});
  write(3, installed_);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("committed log: replayed 1..390 of 1..390"));
  EXPECT_THAT(report.text, HasSubstr("node 3: snapshot_at=300 snapshots=2 installed=1 proven=yes"));
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=0"));
}

// The entry is gone from every log, as if a leader had acked it and then lost it.
TEST_F(AuditTest, CompactingRunCatchesALostAckBelowTheSnapshots) {
  log_.at(199).data.clear();
  write(1, compacted_);
  write(2, compacted_);
  write(3, installed_);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("at index 200 is not in the committed log"));
}

TEST_F(AuditTest, CompactingRunCatchesALostAckAboveTheSnapshots) {
  write(1, compacted_);
  write(2, {.last = kEntries - 1, .compacted_at = {300}});
  write(3, {.last = kEntries - 1, .compacted_at = {300}});
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("at index 400 is held by 1 nodes"));
}

// No early entry survives anywhere, so only the session tables can show the loss.
TEST_F(AuditTest, CompactingRunCatchesALostAckFromSessionTablesAlone) {
  const std::uint64_t last_of_session = 299;
  for (std::uint64_t index = last_of_session; index <= kEntries; index += 2) {
    log_.at(index - 1).data.clear();
  }
  write_all(installed_);
  write_history();
  const Report report = audit(100, kAllowGaps);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("at index 299 is contradicted by the snapshot of node 1"));
}

// Node 3's snapshot forgot a command it had run, so a resend above the snapshot ran again.
TEST_F(AuditTest, CompactingRunCatchesADoubleExecutionAcrossASnapshot) {
  std::vector<Entry> resent = log_;
  resent.resize(300);
  resent.push_back(log_.at(299));
  resent.back().index = Index(301);
  std::vector<Entry> forgetful = resent;
  forgetful.at(299).data.clear();
  acks_.resize(298);
  write(1, {.last = 301, .compacted_at = {300}}, resent, resent);
  write(2, {.last = 301, .compacted_at = {300}}, resent, resent);
  write(3, {.last = 301, .compacted_at = {300}}, resent, forgetful);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("node 3 executed session"));
  EXPECT_THAT(report.text, HasSubstr("2 times"));
}

TEST_F(AuditTest, CompactingRunCatchesADivergedBookInASnapshot) {
  write(1, compacted_);
  write(2, compacted_);
  write(3, compacted_, log_, with_other_book(290));
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("node 3 and committed log disagree on the book"));
  EXPECT_THAT(report.text, HasSubstr("node 3: snapshot_at=300 snapshots=3 installed=0 proven=no"));
}

TEST_F(AuditTest, CompactingRunCatchesADivergedBookWithoutTheEarlyLog) {
  write(1, {.installed_at = 250, .compacted_at = {}});
  write(2, installed_);
  write(3, installed_, log_, with_other_book(290));
  write_history();
  const Report report = audit(100, kAllowGaps);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("node 1 and node 3 disagree on the book"));
}

TEST_F(AuditTest, CompactingRunCatchesDifferentCommittedEntries) {
  write(1, compacted_);
  write(2, compacted_);
  const std::vector<Entry> other = with_other_book(50);
  write(3, compacted_, other, other);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated);
  EXPECT_THAT(report.text, HasSubstr("node 3 committed a different entry at index"));
}

TEST_F(AuditTest, AcksKnownOnlyFromSessionTablesAreReportedAsSuch) {
  write_all(installed_);
  write_history();
  const Report report = audit(100, kAllowGaps);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("committed log: replayed 1..0 of 1..300"));
  EXPECT_THAT(report.text, HasSubstr("proven=no"));
  // Indexes 3 to 298: each session's last command below the snapshot is still checked exactly.
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=296"));
}

TEST_F(AuditTest, ReleasedSegmentsLeaveOnlyTheSessionTables) {
  write_all({.compacted_at = {100, 200, 300}, .segment_bytes = 4096});
  write_history();
  const Report report = audit(100, kAllowGaps);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("committed log: replayed 1..0 of 1..300"));
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=296"));
}

TEST_F(AuditTest, AWipedDiskRestoresTheFullCheckButHoldsNothing) {
  write_all(installed_);
  write(4, {.last = 310, .compacted_at = {300}});
  write_history();
  const std::string wiped = " --wiped " + node(4).string();
  const Report report = audit(100, wiped);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=0"));

  ack_at(100).digest ^= 1U;
  write_history();
  EXPECT_EQ(audit(100, wiped).exit, kViolated);
  EXPECT_EQ(audit(100, kAllowGaps).exit, kClean) << "seq_only acks do not vouch for events";
}

TEST_F(AuditTest, CompactingRunThatNeverCompactedIsRefused) {
  write_all(whole_);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kUnaudited);
  EXPECT_THAT(report.text, HasSubstr("never compacted"));
}

TEST_F(AuditTest, ARunningNodesDirectoryIsLeftAlone) {
  write_all(whole_);
  write_history();
  const io::DiskStorage running(node(2), {.segment_bytes = whole_.segment_bytes});
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kUnaudited) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node2 is in use by another process"));
}

TEST_F(AuditTest, UnreadableInputIsAMessageAndNotACrash) {
  write_all(compacted_);
  const Report no_history = audit(100);
  EXPECT_EQ(no_history.exit, kUnaudited);
  EXPECT_THAT(no_history.text, HasSubstr("cannot read"));

  write_history();
  std::filesystem::resize_file(node(2) / "snapshot", 100);
  const Report corrupt = audit(100);
  EXPECT_EQ(corrupt.exit, kUnaudited);
  EXPECT_THAT(corrupt.text, HasSubstr("audit failed: cannot read " + node(2).string()));

  std::filesystem::remove_all(node(2));
  const Report missing = audit(100);
  EXPECT_EQ(missing.exit, kUnaudited);
  EXPECT_THAT(missing.text, HasSubstr("no wal directory"));
  EXPECT_FALSE(std::filesystem::exists(node(2))) << "the audit must not create what it reads";
}

// Node 3 took another entry for the same index and term, which Raft rules out; the later entries
// match again, and no ack or book shows the difference.
TEST_F(AuditTest, FullLogRunCatchesDifferentEntriesOfOneTerm) {
  std::vector<Entry> other = log_;
  other.at(199).type = EntryType::kNoop;
  write(1, whole_);
  write(2, whole_);
  write(3, whole_, other, other);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kViolated) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node 1 and node 3 hold different logs though both have term "
                                     "1 at index 200"));
}

TEST_F(AuditTest, FullLogRunCatchesLogsThatRejoinAfterDifferentTerms) {
  write(1, whole_);
  write(2, whole_);
  const std::vector<Entry> other = with_term(log_, 200, 210, 2);
  write(3, whole_, other, other);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kViolated) << report.text;
  EXPECT_THAT(report.text, HasSubstr("both have term 1 at index 211"));
}

TEST_F(AuditTest, FullLogRunAcceptsATailThatLost) {
  const std::vector<Entry> stale = with_stale_tail();
  log_ = with_term(log_, 251, kEntries, 2);
  write(1, whole_);
  write(2, whole_);
  write(3, {.last = 300, .compacted_at = {}}, stale, stale);
  write_history();
  const Report report = audit(0);
  EXPECT_EQ(report.exit, kClean) << report.text;
}

// The logs differ where node 3's snapshot begins, and share a term above it.
TEST_F(AuditTest, CompactingRunCatchesLogsThatRejoinAboveASnapshot) {
  write(1, {.compacted_at = {100}});
  write(2, {.compacted_at = {100}});
  const std::vector<Entry> other = with_term(log_, 300, 300, 2);
  write(3, {.installed_at = 300, .compacted_at = {}}, other, other);
  write_history();
  const Report report = audit(100, kAllowGaps);
  EXPECT_EQ(report.exit, kViolated) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node 1 and node 3 hold different logs though both have term "
                                     "1 at index 301"));
}

TEST_F(AuditTest, CompactingRunAcceptsAStaleTailThatWasOverwritten) {
  const std::vector<Entry> stale = with_stale_tail();
  log_ = with_term(log_, 251, kEntries, 2);
  write(1, compacted_);
  write(2, compacted_);
  std::filesystem::create_directories(node(3));
  {
    io::DiskStorage storage(node(3), {.segment_bytes = whole_.segment_bytes});
    storage.save(kState);
    append(storage, stale, 0, 350);
    append(storage, log_, 250, 320);
    storage.save_snapshot(image(log_, 300));
    storage.sync();
    append(storage, log_, 320, kEntries);
  }
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node 3: snapshot_at=300 snapshots=1 installed=0 proven=yes"));
}

TEST_F(AuditTest, CompactingRunAcceptsASnapshotInstalledOverAStaleTail) {
  const std::vector<Entry> stale = with_stale_tail();
  log_ = with_term(log_, 251, kEntries, 2);
  write(1, compacted_);
  write(2, compacted_);
  std::filesystem::create_directories(node(3));
  {
    io::DiskStorage storage(node(3), {.segment_bytes = whole_.segment_bytes});
    storage.save(kState);
    append(storage, stale, 0, 350);
    storage.save_snapshot(image(log_, 300));
    storage.sync();
    append(storage, log_, 300, kEntries);
  }
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node 3: snapshot_at=300 snapshots=1 installed=1 proven=yes"));
}

TEST_F(AuditTest, CompactingRunAcceptsASnapshotWhoseMarkWasLost) {
  write(1, compacted_);
  write(2, {.compacted_at = {100}});
  replace_snapshot(2, 300);
  // Died while installing, with a log that ends before the snapshot.
  write(3, {.last = 200, .compacted_at = {100}});
  replace_snapshot(3, 300);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("node 2: snapshot_at=300 snapshots=2 installed=0 proven=yes"));
  EXPECT_THAT(report.text, HasSubstr("node 3: snapshot_at=300 snapshots=2 installed=1 proven=yes"));
}

TEST_F(AuditTest, CompactingRunCatchesASnapshotOfAnotherTerm) {
  write(1, compacted_);
  write(2, compacted_);
  const std::vector<Entry> other = with_term(log_, 300, kEntries, 2);
  write(3, {.installed_at = 300, .compacted_at = {}}, other, other);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kViolated) << report.text;
  EXPECT_THAT(report.text,
              HasSubstr("node 1 and node 3 have snapshots of different logs at index 300"));
  EXPECT_THAT(report.text, HasSubstr("node 3 has a snapshot of another log at index 300"));
}

// A replay of the committed log shows the commands ran, though no session table does any more.
TEST_F(AuditTest, CompactingRunAcceptsAcksOfExpiredSessions) {
  const std::uint64_t last = kEntries + engine::ReplicaConfig{}.session_ttl_entries + 1;
  for (std::uint64_t index = kEntries + 1; index <= last; ++index) {
    log_.push_back({Term(1), Index(index), EntryType::kNoop, {}});
  }
  // One log of a million entries is enough to replay, so the others only have the snapshot.
  const Snapshot end = image(log_, last);
  for (const int id : {1, 2, 3}) {
    std::filesystem::create_directories(node(id));
    io::DiskStorage storage(node(id), {.segment_bytes = std::uint64_t{64} << 20U});
    storage.save(kState);
    if (id == 1) {
      append(storage, log_, 0, last);
    }
    storage.save_snapshot(end);
    storage.sync();
  }
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kClean) << report.text;
  EXPECT_THAT(report.text, HasSubstr("acked=398 seq_only=0"));
}

TEST_F(AuditTest, CompactingRunWithAHoleInTheCommittedLogIsRefused) {
  write_all(installed_);
  write_history();
  const Report report = audit(100);
  EXPECT_EQ(report.exit, kUnaudited) << report.text;
  EXPECT_THAT(report.text, HasSubstr("no disk holds entry 1, below a snapshot at 300"));
}

TEST_F(AuditTest, WipeOfACompactedDiskWithoutAnInstallIsRefused) {
  write_all(compacted_);
  write(4, {.last = 310, .compacted_at = {300}});
  write_history();
  const Report report = audit(100, " --wiped " + node(4).string());
  EXPECT_EQ(report.exit, kUnaudited) << report.text;
  EXPECT_THAT(report.text, HasSubstr("no node installed a snapshot"));
}

}  // namespace
}  // namespace rme
