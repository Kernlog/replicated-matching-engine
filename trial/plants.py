#!/usr/bin/env python3
"""plants.py <bug>: puts one bug of the reviewer's own into the tree. plants.py list"""
import pathlib, sys
R, N, S, D, M, SC = 'consensus/raft.cpp', 'consensus/node.hpp', 'io/storage_thread.cpp', 'io/disk_storage.cpp', 'node/node.cpp', 'sim/storage.cpp'
B = {
 # the leader reports its whole log durable, not the batch that was synced
 'own_match_is_last_index': [(N, '        raft.persisted(held.last->first);', '        raft.persisted(raft.log().last_index());')],
 # a Ready that writes nothing lets its replies go at once
 'reply_without_write_not_held': [(N, '    if (!raft.recovering() && !recovery_seq_) {', '    if (!ready.hard_state && !ready.snapshot && !held.last) {\n      for (Message& message : held.replies) {\n        transport.send(std::move(message));\n      }\n      held.replies.clear();\n    }\n    if (!raft.recovering() && !recovery_seq_) {')],
 # a request for votes leaves before the vote for itself is durable
 'vote_request_not_held': [(N, '      if (std::holds_alternative<AppendRequest>(message.body) ||', '      if (std::holds_alternative<AppendRequest>(message.body) || std::holds_alternative<VoteRequest>(message.body) ||')],
 # an answer to an installed snapshot does not wait for the snapshot
 'snapshot_ack_not_held': [(N, '      held.seq = seq_;\n', '      held.seq = ready.snapshot ? 0 : seq_;\n')],
 # a cut counts as durable up to the end of the log
 'cut_counts_as_persisted': [(R, '  log_.compact(applied_);\n', '  log_.compact(applied_);\n  persisted_ = log_.last_index();\n')],
 # the storage thread no longer syncs earlier entries before a snapshot
 'snapshot_before_its_entries': [(S, '    if (pending) {\n      storage_.sync();\n      ++stats_.syncs;\n    }\n', '    static_cast<void>(pending);\n'), (D, '  RME_ASSERT(pending_entries_.empty());\n', '')],
 # the mark is written, and may be durable, before the snapshot file
 'mark_before_snapshot_file': [(D, '    write_atomic(snapshot_path_, bytes);\n    wal_.mark_snapshot(snapshot.index, snapshot.term);\n', '    wal_.mark_snapshot(snapshot.index, snapshot.term);\n    wal_.sync();\n    write_atomic(snapshot_path_, bytes);\n')],
 # the core waits for room in the ring again
 'core_blocks_on_full_ring': [(M, '    if (raft_.has_ready() && !storage_thread().full()) {', '    if (raft_.has_ready()) {')],
 # the marker of a lost disk goes before what ended recovery is durable
 'marker_goes_early': [(M, '  if (!recovering_ || !readies_.recovery_durable(Disk{this})) {', '  if (!recovering_ || raft_.recovering()) {')],
}
if sys.argv[1] == 'list': print(' '.join(B)); sys.exit()
for f, a, b in B[sys.argv[1]]:
    p = pathlib.Path(f); s = p.read_text(); assert s.count(a) == 1, (sys.argv[1], f, s.count(a)); p.write_text(s.replace(a, b))
