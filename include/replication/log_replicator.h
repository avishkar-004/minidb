/**
 * ============================================================================
 * FILE: log_replicator.h
 * ============================================================================
 * PURPOSE:
 *   Log Replicator -- bridges the Raft consensus layer with the existing
 *   Write-Ahead Log (WAL) system. This component is responsible for:
 *     1. Taking WAL records and proposing them through Raft
 *     2. Applying committed Raft entries back to the WAL on followers
 *     3. Ensuring consistent log shipping across the cluster
 *
 * WHY THIS FILE EXISTS:
 *   Raft operates on opaque "commands" (byte arrays). The Log Replicator
 *   translates between the domain-specific WAL records and Raft's generic
 *   log entries. It is the adapter between two subsystems:
 *
 *     WAL (transaction layer)  <-->  LogReplicator  <-->  Raft (consensus layer)
 *
 * WHAT YOU WILL LEARN:
 *   - How WAL-based replication works in practice
 *   - The relationship between consensus and state machine replication
 *   - Log shipping: sending WAL records from leader to followers
 *   - Consistency guarantees: when can a follower serve reads?
 *
 * LOG SHIPPING ARCHITECTURE:
 *
 *   LEADER:
 *     Client writes --> WAL.appendLogRecord() --> LogReplicator.replicate()
 *                                                       |
 *                                                  RaftNode.propose()
 *                                                       |
 *                                              (Raft replicates to followers)
 *                                                       |
 *                                              Committed (majority ACK)
 *                                                       |
 *                                              LogReplicator.applyCommitted()
 *                                                       |
 *                                              (leader confirms to client)
 *
 *   FOLLOWER:
 *     (Raft receives AppendEntries) --> committed entries available
 *                                           |
 *                                    LogReplicator.applyCommitted()
 *                                           |
 *                                    WAL.appendLogRecord() (on follower)
 *                                           |
 *                                    (follower can now serve reads for this data)
 *
 * COMPARISON WITH REAL SYSTEMS:
 *
 *   PostgreSQL Streaming Replication:
 *     - Leader sends WAL segments to standbys via walsender
 *     - Standbys replay WAL segments via walreceiver
 *     - Synchronous mode: leader waits for standby to confirm flush
 *     - Our LogReplicator is analogous to walsender + walreceiver, but
 *       we add Raft consensus for automatic leader election
 *
 *   MySQL Group Replication:
 *     - Uses Paxos-based protocol (not Raft, but similar concept)
 *     - Certifies transactions before applying
 *     - Our approach is simpler (WAL shipping through Raft)
 *
 *   CockroachDB:
 *     - Each range has its own Raft group
 *     - Raft log entries are KV mutations
 *     - Applied to RocksDB state machine
 *     - Our LogReplicator does the same for WAL records
 *
 * DESIGN DECISIONS:
 *   1. Serialize WAL LogRecord to bytes for Raft command (simple, debuggable)
 *   2. Apply committed entries in order (preserves WAL ordering guarantee)
 *   3. Leader and followers both apply committed entries through the same path
 *   4. No read-your-writes guarantee on followers (eventual consistency for reads)
 * ============================================================================
 */

#pragma once

#include "replication/raft.h"
#include "transaction/wal.h"
#include "common/types.h"
#include <vector>
#include <mutex>
#include <functional>
#include <atomic>
#include <queue>
#include <thread>

namespace minidb {

/**
 * ReplicationStatus -- status of a replicated log entry.
 *
 * Tracks the lifecycle of a WAL record as it moves through the Raft pipeline:
 *   PENDING    -> proposed to Raft, waiting for majority agreement
 *   COMMITTED  -> majority agreed, safe to apply
 *   APPLIED    -> applied to local state machine (WAL replayed)
 *   FAILED     -> replication failed (not leader, or leadership changed)
 */
enum class ReplicationStatus {
    PENDING,
    COMMITTED,
    APPLIED,
    FAILED
};

/**
 * LogReplicator -- manages WAL-to-Raft log shipping and application.
 *
 * THREAD SAFETY:
 *   All public methods are thread-safe (protected by internal mutex).
 *   The apply loop runs in a background thread, periodically checking
 *   for newly committed Raft entries and applying them.
 *
 * USAGE:
 *   // On the leader:
 *   LogReplicator replicator(raft_node, wal);
 *   replicator.start();
 *   replicator.replicate(wal_record);  // Proposes to Raft
 *
 *   // On followers:
 *   LogReplicator replicator(raft_node, wal);
 *   replicator.start();
 *   // Committed entries are applied automatically in the background
 */
class LogReplicator {
public:
    /**
     * Construct a LogReplicator.
     *
     * @param raft_node  The local Raft consensus node.
     * @param wal        The local Write-Ahead Log (for applying committed entries).
     *
     * WHY BOTH raft_node AND wal:
     *   - raft_node: The consensus layer (decides ordering, ensures agreement)
     *   - wal: The durability layer (persists committed operations to disk)
     *   Together they provide: consensus + durability = reliable replication.
     */
    LogReplicator(RaftNode* raft_node, WriteAheadLog* wal);

