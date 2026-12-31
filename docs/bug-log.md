# Bug log

Every bug found by fuzzing, the simulator or chaos runs, with the seed that found it and the test that keeps it fixed.

## B-001: leader log grows without bound under overload
- Found by: sim seeds 59, 161, 239, 291, 446, 463 once the swarm varied Raft knobs (1 entry per append, inflight window 1-3, latency up to 40, proposals near every tick); liveness after heal
- Symptom: no node applied past the heal-time log end within 20,000 time units; seed 161 accepted 32,360 commands while only 13,148 were applied
- Root cause: `propose` accepted every command on the leader regardless of how far commit lagged, so under sustained overload the uncommitted suffix (and its memory) grew without limit and recovery meant draining all of it at the replication rate
- Fix: the leader refuses proposals once it holds `max_uncommitted_entries` (256) uncommitted entries; clients see backpressure and retry
- Regression: `BatchingTest.LeaderRefusesProposalsPastTheUncommittedLimit`; the six seeds run in the sim suite. Since the simulator gained slow storage they no longer reach the bug; seed 2025 does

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
- Regression: `RecoveryTest.HintlessRejectionLeavesProgressAlone`; seed 29 in the sim suite, and seed 2136, which gets stuck when only the guard is removed from today's code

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
- Regression: `RecoveryTest.StaleLeaderCannotCommitThroughARecoveringFollower` (commit index reaches 6 without the fix, stays at 4 with it), `RecoveryTest.RecoveringFollowerMarksItsAcks`; seeds 43, 251 and 291 in the sim suite reach the bug. Since snapshots leave at once seed 97276 no longer does

