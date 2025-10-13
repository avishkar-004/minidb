/**
 * ============================================================================
 * FILE: log_replicator.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of the LogReplicator -- the bridge between the Raft
 *   consensus layer and the Write-Ahead Log (WAL) durability layer.
 *
 * REFERENCE:
 *   "In Search of an Understandable Consensus Algorithm (Extended Version)"
 *   Diego Ongaro and John Ousterhout, 2014
 *   https://raft.github.io/raft.pdf
 *
 * ARCHITECTURE:
 *
 *   The LogReplicator sits between two major subsystems:
 *
 *     WAL (transaction layer)  <-->  LogReplicator  <-->  Raft (consensus layer)
 *
 *   ON THE LEADER:
 *     1. Client writes a record to the WAL.
 *     2. LogReplicator serializes the LogRecord to bytes.
 *     3. LogReplicator proposes the bytes to Raft via RaftNode::propose().
 *     4. Raft replicates the entry to followers via AppendEntries RPCs.
 *     5. Once a majority acknowledges, Raft commits the entry.
 *     6. The apply loop detects the committed entry and applies it.
 *
 *   ON FOLLOWERS:
 *     1. Raft receives AppendEntries from the leader and commits entries.
 *     2. The apply loop detects committed entries.
 *     3. LogReplicator deserializes each committed entry back to a LogRecord.
 *     4. LogReplicator appends the LogRecord to the local WAL.
 *     5. The follower now has the same WAL state as the leader.
 *
 * SERIALIZATION FORMAT:
 *   We use a simple binary format that matches the WAL's own format:
 *     [LogRecordHeader: sizeof(LogRecordHeader) bytes]
 *     [data: header.size bytes]
 *
 *   This is intentionally simple -- a production system might use Protocol
 *   Buffers, FlatBuffers, or Cap'n Proto for better forward/backward
 *   compatibility. For our educational purposes, raw binary is clearest.
 *
 * COMPARISON WITH REAL SYSTEMS:
 *
 *   PostgreSQL Streaming Replication:
 *     - walsender reads WAL segments from disk and streams them to standbys
 *     - walreceiver writes received segments to local WAL
 *     - Our LogReplicator does the same, but routes through Raft consensus
 *
 *   CockroachDB:
 *     - Each range has a Raft group
 *     - Raft log entries contain KV mutations (BatchRequest)
 *     - Applied to RocksDB via a state machine apply loop
 *     - Our apply loop follows the same pattern
 *
 *   etcd:
 *     - Raft log entries contain KV operations
 *     - Applied to an in-memory B-tree (mvcc store)
 *     - Also persisted to BoltDB for durability
 * ============================================================================
 */

#include "replication/log_replicator.h"
#include "common/logger.h"
#include <chrono>
#include <thread>
#include <cstring>

