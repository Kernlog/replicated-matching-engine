#include "sim/disk.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>

#include "core/assert.hpp"
#include "core/hash.hpp"

namespace rme::sim {

namespace {

std::uint64_t checksum(const consensus::Entry& entry) {
  Hasher hasher;
  hasher.add(entry.term.value());
  hasher.add(entry.index.value());
  hasher.add(static_cast<std::uint64_t>(entry.type));
  hasher.add(entry.data.size());
  for (const std::byte byte : entry.data) {
    hasher.add(static_cast<std::uint64_t>(byte));
  }
  return hasher.digest();
}

}  // namespace

void Disk::save(const consensus::HardState& state) {
  state_ = state;
}

std::size_t Disk::written_size() const {
  return tail_from_ ? *tail_from_ + tail_.size() : durable_.entries.size();
}

consensus::Term Disk::written_term(std::size_t at) const {
  if (tail_from_ && at >= *tail_from_) {
    return tail_[at - *tail_from_].term;
  }
  return at < durable_.entries.size() ? durable_.entries[at].term : consensus::Term(0);
}

void Disk::cut(std::size_t from) {
  if (!tail_from_ || from <= *tail_from_) {
    tail_from_ = from;
    tail_.clear();
  } else {
    tail_.resize(from - *tail_from_);
  }
}

void Disk::pad(std::size_t end) {
  while (written_size() < end) {
    consensus::Entry placeholder;
    placeholder.index = consensus::Index(written_size() + 1);
    tail_.push_back(std::move(placeholder));
  }
}

void Disk::save_snapshot(consensus::Snapshot snapshot) {
  const std::size_t at = snapshot.index.value();
  if (written_size() < at || written_term(at - 1) != snapshot.term) {
    cut(std::min(written_size(), at));
    pad(at);
  }
  snapshot_ = std::move(snapshot);
}

bool Disk::holds(consensus::Index index, consensus::Term term) const {
  if (durable_.snapshot && durable_.snapshot->index >= index) {
    return true;
  }
  const auto& entries = durable_.entries;
  return index.value() <= entries.size() && entries[index.value() - 1].term == term;
}

consensus::Index Disk::last_index() const {
  return std::max(durable_.snapshot ? durable_.snapshot->index : consensus::Index(0),
                  consensus::Index(durable_.entries.size()));
}

std::vector<consensus::Entry> Disk::log() const {
  const std::size_t from = durable_.snapshot ? durable_.snapshot->index.value() : 0;
  const auto begin = durable_.entries.begin() +
                     static_cast<std::ptrdiff_t>(std::min(from, durable_.entries.size()));
  return {begin, durable_.entries.end()};
}

void Disk::append(std::vector<consensus::Entry> entries) {
  RME_ASSERT(!entries.empty());
  const auto from = static_cast<std::size_t>(entries.front().index.value() - 1);
  const auto& snapshot = snapshot_ ? snapshot_ : durable_.snapshot;
  const std::size_t compacted = snapshot ? snapshot->index.value() : 0;
  RME_ASSERT(from <= std::max(written_size(), compacted));
  if (tail_from_) {
    pad(from);
  }
  cut(from);
  tail_.insert(tail_.end(), std::make_move_iterator(entries.begin()),
               std::make_move_iterator(entries.end()));
}

void Disk::sync() {
  if (armed_) {
    crash(*armed_);
    armed_.reset();
    crashed_ = true;
    return;
  }
  if (state_) {
    durable_.state = *state_;
  }
  if (snapshot_) {
    durable_.snapshot = std::move(snapshot_);
  }
  if (tail_from_) {
    persist(*tail_from_, tail_.size());
  }
  forget_unsynced();
}

void Disk::crash(Crash mode) {
  if (mode == Crash::kTornTail) {
    tear();
  }
  forget_unsynced();
}

void Disk::forget_unsynced() {
  state_.reset();
  snapshot_.reset();
  tail_from_.reset();
  tail_.clear();
}

void Disk::tear() {
  const std::size_t from = tail_from_.value_or(written_size());
  const std::size_t writes = (state_ ? 1U : 0U) + (snapshot_ ? 1U : 0U) + tail_.size();
  if (writes == 0) {
    return;
  }
  std::size_t kept = rng_.below(writes + 1);
  if (kept > 0 && state_) {
    durable_.state = *state_;
    --kept;
  }
  if (kept > 0 && snapshot_) {
    durable_.snapshot = std::move(snapshot_);
    --kept;
    // As on a real restart, a log that disagrees with the snapshot does not outlive it.
    if (const auto& snapshot = durable_.snapshot;
        snapshot && durable_.entries.size() > snapshot->index.value() &&
        durable_.entries[snapshot->index.value() - 1].term != snapshot->term) {
      persist(snapshot->index.value(), 0);
    }
  }
  if (kept > 0) {
    persist(from, kept);
  }
}

void Disk::persist(std::size_t from, std::size_t count) {
  const auto end = tail_.begin() + static_cast<std::ptrdiff_t>(count);
  durable_.entries.resize(from);
  durable_.entries.insert(durable_.entries.end(), std::make_move_iterator(tail_.begin()),
                          std::make_move_iterator(end));
  sums_.erase(sums_.lower_bound(from), sums_.end());
}

void Disk::corrupt(consensus::Index index) {
  RME_ASSERT(index > consensus::Index(0) && index.value() <= durable_.entries.size());
  consensus::Entry& entry = durable_.entries[index.value() - 1];
  sums_.try_emplace(index.value() - 1, checksum(entry));
  entry.term = consensus::Term(entry.term.value() ^ 1U);
}

std::optional<consensus::Index> Disk::corrupted() const {
  for (const auto& [at, sum] : sums_) {
    if (checksum(durable_.entries[at]) != sum) {
      return consensus::Index(at + 1);
    }
  }
  return std::nullopt;
}

}  // namespace rme::sim