## B-009: node shutdown hangs once the gateway stops draining acks
- Found by: TSan on #103; `Node.WipedFollowerRecoversAndClearsItsMarker` ran into the 1,500 s CTest timeout
- Symptom: the core thread spun forever inside the ack hand-off, so stopping the node never returned; the test harness had also already destroyed the gateway, and TSan reported the core writing into its freed queue
- Root cause: the core pushed every outcome into the gateway's SPSC ring with a blocking push. Shutdown stops the gateway before the node, so after 8,192 queued acks nothing drained the ring
- Fix: the core drops an ack the ring cannot take (the client's resend of that seq returns the cached result); the test cluster stops the gateway thread, then the node, and frees the gateway last
- Regression: `StalledGateway.DropsAcksInsteadOfBlockingTheCore`

## B-010: the chaos audit aborted on any run fast enough to snapshot (checker bug)
- Found by: 11 chaos nightlies on faster hosted runners
- Symptom: `terminate called ... holds a snapshot; the audit needs the whole log` for every run past 100,000 entries, so no run in which nodes compacted was ever audited
- Root cause: the chaos cluster ran with the default snapshot interval while the audit could only replay a log from index 1
- Fix: runs choose their interval: 0 keeps whole logs, 1,000 lets nodes compact many times per run; the audit rebuilds the committed log from the WAL files, checks each snapshot against its replay, and refuses a run whose committed log has a hole or in which no node compacted
- Regression: `AuditTest.*` seeds lost acks, double executions, diverged books and diverged logs; without snapshots the audit sees a double execution or diverged book only in what a leader acked, with them also in any node's snapshot

## B-011: a crash between a snapshot and its WAL mark breaks the node's log
- Found by: reading the storage path while making the chaos audit cover compacting nodes, then reproduced by killing `DiskStorage::sync` at every write
- Symptom: the node restarts once and goes on; the next open either refuses with `wal entry 11 after 3`, or, when the old log reached past the snapshot at another term, silently drops the synced entries written since
- Root cause: on open, a snapshot newer than the WAL's last mark was applied to the recovered log in memory only, so later entries were appended behind a log the snapshot had replaced
- Fix: opening writes the missing mark before anything can be appended. A directory already written past the gap opens too, because everything missing sits below the snapshot; one whose old log overlaps entries of the snapshot's term or later is refused (B-018)
- Regression: `DiskStorageCrash.*` (a kill and a power loss at every write of a snapshot's sync and of the open that repairs it), `UnmarkedSnapshot.*`

## B-012: synced entries deleted after a crash during a segment roll
- Found by: the crash-point tests for B-011
- Symptom: entries that were written and synced after a restart are gone at the next open
- Root cause: a crash right after a roll leaves an empty segment. If the first record written there after the restart is smaller than the one that caused the roll, it would have fit in the segment before, which replay takes as proof that that segment lost its tail, and it deletes the newer one
- Fix: opening removes a last segment without a whole record and goes on in the one before it
- Regression: `WalCrash.CrashAnywhereInARollKeepsWhatIsSyncedAfterwards`

## B-013: a power loss during a segment roll leaves a log that does not open
- Found by: the crash-point tests for B-011
- Symptom: `wal entry 6 after 3` on open, though only unsynced entries were lost
- Root cause: a full segment was synced only with the next batch sync, so records of the segment after it could reach the disk first
- Fix: rolling syncs the full segment before creating the next one
- Regression: `WalCrash.PowerLossDuringARollKeepsAWholePrefix`

## B-014: the lost-state marker was removed before the recovered state was durable
- Found by: reading the node's core loop; the simulator made every Ready durable before the next step then, so it could not reach this
- Symptom: `LOST_STATE` was gone while the term, vote and entries that ended recovery were still queued for the storage thread. A crash in that window restarts the node with neither the marker nor the state, free to vote in terms it already voted in and without entries it helped commit
- Root cause: the core removed the marker as soon as `Raft::recovering()` turned false, which happens inside `step()`, before the Ready that carries that state is even handed to storage
- Fix: when Raft leaves recovery the core notes the sequence number of the last storage work handed out, and removes the marker once storage reports it synced; `NodeStatus::recovering` stays true until then
- Regression: `Node.LostStateMarkerOutlivesTheWritesRecoveryDependsOn` (holds the disk back while recovery completes; without the fix the marker is already gone); the simulator runs the same code since it gained slow storage, and seed 43 fails without the fix

## B-015: the log was not compacted while the node stayed busy
- Found by: reading the node's core loop, then the open-loop load generator at 20k commands/s on three local nodes: with `--snapshot-every 1000` the leader got more than 28,000 entries past its last snapshot
- Symptom: the in-memory log and the WAL grew for as long as writes kept overlapping; compaction ran only when the pipeline happened to drain
- Root cause: compaction cut the log at Raft's applied index, which runs ahead of the replica while applies wait for storage, so it had to wait until nothing was held. Under steady load the next write is queued before the last one syncs, and that moment need never come
- Fix: the log is cut at the replica's applied index (`Raft::compact` takes the index); entries are applied only after storage has synced them, so everything dropped is durable. A leader holds the cut back for up to one more interval while a follower still has to be sent those entries, which would otherwise cost that follower a snapshot
- Regression: `Node.CompactsWhileWritesAreAlwaysInFlight` (the disk never syncs a batch until later entries wait behind it; without the fix the snapshot index stays at 0), `Node.DownFollowerHoldsTheCutBackOneIntervalAtMost`

## B-016: an old snapshot mark clears synced entries on replay
- Found by: review of the fixes for B-011 to B-013; no crash is needed
- Symptom: with 1..14 synced and snapshots taken at 1 and then 13, the node reopens at snapshot 13 with an empty log. With more entries after that it refuses to open instead
- Root cause: replay decides whether the log held a mark's entry by looking for that entry. The second snapshot can release the segment that has it while the first mark sits in a later one, so replay took the first snapshot for one installed over another log and cleared everything
- Fix: a mark whose entry lies before the first segment still there no longer clears the log. The latest mark's entry is never released, so that mark still decides
- Regression: `DiskStorage.KeepsEntriesAfterAMarkWhoseOwnEntryWasReleased`, `CrashFuzz.NothingActedOnIsEverLost`

## B-017: a restarted node acts on state that a power loss can still take back
- Found by: the same review
- Symptom: a node killed between a write and its sync finds the write again on restart and acts on it. After a power loss it is gone: a vote in term 5 falls back to term 4, so the node can vote twice in term 5, and entries it acknowledged disappear. A node rebuilding a lost disk can finish recovery and drop its `LOST_STATE` marker on such entries, and then lose them with nothing left to keep it out of quorums
- Root cause: open read the page cache and Raft took what it returned for durable, but nothing had synced it
- Fix: open syncs the data directory, the WAL directory and every file in them before reading any of it; the first open also makes the new directories themselves durable
- Regression: `DiskStorageCrash.AVoteTheNodeActsOnOutlivesALaterPowerLoss`, `DiskStorageCrash.EntriesOutliveTheMarkerOfAFinishedRecovery`, `DiskStorageCrash.TheFirstOpenMakesTheDirectoryItselfDurable`, `CrashFuzz.NothingActedOnIsEverLost`

## B-018: open deletes synced entries when it misreads a damaged log
- Found by: the same review
- Symptom: with one segment missing, or a zeroed sector in a full one, a synced 1..60 opens as a short prefix and the later segments are deleted. Lowering the segment size, or a directory damaged by B-011 or B-012, loses entries the same way
- Root cause: replay took every irregular segment for the torn end of the log, and never checked that segment numbers are consecutive. Releasing several segments under one directory sync could itself leave such a hole after a power loss
- Fix: only the last segment may be torn; anything else is refused with advice to rebuild the node with `--lost-state`. Each release is synced before the next, and a reopened segment is filled to its real size
- Regression: `DiskStorage.Refuses*`, `DiskStorage.KeepsEveryEntryWhenTheSegmentSizeChanges`, `UnmarkedSnapshot.RefusesEntriesThatMayFollowTheSnapshot`

## B-019: messages that outlive a lost disk are taken for messages of the node that replaced it
- Found by: review of the snapshot resend change; then the simulator, once late messages could cross a wipe and it checked commit quorums and recovery directly: 33 of 1,961 seeds
- Symptom: a leader commits an entry that only it and a recovering follower hold (seeds 76 and 96), or a wiped node votes again without an entry it had helped commit (seeds 175 and 251)
- Root cause: nothing told one run of a node from the next. A late ack of the earlier run cleared `recovering` or raised `match` for a node that no longer held the entry, and a commit index or a term sent before the loss could end recovery although it said nothing about what the node did in between. A vote given to the earlier run's log could also elect the new one
- Fix: every start of a node draws a unique incarnation. A request names the run it is meant for and the answer repeats it, so the leader drops acks that answer an earlier run and starts over for a new one, votes count only for the run that asked, and recovery ends only on terms and a commit index sent to this run. The Raft frame type is now 2, so all nodes must be upgraded together
- Regression: `RecoveryTest.LateAckFromAnEarlierRun*`, `RecoveryTest.TrafficMeantForAnEarlierRunCannotEndRecovery`, `RecoveryTest.TermsToldToAnEarlierRunCannotEndRecovery`, `RecoveryTest.VoteForAnEarlierRunDoesNotElectThisOne`; the four seeds in the sim suite. Of these only 251 still reaches the bug since later changes to timing, for the commit; seed 294 does for the recovery

## B-020: a node that lost its hard state file starts over at term 0 and can vote twice
- Found by: review of B-016 to B-018
- Symptom: with `hard_state` deleted, or an older copy put back, the node opens its log as usual and forgets the vote it cast in a newer term
- Root cause: open took a missing file for a new node's and never compared the term with the log, although the hard state is always durable before any entry of its term
- Fix: open refuses a hard state older than the newest term of any WAL record or of the snapshot, counting records that were replaced or compacted since. A vote in a term the log never reached, and a stale file of the right term with another vote, still go unnoticed
- Regression: `DiskStorage.RefusesAHardStateOlderThanTheLog`, `DiskStorage.RefusesAHardStateOlderThanWhatTheLogDropped`, `DiskStorage.RefusesAHardStateOlderThanAnUnmarkedSnapshot`

## B-021: entries whose fsync failed come back as durable after a restart
- Found by: review of B-017, then reproduced on Linux 6.8 with ext4 on a disk that fails writes to the WAL
- Symptom: `fdatasync: Input/output error` ends the process, and after a restart the node opens with the entries that failed to sync and acts on them. Once the page cache is dropped they are gone: 1..120 reads back as 1..100
- Root cause: the kernel reports a failed write once and marks its pages clean. Open synced the files again and took success for proof, though nothing was written
- Fix: open writes the last segment over itself before syncing it, zeroes past the end included. Earlier segments cannot be affected, since the next one is only created after a successful sync, and neither can the hard state or snapshot, which are renamed into place only after theirs
- Regression: `DiskStorageCrash.EntriesOfAFailedSyncAreWrittenAgainAfterARestart`, `DiskStorageCrash.TornTailWhoseZeroesFailedToSyncStaysGone`, `StorageThreadDeathTest.AFailedSyncStopsTheProcess`, and `CrashFuzz.NothingActedOnIsEverLost`, which now fails syncs too

## B-022: damage in the last WAL segment is cut off as a torn write
- Found by: review of B-018
- Symptom: with 1..40 synced one by one and one sector of the last segment zeroed since, the node opens with a prefix of the log and erases the rest
- Root cause: an unwritten sector is how a torn write shows, and nothing on disk said which part of the segment had been synced
- Fix: every record carries how much of its segment was synced before it was written. When an intact record after the damage says its place was synced, open refuses. Damage to the last batch, or that leaves no intact record behind it, still reads as a torn write
- Regression: `DiskStorage.RefusesAnUnwrittenSectorInTheSyncedPartOfTheLastSegment`, `DiskStorage.RefusesALastSegmentThatLostItsSyncedStart`, `DiskStorage.OpensALogWhoseRecordsDoNotSayWhatWasSynced`

## B-023: a second process on a data directory can erase synced entries
- Found by: review of B-021, whose fix writes the last segment over itself on open
- Symptom: a second node or an audit opens a directory that a node is using. With the node at 1..5 when the other one reads the last segment, and at 1..9 when it writes that back, the log is 1..5 again
- Root cause: nothing kept two processes out of one directory, although open repairs files in place and both append to the same segment
- Fix: open takes an exclusive lock on the directory before reading it, holds it until the storage closes, and refuses if another process has it. The kernel releases it when the owner dies
- Regression: `DiskStorage.RefusesADirectoryThatIsOpen`, `DiskStorage.AKilledOwnerLeavesItsDirectoryFree`, `AuditTest.ARunningNodesDirectoryIsLeftAlone`

## B-024: a client that does not read its acks fills the leader's memory
- Found by: a load client that sent commands without reading; the leader grew from 17 MB to 1.4 GB in 10 seconds
- Symptom: the leader's memory grows by the size of every ack the client leaves unread, until the node is killed
- Root cause: the gateway kept reading and submitting a connection's commands whatever its client had yet to take, and queued every ack without a limit. Stopping to read is not enough on its own: commands already in the pipeline still owe their acks, and resending one 64-byte command can owe megabytes again. The ring that carries acks from the core was bounded by their number, not their size, on every node
- Fix: each connection has a bound of its own. It is not read while more than 256 KB wait for its client or 16,384 of its commands are unanswered, and it is closed past 16 MB; acks that an earlier connection of its sessions is still owed may take up half of that. The core drops an ack that would take the ring past 16 MB, as it does when the ring is full. A connection also gets one snapshot at a time, and is closed for a frame longer than any client sends. Nothing bounds the number of connections, so the total is that many times a connection's share
- Regression: `GatewayBacklog.*`, `StalledGateway.LargeAcksCannotFillTheRing`, `Gateway.UnansweredCommandsDoNotKeepAClientFromItsRedirect`

## B-025: resending one command with a large result exhausts memory on every node and costs the leader its place
- Found by: a load client that swept 20,000 resting orders with one command and then resent it, while the gateway's ack backlog was being fixed
- Symptom: all three nodes grew to 1 GB, and their core threads spent up to 3 seconds applying what was already committed, so leaders kept changing
- Root cause: a session keeps the result of its last command, and every resend copied it. One 48-byte resend of a full book's sweep asks for 2.6 MB, an entry has room for 1,365 of them, and `Replica::apply` held an entry's results together before the node passed them on, copied again. Followers did the same for clients they do not have
- Fix: `Replica::apply` lends each outcome for one call, as a view of the events the session already holds. The gateway copies only an ack it will queue: some connection has the session, and the ring has room. Log, snapshots, hashes and acks are unchanged
- Regression: `Node.HoldsOneResultAtATimeHoweverManyAnEntryAsksFor`, `ReplicaTest.AResultOutlivesTheCommandsThatFollowIt`, `StalledGateway.QueuesNothingForASessionWithoutAConnection`, `Gateway.QueuesNothingForASessionWhoseConnectionClosed`, `Gateway.ClosingOtherSessionsConnectionsKeepsASessionsAcks`

## B-026: clients can take every open file of a node, and fill its memory between them
- Found by: review of B-024, whose bounds are per connection
- Symptom: one client that named 400,000 sessions had the gateway hold 400,000 routes, and every client that does not read costs megabytes, with no end to how many may connect. Once the node is out of files the gateway spins on accept, and the node cannot open its next WAL segment
- Root cause: the gateway accepted every connection, took any number for a session, and had no bound over all connections. A client whose host is gone kept its connection until TCP gave up, or for ever if nothing was being sent. A failed accept was tried again at once, and the connection it failed on was still there
- Fix: a limit on clients, which leaves the node its files; on the sessions of one connection; and on the replies that all clients leave unread. The kernel closes a connection whose client takes nothing for 15 seconds or does not answer keepalives, and a failed accept is tried again after 100 ms
- Regression: `GatewayLimits.*`

## B-027: a leader sends the same entries again and again to a follower on a slow link
- Found by: review of the byte limit on the log, in a model of a follower that returns over a link four times as fast as the commit rate; then on three real nodes with 64 KB entries
- Symptom: the follower takes many times longer to catch up, or never does. On real nodes 9 of 14 returns had not finished after a minute, against at most 2.4 s with the fix, and the leader sent up to 3.5 GB of repeats with 1.9 GB queued
- Root cause: the leader took a slow link for a lossy one. When acks did not advance for an election timeout, which a full window of large entries needs to drain, it went back to the last ack and sent the window again, and while probing it sent a whole batch on every heartbeat. A snapshot counted as lost when acks for entries queued ahead of it kept arriving
- Fix: links keep order, so the leader asks instead. An empty request right behind the last entry is answered only after everything before it arrived or was lost, and entries go out again only when the follower says they are missing. Only an answer to a heartbeat sent behind a snapshot counts toward the snapshot being lost
- Regression: `SlowLinkTest.*`

## B-028: snapshot requests hold the core and fill the leader's memory
- Found by: review of B-026, whose limits leave out snapshot requests
- Symptom: 500 clients that each ask a leader with 1,000,000 sessions for a snapshot take it to 4.7 GB, and other clients wait 87 s. With 200,000 sessions it is 1.4 GB and 20 s, and the leader loses its place either way
- Root cause: a client was held to one request at a time, but each request had an image built for it on the core thread, all that were waiting one after another, and each client was sent a copy of its own. Finished images waited for the gateway thread without being counted
- Fix: one snapshot is built at a time, for all that asked before it was begun, and the core then does other work for nine times as long. Its bytes are shared by the clients and count once among the replies not taken. When a new one takes those past their limit, clients that have not taken all of an earlier one are disconnected
- Regression: `GatewaySnapshots.*`

## B-029: a large replicated state ends every node, for good
- Found by: an attack on B-028 with 2,200,000 sessions
- Symptom: a node aborts in `encode_frame` as soon as its snapshot has to be sent, to a client or to a follower that was away. The next leader sends the same follower the same snapshot and aborts as well, and starting the nodes again repeats it, so the cluster does not come back
- Root cause: a frame holds 64 MB and nothing kept a snapshot below that. One entry can register over a thousand sessions, so the TTL of 2^20 entries does not bound their number, and each session stores its last result, which can hold an event for every order of the book: 26 sessions that each swept a full one are enough
- Fix: the replica forgets the least recently used session past 524,288 of them, and drops the least recently used results past 524,288 events, which keeps the largest snapshot at 38 MB. The rule changes what an entry does, so the Raft frame type is now 3 and all nodes must be upgraded together
- Regression: `StateLimits.*`, `Protocol.TheLargestStateFitsAFrame`, `ClusterTest.ReplicasAgreeOnWhatTheyForgetAtTheirLimits`, and a quarter of the simulator's seeds

## B-030: one gap in a follower's log makes the leader send a window again for every request behind it
- Found by: review of the fix for B-027, on three real nodes with a link of 30 ms that drops five times: up to 147 MB of 64 KB entries sent again
- Symptom: after a dropped connection the leader repeats entries the follower already has, and the queue grows with every request that was on its way
- Root cause: every request behind the gap is refused, and the leader moved back for each refusal as if it were news. Heartbeats answered in between ended the probe, so each time it had sent a whole window again
- Fix: a refusal names the `prev_index` it answers. One at or past `next` was sent before the leader moved back and is ignored. So is one at or past the place it last moved back to, until an ack covers something sent since or an election timeout passes without one, which is how entries lost a second time are noticed. That timeout now also runs when only the end of a compacted log is missing; with nothing more to send, the leader would otherwise wait for good
- Regression: `SlowLinkTest.OneGapIsFilledOnce`, `SlowLinkTest.EachStepBackSendsOneBatch`, `SlowLinkTest.StepsBackThroughManyTermsOverALongLinkSendOneBatchEach`, `SlowLinkTest.NothingLostStaysLostOnAnIdleLeader`

## B-031: clients that take their replies slowly keep others from any large one
- Found by: review of B-026, then 112 clients that each took 4 KB a second
- Symptom: with 256 MB of replies unread, any client owed more than 256 KB was closed at its next reply. Clients that take a little now and then are never silent for 15 seconds, so they could hold those 256 MB for as long as they liked, and a connected client that read everything got 1 of 30 results of 2.4 MB
- Root cause: past the limit, the gateway closed whoever was served next, not whoever held the room
- Fix: it closes the client that takes its replies slowest, by what has left the kernel for it since they were sent, until the rest is within the limit, and never the one being served
- Regression: `GatewayLimits.AClientThatReadsGetsALargeResultWhileOthersHoldTheLimit`, `GatewayLimits.AClientOnASlowLinkOutlastsThoseThatTakeNothing`

## B-032: a leader whose disk hangs piles up snapshots for a follower that waits for one
- Found by: review of what a node keeps while its disk hangs, then a leader and a follower with an empty log in a test
- Symptom: the follower gets no snapshot for as long as the leader's disk hangs, and the leader keeps one more copy of it every 8 election timeouts: 40 to 48 in 30 seconds. The largest snapshot is 38 MB, so that would be 1.5 GB
- Root cause: a snapshot waited for the leader's own disk, but the heartbeats behind it did not. The follower answered them without having the snapshot, so the leader took it for lost and made another
- Fix: a snapshot leaves at once, like AppendEntries. It holds only committed entries, and the leader's term was durable before it won, so nothing in it depends on what the disk has yet to write
- Regression: `ReadyQueueTest.AFollowerGetsOneSnapshotWhileTheLeadersDiskHangs`, `ReadyQueueTest.AnInstalledSnapshotIsDurableBeforeTheNodeAsksForVotes`

## B-033: a leader whose disk hangs answers nobody and keeps the others from taking over
- Found by: holding back one disk of three in a test
- Symptom: with a healthy majority, no client is answered for as long as the leader's disk stalls, and a client gives up after its 30 seconds (4 of 4). The same stall on a follower costs 5 ms
- Root cause: heartbeats do not wait for the leader's disk, so the followers stay loyal and commit what it sends, but it applies and answers a committed entry only after everything it wrote before is on its own disk. Under load it was worse: with 1,024 writes waiting, the core thread waited for the disk as well. The heartbeats stopped and another node took over, but the old leader never heard of it and sent no client there
- Fix: once its disk has finished nothing for 10 election timeouts while a committed entry waits, the leader steps down, if enough of the others answer and hold everything it has committed, and so can go on without it. What waits can be an entry it has synced itself, behind a snapshot that hangs, so this goes by what is held back and not by how far the log is synced. The core no longer waits for room: Raft keeps its next writes and messages until there is some, and goes on ticking and listening
- Since then: a leader applies what is committed without its own disk, so it answers while that hangs and has nothing to hand over. Only the last part of the fix is still needed
- Regression: `Client.IsServedWhileTheLeadersDiskHangs`, `Gateway.RedirectsWhileTheLeadersDiskHangsUnderLoad`, `ReadyQueueTest.ALeaderAppliesWhatOthersCommittedWhileItsOwnDiskHangs`, `ClusterTest.ALeaderAnswersWhileItsOwnDiskHangs`; the simulator hangs one disk at a time in a quarter of its seeds, half of those with room for few writes, and counts the leaders that answer ahead of their disk

## B-034: a gateway cannot stop while its node takes no commands
- Found by: holding back the disk of a single node in a test
- Symptom: with the disk held and 12,000 commands sent, `Gateway::stop` had not returned after 5 seconds (3 of 3), and does not before the disk is back
- Root cause: a node that cannot commit leaves the ring of commands full. The gateway's thread waits for room in it and does not see that it is being stopped, and `stop` waits for that thread
- Fix: while it waits for room, the thread checks whether it is to stop. The command it holds is dropped with its connection, and the client resends it. A node itself still waits for its disk, so a process whose disk hangs has to be killed
- Regression: `Gateway.StopsWhileTheNodeHasNoRoomForCommands`