    /**
     * Destructor -- ensures clean shutdown of the apply loop.
     */
    ~LogReplicator();

    /**
     * Start the log replicator.
     *
     * Launches the background apply loop thread that periodically checks
     * for newly committed Raft entries and applies them to the WAL.
     */
    void start();

    /**
     * Stop the log replicator.
     *
     * Signals the apply loop to stop and joins the background thread.
     */
    void stop();

    /**
     * Replicate a WAL record through Raft (leader only).
     *
     * @param record The WAL LogRecord to replicate.
     * @return true if the record was proposed to Raft (node is leader),
     *         false if this node is not the leader.
     *
     * ALGORITHM:
     *   1. Serialize the LogRecord to bytes.
     *   2. Call raft_node->propose(bytes).
     *   3. If propose succeeds (we are leader), record is now in the Raft
     *      log and will be replicated to followers via AppendEntries.
     *   4. Return success/failure.
     *
     * IMPORTANT: This is an asynchronous operation. Returning true does NOT
     * mean the record is committed. It is only "proposed." The record becomes
     * committed when a majority of nodes have replicated it, which is detected
     * by the apply loop and applied to the WAL.
     *
     * WHY NOT SYNCHRONOUS:
     *   Raft needs network round-trips to achieve majority. Making this
     *   synchronous would block the caller for the duration of replication.
     *   Instead, the caller can check replication status or use a callback.
     *
     * EXAMPLE:
     *   LogRecord rec(txn_id, LogRecordType::INSERT, data);
     *   if (replicator.replicate(rec)) {
     *       // Proposed successfully -- will be committed eventually
     *   } else {
     *       // Not leader -- redirect to leader
     *   }
     */
    bool replicate(const LogRecord& record);

    /**
     * Get the number of entries pending replication (proposed but not committed).
     *
     * Useful for monitoring replication backlog and flow control.
     */
    size_t getPendingCount() const;

    /**
     * Get the number of entries applied to the local WAL.
     */
    uint64_t getAppliedCount() const;

    /**
     * Check if the replicator is healthy and running.
     */
    bool isRunning() const { return running_.load(); }

    /**
     * Register a callback invoked when entries are applied to the WAL.
     *
     * @param callback Function called with (number_of_entries_applied).
     *
     * Useful for the ReplicationManager to track progress and notify
     * clients when their writes are durable.
     */
    using ApplyCallbackFn = std::function<void(size_t entries_applied)>;
    void onEntriesApplied(ApplyCallbackFn callback);

private:
    /**
     * Serialize a WAL LogRecord to bytes for Raft.
     *
     * FORMAT:
     *   [LogRecordHeader: sizeof(LogRecordHeader) bytes]
     *   [data: header.size bytes]
     *
     * This is the same binary format used by the WAL itself, making
     * deserialization straightforward.
     */
    static std::vector<uint8_t> serializeLogRecord(const LogRecord& record);

    /**
     * Deserialize bytes from Raft back to a WAL LogRecord.
     *
     * Inverse of serializeLogRecord. Used when applying committed entries
     * on followers.
     */
    static LogRecord deserializeLogRecord(const std::vector<uint8_t>& data);

    /**
     * The apply loop -- runs in a background thread.
     *
     * ALGORITHM:
     *   while (running) {
     *     1. Call raft_node->getNewlyCommittedEntries()
     *     2. For each committed entry:
     *        a. Deserialize the command bytes to a LogRecord
     *        b. Append to the local WAL (wal->appendLogRecord)
     *        c. Flush WAL (for durability)
     *     3. Invoke apply callback with count of applied entries
     *     4. Sleep briefly before next check
     *   }
     *
     * WHY POLL INSTEAD OF EVENT-DRIVEN:
     *   For simplicity. A production system would use condition variables
     *   or event notification to avoid busy-waiting. The poll interval
     *   (10ms) is short enough to keep latency low while avoiding
     *   excessive CPU usage.
     */
    void applyLoop();

    // --- State ---
    RaftNode* raft_node_;           // Raft consensus node (not owned)
    WriteAheadLog* wal_;            // Write-ahead log (not owned)

    // --- Apply loop ---
    std::thread apply_thread_;
    std::atomic<bool> running_;
    static constexpr int APPLY_INTERVAL_MS = 10;  // Poll every 10ms

    // --- Tracking ---
    std::atomic<uint64_t> applied_count_;       // Total entries applied
    std::atomic<size_t> pending_count_;          // Entries proposed but not committed

    // --- Callback ---
    ApplyCallbackFn apply_callback_;
    std::mutex callback_mutex_;
};

} // namespace minidb
