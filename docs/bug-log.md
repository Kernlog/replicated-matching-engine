# Bug log

Every bug found by fuzzing, the simulator or chaos runs, with the seed that found it and the test that keeps it fixed.

## B-001: leader log grows without bound under overload
- Found by: sim seeds 59, 161, 239, 291, 446, 463 once the swarm varied Raft knobs (1 entry per append, inflight window 1-3, latency up to 40, proposals near every tick); liveness after heal
- Symptom: no node applied past the heal-time log end within 20,000 time units; seed 161 accepted 32,360 commands while only 13,148 were applied
- Root cause: `propose` accepted every command on the leader regardless of how far commit lagged, so under sustained overload the uncommitted suffix (and its memory) grew without limit and recovery meant draining all of it at the replication rate
- Fix: the leader refuses proposals once it holds `max_uncommitted_entries` (256) uncommitted entries; clients see backpressure and retry
- Regression: `BatchingTest.LeaderRefusesProposalsPastTheUncommittedLimit`; the six seeds run in the sim suite

## B-002: leader re-sends the same entries forever to a wiped follower
- Found by: the simulator's wipe fault while lost-state recovery was being built
- Symptom: a follower that lost its disk rejected every AppendEntries; the leader never moved `next` below `match + 1`, so the same batch went out on every heartbeat
- Root cause: on a rejection the leader clamped `next` to at least `match + 1`, trusting a match the follower no longer had
- Fix: a rejection hinting at or below `match` lowers `match`, since the follower provably lost that prefix
- Regression: `RecoveryTest.WipedFollowerCatchesUpAndRejoins`

## B-003: a recovering node never finishes recovery
- Found by: simulator seeds with wipes and PreVote
- Symptom: a wiped node stayed in recovery for the rest of the run
- Root cause: its term probes were sent from the election timer, which every heartbeat from the leader reset, so it never learned every peer's term
- Fix: probes run on their own cadence, independent of the election timer
- Regression: `RecoveryTest.RecoveringNodeNeverCampaignsAndOnlyProbesTerms`

## B-004: hintless rejection underflows the follower's match
- Found by: sim seed 29 (assertion in the snapshot path)
- Symptom: `match` became `0 - 1`, and the leader tried to send a snapshot for an index below its log
- Root cause: a rejection without a conflict hint (`conflict_index == 0`) went through the hint path and computed `hint - 1`
- Fix: a rejection without a hint leaves progress alone; the next heartbeat probes again
- Regression: `RecoveryTest.HintlessRejectionLeavesProgressAlone`; seed 29 in the sim suite

## B-005: a recovered node helps elect a leader missing committed entries
- Found by: 10,000 swarm seeds with wipes: 36 leader-completeness violations
- Symptom: a new leader lacked an entry an earlier leader had committed
- Root cause: recovery ended once the node caught up to a leader's commit index, but a fresh leader's commit index can trail entries an earlier leader already committed, so the node could vote again before it held them
- Fix: recovery ends only on an AppendEntries whose commit index points at an entry of the leader's own term
- Regression: `RecoveryTest.RecoveryWaitsForALeaderCommitInItsOwnTerm`; 10,000 swarm seeds with 0 violations

## B-006: the chaos audit reported retried commands as lost acks (checker bug)
- Found by: the first Docker kill run (seed 1): 2 violations out of 33,551 acks
- Symptom: an acked (session, seq) was not in any log at the acked index
- Root cause: a resend of a command that had already executed is acked as a duplicate with the resend's log index; the audit compared that index with the original execution
- Fix: the history records duplicate acks separately; the audit matches them by events digest at any index and Porcupine leaves their position open
- Regression: every chaos run since (kill and partition seeds, 0 violations)

## B-007: a leader at its uncommitted limit dropped commands, poisoning pipelined sessions
- Found by: the open-loop load generator at 50k commands/s on three local nodes
- Symptom: 165 of 400,000 commands were never acked and 107,000 later ones came back out of order
- Root cause: when `Raft::propose` refused a command at `max_uncommitted_entries`, the node dropped it; the session's next seq then skipped one, so the replica rejected every later command of that session
- Fix: the core keeps the refused command and stops draining until Raft takes it, so the full ring pushes back on the gateway and TCP
- Regression: `Node.LeaderAtItsUncommittedLimitHoldsCommandsInsteadOfDroppingThem`

