// crashprobe <first> <seeds>: one real Raft follower + ReadyQueue + StorageThread::stage + DiskStorage, over many crashes.
// Leaders are scripted: terms rise, uncommitted suffixes are replaced, commits do not wait for this node.
#include <algorithm>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "consensus/node.hpp"
#include "core/rng.hpp"
#include "io/storage_thread.hpp"
#include "tests/io/crash_points.hpp"
#include "tests/io/temp_dir.hpp"
using namespace rme; using namespace rme::consensus;
using Stage = void (io::StorageThread::*)(const io::StorageWork&, bool);
Stage stage_of();
template <Stage S> struct Open { friend Stage stage_of() { return S; } };
template struct Open<&io::StorageThread::stage>;

struct Stats { std::uint64_t lives = 0, batches = 0, crashes = 0, open_crashes = 0, installs = 0, cuts = 0, cuts_ahead = 0, applied = 0, applied_ahead = 0, acks = 0, votes = 0, mixed = 0, losses = 0, promises_checked = 0, replaced = 0; } st;
struct Bad { std::string what; };
void need(bool ok, const std::string& what) { if (!ok) throw Bad{what}; }
std::string str(auto x) { return std::to_string(x); }

std::uint64_t mix(std::uint64_t h, const Entry& e) { h = (h ^ e.term.value()) * 0x100000001b3ULL; h = (h ^ e.index.value()) * 0x100000001b3ULL; for (auto b : e.data) h = (h ^ static_cast<std::uint64_t>(b)) * 0x100000001b3ULL; return h ^ (h >> 29); }
std::vector<std::byte> image(std::uint64_t index, std::uint64_t hash, std::size_t pad) { std::vector<std::byte> b(16 + pad, std::byte{7}); std::memcpy(b.data(), &index, 8); std::memcpy(b.data() + 8, &hash, 8); return b; }