namespace minidb {

// ============================================================================
// CONSTRUCTOR / DESTRUCTOR
// ============================================================================

/**
 * Construct a LogReplicator.
 *
 * The LogReplicator does not own the RaftNode or WAL -- they are managed
 * by the ReplicationManager. This follows the "dependency injection"
 * pattern: the LogReplicator receives its dependencies from the outside,
 * making it easier to test (you can inject mock objects).
 *
 * @param raft_node  Pointer to the local Raft consensus node.
 * @param wal        Pointer to the local Write-Ahead Log.
 */
LogReplicator::LogReplicator(RaftNode* raft_node, WriteAheadLog* wal)
    : raft_node_(raft_node),
      wal_(wal),
      running_(false),
      applied_count_(0),
      pending_count_(0) {

    LOG_INFO("LogReplicator created for node " +
             std::to_string(raft_node_->getNodeId()));
}

/**
 * Destructor -- ensures clean shutdown of the apply loop.
 *
 * If the apply loop thread is still running, stop() is called to
 * signal it and join the thread. This prevents dangling threads.
 */
LogReplicator::~LogReplicator() {
    stop();
}

// ============================================================================
// START / STOP
// ============================================================================

/**
 * Start the log replicator.
 *
 * Launches the background apply loop thread. The apply loop periodically
 * checks for newly committed Raft entries and applies them to the WAL.
 *
 * WHY A BACKGROUND THREAD:
 *   The Raft state machine commits entries asynchronously (via tick() and
 *   RPC responses). We need a continuous loop to detect when entries
 *   transition from "replicated" to "committed" and apply them. This is
 *   similar to how CockroachDB's Raft processing goroutine works.
 */
void LogReplicator::start() {
    if (running_.load()) return;

    running_.store(true);
    apply_thread_ = std::thread(&LogReplicator::applyLoop, this);

    LOG_INFO("LogReplicator started for node " +
             std::to_string(raft_node_->getNodeId()));
}

/**
 * Stop the log replicator.
 *
 * Signals the apply loop to terminate and waits for it to finish.
 * Any entries that were committed but not yet applied will NOT be
 * applied (they will be reapplied on restart from the Raft log).
 */
void LogReplicator::stop() {
    if (!running_.load()) return;

    running_.store(false);

    if (apply_thread_.joinable()) {
        apply_thread_.join();
    }

    LOG_INFO("LogReplicator stopped for node " +
             std::to_string(raft_node_->getNodeId()));
}

// ============================================================================
// REPLICATE (LEADER ONLY)
// ============================================================================

/**
 * Replicate a WAL record through Raft.
 *
 * This is the entry point for leader-side replication. The caller
 * (ReplicationManager) passes a WAL LogRecord, which we serialize
 * and propose to the Raft consensus layer.
 *
 * ALGORITHM:
 *   1. Serialize the LogRecord to a byte vector.
 *   2. Call raft_node->propose(bytes).
 *   3. If propose succeeds (we are leader), return true.
 *   4. If propose fails (not leader), return false.
 *
 * IMPORTANT: A successful return does NOT mean the record is committed.
 * It only means the leader has accepted it into its Raft log and will
 * attempt to replicate it. The record becomes committed when a majority
 * of nodes replicate it, which is detected by the apply loop.
 *
 * WHAT HAPPENS IF LEADERSHIP CHANGES:
 *   If we lose leadership after propose() succeeds but before the
 *   entry is committed, the entry may or may not be committed depending
 *   on whether the new leader has it. The Raft safety properties
 *   guarantee that IF the entry was committed, all future leaders will
 *   have it. If it was NOT committed, it may be overwritten.
 *
 * @param record The WAL LogRecord to replicate.
 * @return true if proposed successfully (node is leader), false otherwise.
 */
bool LogReplicator::replicate(const LogRecord& record) {
    // Serialize the WAL record to bytes for Raft.
    std::vector<uint8_t> command = serializeLogRecord(record);

    // Propose to the Raft consensus layer.
    // propose() only succeeds if this node is the current leader.
    bool success = raft_node_->propose(command);

    if (success) {
        pending_count_.fetch_add(1);
        LOG_DEBUG("LogReplicator: proposed record (LSN=" +
                  std::to_string(record.header.lsn) +
                  ") to Raft, pending=" +
                  std::to_string(pending_count_.load()));
    } else {
        LOG_DEBUG("LogReplicator: propose failed (not leader?)");
    }

    return success;
}

// ============================================================================
// STATE ACCESSORS
// ============================================================================

/**
 * Get the number of entries pending replication.
 *
 * "Pending" means proposed to Raft but not yet committed. This is
 * useful for monitoring replication backlog and implementing flow
 * control (e.g., slow down writes if pending count is too high).
 */
size_t LogReplicator::getPendingCount() const {
    return pending_count_.load();
}

/**
 * Get the total number of entries applied to the local WAL.
 *
 * This counter increases monotonically as committed entries are
 * applied by the background apply loop.
 */
uint64_t LogReplicator::getAppliedCount() const {
    return applied_count_.load();
}

/**
 * Register a callback for when entries are applied.
 *
 * The callback receives the number of entries applied in a single
 * apply cycle. This is useful for the ReplicationManager to track
 * progress and potentially notify clients.
 */
void LogReplicator::onEntriesApplied(ApplyCallbackFn callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    apply_callback_ = std::move(callback);
}

// ============================================================================
// APPLY LOOP -- the background engine that applies committed entries
// ============================================================================

/**
 * The apply loop runs in a background thread and periodically checks
 * for newly committed Raft entries. When found, it deserializes them
 * back to WAL LogRecords and appends them to the local WAL.
 *
 * WHY A POLLING LOOP:
 *   For simplicity. A production system would use a condition variable
 *   or channel to be notified immediately when new entries are committed,
 *   avoiding the polling overhead. Our 10ms poll interval is good enough
 *   for educational purposes and keeps the code straightforward.
 *
 * APPLY SEMANTICS:
 *   - Entries are applied in Raft log order (preserving total ordering).
 *   - Each entry is deserialized and appended to the WAL.
 *   - After appending, the WAL is flushed for durability.
 *   - The apply callback is invoked with the count of applied entries.
 *
 * IDEMPOTENCY:
 *   In a production system, the apply step must be idempotent because
 *   a crash after applying but before updating lastApplied would cause
 *   the entry to be re-applied on recovery. Our WAL's LSN-based
 *   deduplication handles this, but we note it for educational completeness.
 *
 * COMPARISON WITH CockroachDB:
 *   CockroachDB's raft processing goroutine does essentially the same
 *   thing: it pulls committed entries from the Raft Ready channel and
 *   applies them to the RocksDB state machine.
 */
void LogReplicator::applyLoop() {
    LOG_DEBUG("LogReplicator apply loop started for node " +
              std::to_string(raft_node_->getNodeId()));

    while (running_.load()) {
        // Pull newly committed entries from the Raft node.
        // getNewlyCommittedEntries() returns entries where
        // commitIndex > lastApplied, and advances lastApplied.
        std::vector<RaftLogEntry> committed = raft_node_->getNewlyCommittedEntries();

        if (!committed.empty()) {
            size_t applied_this_cycle = 0;

            for (const auto& entry : committed) {
                // Skip entries with empty commands (e.g., no-op entries
                // that some Raft implementations use for leadership confirmation).
                if (entry.command.empty()) {
                    continue;
                }

                // Deserialize the Raft command bytes back to a WAL LogRecord.
                // This is the inverse of the serialization done in replicate().
                LogRecord record = deserializeLogRecord(entry.command);

                // Apply the record to the local WAL.
                // On the leader, this is a confirmation that the record is
                // now durably replicated. On followers, this replicates the
                // leader's WAL to the local node.
                if (wal_ != nullptr) {
                    wal_->appendLogRecord(record);
                }

                applied_this_cycle++;
                applied_count_.fetch_add(1);
            }

            // Flush the WAL to ensure durability.
            // All committed entries should be on disk before we consider
            // them applied.
            if (wal_ != nullptr && applied_this_cycle > 0) {
                wal_->flush();
            }

            // Decrement pending count (entries are now committed and applied).
            size_t current_pending = pending_count_.load();
            if (applied_this_cycle <= current_pending) {
                pending_count_.fetch_sub(applied_this_cycle);
            } else {
                // More entries applied than we tracked as pending.
                // This can happen on followers (they did not call replicate()).
                pending_count_.store(0);
            }

            // Invoke the apply callback if registered.
            {
                std::lock_guard<std::mutex> lock(callback_mutex_);
                if (apply_callback_ && applied_this_cycle > 0) {
                    apply_callback_(applied_this_cycle);
                }
            }

            LOG_DEBUG("LogReplicator: applied " +
                      std::to_string(applied_this_cycle) +
                      " entries (total=" +
                      std::to_string(applied_count_.load()) + ")");
        }

        // Sleep before checking again.
        // 10ms is short enough for low latency, long enough to avoid
        // burning CPU in a tight loop.
        std::this_thread::sleep_for(
            std::chrono::milliseconds(APPLY_INTERVAL_MS));
    }

    LOG_DEBUG("LogReplicator apply loop stopped for node " +
              std::to_string(raft_node_->getNodeId()));
}

// ============================================================================
// SERIALIZATION -- converting between WAL LogRecords and Raft commands
// ============================================================================

/**
 * Serialize a WAL LogRecord to bytes for the Raft log.
 *
 * FORMAT:
 *   [LogRecordHeader bytes: sizeof(LogRecordHeader)]
 *   [data bytes: header.size]
 *
 * This matches the WAL's own binary format, making it trivial to
 * deserialize on the other end. We use memcpy for the header
 * (it is a POD/trivially-copyable struct) and copy the data vector.
 *
 * PRODUCTION NOTE:
 *   A real system would use a versioned serialization format (e.g.,
 *   Protocol Buffers) to handle schema evolution. Binary memcpy is
 *   fragile -- it breaks if the struct layout changes. For our
 *   educational system, this simplicity is acceptable.
 *
 * @param record The WAL LogRecord to serialize.
 * @return Byte vector containing the serialized record.
 */
std::vector<uint8_t> LogReplicator::serializeLogRecord(const LogRecord& record) {
    std::vector<uint8_t> result;

    // Reserve space for header + data.
    size_t header_size = sizeof(LogRecordHeader);
    result.resize(header_size + record.data.size());

    // Copy the header as raw bytes.
    // LogRecordHeader is a POD type, so this is safe.
    std::memcpy(result.data(), &record.header, header_size);

    // Copy the data payload.
    if (!record.data.empty()) {
        std::memcpy(result.data() + header_size,
                    record.data.data(),
                    record.data.size());
    }

    return result;
}

/**
 * Deserialize bytes from the Raft log back to a WAL LogRecord.
 *
 * This is the inverse of serializeLogRecord(). It reconstructs the
 * LogRecordHeader and data vector from the raw bytes.
 *
 * ERROR HANDLING:
 *   If the data is too short to contain a valid header, we return a
 *   default-constructed LogRecord (with INVALID type). A production
 *   system would use checksums or magic bytes to validate.
 *
 * @param data Byte vector from the Raft log entry's command field.
 * @return The deserialized WAL LogRecord.
 */
LogRecord LogReplicator::deserializeLogRecord(const std::vector<uint8_t>& data) {
    LogRecord record;

    size_t header_size = sizeof(LogRecordHeader);

    // Validate minimum size.
    if (data.size() < header_size) {
        LOG_WARN("LogReplicator: deserialization failed (data too short: " +
                 std::to_string(data.size()) + " < " +
                 std::to_string(header_size) + ")");
        return record;
    }

    // Copy the header from raw bytes.
    std::memcpy(&record.header, data.data(), header_size);

    // Copy the data payload.
    if (data.size() > header_size) {
        record.data.assign(data.begin() + header_size, data.end());
    }

    return record;
}

} // namespace minidb