## B-008: a stale leader commits over a newer term through a follower that lost its disk
- Found by: nightly sim, seed 97276 (100,000-seed run; PreVote and CheckQuorum off, wipes on)
- Symptom: node 1 applied a different entry at index 3079 than the committed one, and 15 client commands took effect twice, at 3079 and at 3081
- Root cause: a leader cut off in term 72 kept replicating. Nodes 2 and 3 committed term 73 entries at 3079-3082; then node 3's disk was wiped and node 2 crashed. Recovering node 3 could not vote, but it still acknowledged node 1's conflicting term-72 entries, and node 1 counted those acks toward a majority and committed over term 73's entries
- Fix: a recovering node marks its AppendEntries acks as recovering; the leader keeps replicating to it but leaves its match out of the commit quorum until recovery ends
- Regression: `RecoveryTest.StaleLeaderCannotCommitThroughARecoveringFollower` (commit index reaches 6 without the fix, stays at 4 with it), `RecoveryTest.RecoveringFollowerMarksItsAcks`; seed 97276 passes

## B-009: node shutdown hangs once the gateway stops draining acks
- Found by: TSan on #103; `Node.WipedFollowerRecoversAndClearsItsMarker` ran into the 1,500 s CTest timeout
- Symptom: the core thread spun forever inside the ack hand-off, so stopping the node never returned; the test harness had also already destroyed the gateway, and TSan reported the core writing into its freed queue
- Root cause: the core pushed every outcome into the gateway's SPSC ring with a blocking push. Shutdown stops the gateway before the node, so after 8,192 queued acks nothing drained the ring
- Fix: the core drops an ack the ring cannot take (the client's resend of that seq returns the cached result); the test cluster stops the gateway thread, then the node, and frees the gateway last
- Regression: `Gateway.StoppedGatewayDropsAcksInsteadOfBlockingTheCore`

## B-014: the lost-state marker was removed before the recovered state was durable
- Found by: reading the node's core loop; the simulator runs the synchronous `process_ready`, where a Ready is durable before the next step, so it cannot reach this
- Symptom: `LOST_STATE` was gone while the term, vote and entries that ended recovery were still queued for the storage thread. A crash in that window restarts the node with neither the marker nor the state, free to vote in terms it already voted in and without entries it helped commit
- Root cause: the core removed the marker as soon as `Raft::recovering()` turned false, which happens inside `step()`, before the Ready that carries that state is even handed to storage
- Fix: when Raft leaves recovery the core notes the sequence number of the last storage work handed out, and removes the marker once storage reports it synced; `NodeStatus::recovering` stays true until then
- Regression: `Node.LostStateMarkerOutlivesTheWritesRecoveryDependsOn` (holds the disk back while recovery completes; without the fix the marker is already gone)

## B-015: the log was not compacted while the node stayed busy
- Found by: reading the node's core loop, then the open-loop load generator at 20k commands/s on three local nodes: with `--snapshot-every 1000` the leader got more than 28,000 entries past its last snapshot
- Symptom: the in-memory log and the WAL grew for as long as writes kept overlapping; compaction ran only when the pipeline happened to drain
- Root cause: compaction cut the log at Raft's applied index, which runs ahead of the replica while applies wait for storage, so it had to wait until nothing was held. Under steady load the next write is queued before the last one syncs, and that moment need never come
- Fix: the log is cut at the replica's applied index (`Raft::compact` takes the index); entries are applied only after storage has synced them, so everything dropped is durable. A leader holds the cut back for up to one more interval while a follower still has to be sent those entries, which would otherwise cost that follower a snapshot
- Regression: `Node.CompactsWhileWritesAreAlwaysInFlight` (the disk never syncs a batch until later entries wait behind it; without the fix the snapshot index stays at 0), `Node.DownFollowerHoldsTheCutBackOneIntervalAtMost`

## B-019: messages that outlive a lost disk are taken for messages of the node that replaced it
- Found by: review of the snapshot resend change; then the simulator, once late messages could cross a wipe and it checked commit quorums and recovery directly: 33 of 1,961 seeds
- Symptom: a leader commits an entry that only it and a recovering follower hold (seeds 76 and 96), or a wiped node votes again without an entry it had helped commit (seeds 175 and 251)
- Root cause: nothing told one run of a node from the next. A late ack of the earlier run cleared `recovering` or raised `match` for a node that no longer held the entry, and a commit index or a term sent before the loss could end recovery although it said nothing about what the node did in between. A vote given to the earlier run's log could also elect the new one
- Fix: every start of a node draws a unique incarnation. A request names the run it is meant for and the answer repeats it, so the leader drops acks that answer an earlier run and starts over for a new one, votes count only for the run that asked, and recovery ends only on terms and a commit index sent to this run. The Raft frame type is now 2, so all nodes must be upgraded together
- Regression: `RecoveryTest.LateAckFromAnEarlierRun*`, `RecoveryTest.TrafficMeantForAnEarlierRunCannotEndRecovery`, `RecoveryTest.TermsToldToAnEarlierRunCannotEndRecovery`, `RecoveryTest.VoteForAnEarlierRunDoesNotElectThisOne`; the four seeds in the sim suite