struct World {
  Rng rng; std::vector<Entry> log; std::uint64_t chosen = 0, term = 1; std::vector<std::uint64_t> hash{0}; std::map<std::uint64_t, std::vector<Entry>> by_term;
  explicit World(std::uint64_t seed) : rng(seed * 7919 + 13) { grow(1); }
  void grow(std::uint64_t n) { while (n--) log.push_back(Entry{Term(term), Index(log.size() + 1), EntryType::kCommand, std::vector<std::byte>(rng.below(8) == 0 ? 400 : rng.below(60), std::byte(rng.below(256)))}); by_term[term] = log; }
  void choose() { for (std::uint64_t to = chosen + 1 + rng.below(6); to > chosen; --to) if (to <= log.size() && log[to - 1].term.value() == term) { while (chosen < to) { hash.push_back(mix(hash.back(), log[chosen])); ++chosen; } return; } }
  void elect() { term += 1 + rng.below(2); const std::uint64_t keep = chosen + rng.below(log.size() - chosen + 1); log.resize(keep); grow(1); }
  NodeId leader() const { return NodeId(2 + term % 2); }
};
struct Machine {
  World* w; std::uint64_t at = 0, hash = 0;
  void apply(const Entry& e) { need(e.index.value() == at + 1, "applied " + str(e.index.value()) + " after " + str(at)); need(e.index.value() <= w->chosen && e == w->log[e.index.value() - 1], "applied an entry not chosen at " + str(e.index.value())); ++at; hash = mix(hash, e); ++st.applied; }
  void restore(const Snapshot& s) { need(s.data.size() >= 16, "short image"); std::memcpy(&at, s.data.data(), 8); std::memcpy(&hash, s.data.data() + 8, 8); need(at == s.index.value() && at <= w->chosen && w->hash[at] == hash && w->log[at - 1].term == s.term, "restored a wrong snapshot at " + str(s.index.value())); }
};
struct Queue { std::deque<Write> queued; std::uint64_t done = 0; void submit(Write w) { queued.push_back(std::move(w)); } std::uint64_t synced() const { return done; } };
struct Promises {
  std::uint64_t term = 0; std::map<std::uint64_t, std::uint32_t> votes; std::map<std::uint64_t, std::uint64_t> acks;
  void send(Message&& m) {
    term = std::max(term, m.term.value());
    if (const auto* v = std::get_if<VoteResponse>(&m.body); v && v->granted && !v->pre_vote) { ++st.votes; const auto [it, fresh] = votes.try_emplace(m.term.value(), m.to.value()); need(fresh || it->second == m.to.value(), "voted twice in term " + str(m.term.value())); }
    if (const auto* r = std::get_if<AppendResponse>(&m.body); r && r->success) { ++st.acks; auto& a = acks[m.term.value()]; a = std::max(a, r->match.value()); }
  }
};
void check(const io::Durable& d, const World& w, const Promises& p) {
  need(d.state.term.value() >= p.term, "term " + str(d.state.term.value()) + " after speaking in " + str(p.term));
  if (const auto v = p.votes.find(d.state.term.value()); v != p.votes.end()) need(d.state.vote && d.state.vote->value() == v->second, "forgot a vote");
  std::uint64_t base = 0; if (d.snapshot) { Machine m{const_cast<World*>(&w)}; m.restore(*d.snapshot); base = m.at; }
  for (std::size_t i = 0; i < d.log.size(); ++i) need(d.log[i].index.value() == base + i + 1, "gap in the log");
  for (const auto& [term, upto] : p.acks) { ++st.promises_checked; const auto& acked = w.by_term.at(term); if (base > 0 && upto >= base && acked.at(base - 1).term != w.log[base - 1].term) { need(w.log[base - 1].term.value() > term, "snapshot older than an ack"); ++st.replaced; continue; } for (std::uint64_t i = base + 1; i <= upto; ++i) { need(i <= base + d.log.size(), "lost acked entry " + str(i) + " of term " + str(term) + ", log ends at " + str(base + d.log.size())); const Entry& have = d.log[i - base - 1]; if (have == acked.at(i - 1)) continue; need(have.term.value() > term, "acked entry " + str(i) + " replaced by an older one"); break; } }
}
void run(std::uint64_t seed) {
  World w(seed); Rng& rng = w.rng; Promises told; io::Disk disk = io::Disk::empty(); const io::SkipSyncs skip;
  for (int life = 0; life < 20; ++life) {
    ++st.lives; const io::MemoryDir root; disk.write_to(root.path()); std::unique_ptr<io::DiskStorage> storage; std::string refusal;
    const io::WalOptions wal{.segment_bytes = std::uint64_t{1024} << rng.below(3)};
    auto points = io::crash_points(root.path(), disk, [&] { try { storage = std::make_unique<io::DiskStorage>(root.path() / "data", wal); } catch (const std::exception& e) { refusal = e.what(); } });
    need(storage != nullptr, "open refused: " + refusal); const auto lose = [&] { disk = points[rng.below(points.size())]; if (rng.below(2)) { disk = disk.power_loss(rng); ++st.losses; } };
    io::Durable d = storage->take_recovered(); check(d, w, told);
    if (rng.below(8) == 0) { ++st.open_crashes; storage.reset(); lose(); continue; }
    Machine machine{&w}; if (d.snapshot) machine.restore(*d.snapshot);
    const Incarnation me(seed * 1000 + static_cast<std::uint64_t>(life) + 1);
    Raft raft({.id = NodeId(1), .members = {NodeId(1), NodeId(2), NodeId(3)}, .check_quorum = false, .incarnation = me}, d.state, d.log, d.snapshot);
    ReadyQueue queue; Queue q; io::StorageThread thread(*storage); bool dead = false;
    const auto step = [&](NodeId from, std::uint64_t term, Body body) { raft.step({from, NodeId(1), Term(term), std::move(body)}); };
    const std::uint64_t every = 1 + rng.below(8), eager = 1 + rng.below(6);
    for (int event = 0, last = 20 + static_cast<int>(rng.below(150)); event < last && !dead; ++event) {
      const std::uint64_t kind = rng.below(100);
      if (kind < 20) w.grow(1 + rng.below(5)); else if (kind < 38) w.choose();
      else if (kind < 44) { w.elect(); if (rng.below(2)) { const NodeId rival(5 - w.leader().value()); step(rng.below(3) ? w.leader() : rival, w.term, VoteRequest{Index(w.log.size() - 1), w.log.size() > 1 ? w.log[w.log.size() - 2].term : Term(0), false, Incarnation(9)}); if (rng.below(2)) step(rival, w.term, VoteRequest{Index(w.log.size() + 5), Term(w.term), false, Incarnation(9)}); } }
      else if (kind < 80) { const std::uint64_t low = raft.log().snapshot_index().value(), high = std::min<std::uint64_t>(raft.log().last_index().value(), w.log.size()); const std::uint64_t prev = high <= low || rng.below(3) == 0 ? std::min<std::uint64_t>(raft.commit().value(), w.log.size()) : low + rng.below(high - low + 1); const std::uint64_t n = std::min<std::uint64_t>(rng.below(12), w.log.size() - prev);
        step(w.leader(), w.term, AppendRequest{Index(prev), prev ? w.log[prev - 1].term : Term(0), std::vector<Entry>(w.log.begin() + static_cast<long>(prev), w.log.begin() + static_cast<long>(prev + n)), Index(w.chosen), me}); }
      else if (kind < 84 && w.chosen > raft.commit().value()) { const std::uint64_t at = raft.commit().value() + 1 + rng.below(w.chosen - raft.commit().value()); ++st.installs; step(w.leader(), w.term, InstallSnapshot{Snapshot{Index(at), w.log[at - 1].term, image(at, w.hash[at], rng.below(900))}, me}); }
      if (rng.below(4) != 0 && raft.has_ready()) { queue.take(raft, q, told, machine); if (!q.queued.empty() && q.queued.back().seq > q.done) ++st.applied_ahead; }
      need(raft.applied().value() == machine.at || raft.has_ready(), "machine at " + str(machine.at) + ", raft at " + str(raft.applied().value()));
      const std::size_t before = q.queued.size(); if (queue.compact(raft, q, {.entries = every}, [&] { return image(machine.at, machine.hash, rng.below(900)); })) { ++st.cuts; st.cuts_ahead += before != 0; }
      if (rng.below(eager) == 0 && !q.queued.empty()) {
        std::vector<Write> batch; for (std::uint64_t n = 1 + rng.below(q.queued.size()); n; --n) { batch.push_back(std::move(q.queued.front())); q.queued.pop_front(); }
        bool snap = false, ent = false; for (auto& b : batch) { snap |= b.snapshot.has_value(); ent |= !b.entries.empty(); } st.mixed += snap && ent; ++st.batches; disk = points.back();
        points = io::crash_points(root.path(), disk, [&] { bool pending = false; for (Write& b : batch) { (thread.*stage_of())(io::StorageWork{.seq = b.seq, .state = b.state, .snapshot = b.snapshot, .entries = b.entries}, pending); pending = true; } storage->sync(); });
        if (rng.below(12) == 0) { dead = true; ++st.crashes; lose(); break; }
        q.done = batch.back().seq; queue.release(raft, q, told);
      }
    }
    if (!dead) { points = {points.back()}; ++st.crashes; lose(); }
  }
}
int main(int, char** a) {
  const std::uint64_t first = std::stoull(a[1]), seeds = std::stoull(a[2]); std::uint64_t failed = 0;
  for (std::uint64_t s = first; s < first + seeds; ++s) try { run(s); } catch (const Bad& b) { if (++failed <= 10) std::cout << "FAIL seed=" << s << " " << b.what << std::endl; }
  std::cout << "CRASHPROBE seeds=" << first << "+" << seeds << " failed=" << failed << " lives=" << st.lives << " batches=" << st.batches << " mixed_batches=" << st.mixed << " crashes=" << st.crashes << " power_losses=" << st.losses << " crashed_opens=" << st.open_crashes << " installs=" << st.installs << " cuts=" << st.cuts << " cuts_ahead_of_disk=" << st.cuts_ahead << " applied=" << st.applied << " acks=" << st.acks << " votes=" << st.votes << " promises_checked=" << st.promises_checked << " replaced_below_a_snapshot=" << st.replaced << std::endl;
  return failed != 0;
}
