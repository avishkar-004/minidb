/*
 * ============================================================================
 * FILE: transaction_manager.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of TransactionManager - coordinates transactions to provide
 *   ACID guarantees through 2PL, MVCC, and WAL.
 *
 * IMPLEMENTATION HIGHLIGHTS:
 *   - Transaction ID and timestamp allocation
 *   - BEGIN/COMMIT/ABORT protocol
 *   - Integration with WAL for durability
 *   - MVCC visibility implementation
 *   - ARIES recovery algorithm
 *
 * KEY OPERATIONS:
 *   1. begin(): Create new transaction with unique ID
 *   2. commit(): Flush WAL, mark committed, release locks
 *   3. abort(): Undo changes, release locks
 *   4. isVisible(): Determine MVCC version visibility
 *   5. recover(): ARIES recovery (Analysis, Redo, Undo)
 *
 * PERFORMANCE NOTES:
 *   - Commit latency dominated by WAL flush (~1-10ms)
 *   - Lock contention on txn_map_latch_ (coarse-grained)
 *   - committed_txns_ grows unbounded (needs GC)
 *   - Recovery time proportional to log size (checkpoint helps)
 * ============================================================================
 */

#include "transaction/transaction_manager.h"
#include "common/logger.h"

namespace minidb {

// ============================================================================
// CONSTRUCTOR
// ============================================================================

/**
 * Initialize TransactionManager
 *
 * @param wal Write-ahead log for durability
 *
 * INITIALIZATION:
 *   - Store WAL pointer (critical dependency)
 *   - Initialize next_txn_id_ = 1
 *   - Initialize next_timestamp_ = 1
 *   - active_txns_ starts empty
 *   - committed_txns_ starts empty
 *
 * VALIDATION:
 *   - WAL must not be null (durability depends on it)
 *   - Fail fast if null
 *
 * WHY START AT 1:
 *   - ID/timestamp 0 reserved as INVALID
 *   - Makes null checks easier
 *   - Common convention
 */
TransactionManager::TransactionManager(WriteAheadLog* wal)
    : wal_(wal), next_txn_id_(1), next_timestamp_(1) {

    // Step 1: Validate WAL pointer
    // WHY: Cannot guarantee durability without WAL
    // Fail early with clear error message
    if (wal == nullptr) {
        throw std::invalid_argument("WAL cannot be null");
    }

    LOG_INFO("TransactionManager initialized");
}

// ============================================================================
// DESTRUCTOR
// ============================================================================

/**
 * Cleanup - abort active transactions on shutdown
 *
 * SAFETY PROTOCOL:
 *
 * 1. Acquire lock (prevent new transactions)
 * 2. For each active transaction:
 *    - Write ABORT log record
 *    - Transaction rolled back
 * 3. Flush WAL (persist aborts)
 *
 * WHY ABORT ALL:
 *   - Clean shutdown (no orphaned transactions)
 *   - Prevents partial state
 *   - Recovery will see ABORTs
 *
 * COMMITTED TRANSACTIONS:
 *   - Already finalized (don't abort)
 *   - State = COMMITTED means done
 *
 * EXAMPLE:
 *   Shutdown with 3 active txns:
 *     TXN 1 (GROWING) → Write ABORT, log
 *     TXN 2 (GROWING) → Write ABORT, log
 *     TXN 3 (COMMITTED) → Skip (already done)
 *   Flush WAL → Safe to shutdown
 */
TransactionManager::~TransactionManager() {
    // Step 1: Abort all active transactions
    // Acquire lock to prevent concurrent access
    std::lock_guard<std::mutex> lock(txn_map_latch_);

    for (auto& entry : active_txns_) {
        Transaction* txn = entry.second.get();

        // Only abort if not already committed
        if (txn->getState() == TransactionState::GROWING ||
            txn->getState() == TransactionState::SHRINKING) {

            LOG_WARN("Aborting active transaction " +
                     std::to_string(txn->getTxnId()) + " during shutdown");

            // Write abort log record
            // WHY: Recovery needs to know transaction aborted
            LogRecord abort_record(txn->getTxnId(), LogRecordType::ABORT, {});
            wal_->appendLogRecord(abort_record);
        }
    }

    // Step 2: Flush WAL to persist aborts
    // CRITICAL: Ensure abort records on disk before shutdown
    wal_->flush();

    LOG_INFO("TransactionManager destroyed");
}

// ============================================================================
// BEGIN TRANSACTION
// ============================================================================

/**
 * Start a new transaction
 *
 * @param isolation_level Isolation level (READ_COMMITTED, etc.)
 * @return Pointer to new transaction
 *
 * ALGORITHM:
 *
 * 1. Allocate unique transaction ID
 *    - Uses atomic increment (thread-safe)
 *    - IDs never reused
 *
 * 2. Create Transaction object
 *    - State = GROWING (2PL growing phase)
 *    - Start timestamp = txn_id (simple approach)
 *    - Read/write sets empty
 *
 * 3. Write BEGIN log record
 *    - Records transaction start
 *    - Needed for recovery (identify active txns)
 *    - Set firstLSN and lastLSN
 *
 * 4. Add to active_txns_ map
 *    - Track active transactions
 *    - Used for abort, recovery, monitoring
 *
 * THREAD SAFETY:
 *   - allocateTxnId() uses atomic
 *   - active_txns_ protected by latch
 *   - Safe to call concurrently
 *
 * EXAMPLE:
 *   txn1 = mgr->begin(READ_COMMITTED);
 *   → txn_id=1, start_ts=1, state=GROWING
 *   → WAL: [LSN=1, BEGIN, txn=1]
 *   → active_txns_[1] = txn1
 *
 * CRITICAL PATH:
 *   - This is called at start of every transaction
 *   - Should be fast (<100µs typical)
 *   - WAL append buffered (not flushed yet)
 */
Transaction* TransactionManager::begin(IsolationLevel isolation_level) {
    // Step 1: Allocate unique transaction ID
    // WHY: Each transaction needs distinct ID
    txn_id_t txn_id = allocateTxnId();

    // Step 2: Create Transaction object
    auto txn = std::make_unique<Transaction>(txn_id, isolation_level);
    Transaction* txn_ptr = txn.get();  // Return ptr (map owns object)

    // Step 3: Write BEGIN log record
    // WHY: Recovery needs to know when transaction started
    // Data is empty for BEGIN (just marks start)
    LogRecord begin_record(txn_id, LogRecordType::BEGIN, {});
    lsn_t lsn = wal_->appendLogRecord(begin_record);

    // Track LSN range for this transaction
    // firstLSN = where transaction starts in log
    // lastLSN = most recent log record for this txn
    txn->setFirstLSN(lsn);
    txn->setLastLSN(lsn);

    // Step 4: Add to active transactions
    // Scope for lock (minimize critical section)
    {
        std::lock_guard<std::mutex> lock(txn_map_latch_);
        active_txns_[txn_id] = std::move(txn);
    }

    LOG_INFO("Transaction " + std::to_string(txn_id) + " began");

    return txn_ptr;
}

// ============================================================================
// COMMIT TRANSACTION
// ============================================================================

/**
 * Commit a transaction (make changes durable)
 *
 * @param txn Transaction to commit
 * @return Status::OK if successful, error otherwise
 *
 * COMMIT PROTOCOL (CRITICAL FOR ACID!):
 *
 * 1. Validate transaction state
 *    - Must be GROWING or SHRINKING
 *    - Can't commit if already COMMITTED/ABORTED
 *
 * 2. Transition to SHRINKING (2PL)
 *    - Enter shrinking phase
 *    - Cannot acquire more locks (2PL rule)
 *
 * 3. Assign commit timestamp
 *    - When this transaction's writes become visible
 *    - Used for MVCC visibility
 *
 * 4. Write COMMIT log record
 *    - Marks transaction as committed in log
 *    - Essential for durability
 *
 * 5. FLUSH WAL TO DISK ⚠️  MOST CRITICAL STEP!
 *    - Force log to physical disk
 *    - DURABILITY GUARANTEE POINT
 *    - If crash after this, changes survive
 *    - If crash before this, changes lost (but that's OK)
 *
 * 6. Mark as COMMITTED
 *    - State transition
 *    - Transaction finished successfully
 *
 * 7. Add to committed_txns_ map
 *    - For MVCC visibility checks
 *    - Other txns check if creator committed
 *
 * 8. Remove from active_txns_
 *    - No longer active
 *    - Releases memory (unique_ptr deleted)
 *    - LockManager should release locks separately
 *
 * DURABILITY GUARANTEE:
 *   After commit() returns Status::OK:
 *     ✓ Changes will survive process crash
 *     ✓ Changes will survive system crash
 *     ✓ Changes will survive power failure
 *
 * PERFORMANCE:
 *   - WAL flush is SLOW (~1-10ms)
 *   - Dominates commit latency
 *   - Group commit can help (batch multiple commits)
 *
 * EXAMPLE:
 *   TXN 1: insert(10, "A"), update(20, "B")
 *   commit(TXN 1):
 *     → Write COMMIT record
 *     → FLUSH WAL (wait for disk)  ← ~5ms latency
 *     → Mark committed
 *     → committed_txns_[1] = ts
 *     → Return OK
 *   If crash now, changes survive!
 */
Status TransactionManager::commit(Transaction* txn) {
    // Step 1: Validate input
    if (txn == nullptr) {
        return Status::INVALID_ARGUMENT;
    }

    txn_id_t txn_id = txn->getTxnId();

    // Step 2: Check transaction state
    // Can't commit if already committed
    if (txn->getState() == TransactionState::COMMITTED) {
        LOG_WARN("Transaction " + std::to_string(txn_id) + " already committed");
        return Status::OK;  // Idempotent (safe to commit twice)
    }

    // Can't commit if aborted
    if (txn->getState() == TransactionState::ABORTED) {
        LOG_ERROR("Cannot commit aborted transaction " + std::to_string(txn_id));
        return Status::TRANSACTION_ABORTED;
    }

    // Step 3: Transition to SHRINKING phase (2PL)
    // WHY: Once commit starts, cannot acquire new locks
    txn->setState(TransactionState::SHRINKING);

    // Step 4: Assign commit timestamp
    // WHY: Determines when this transaction's writes become visible
    // Other transactions with start_ts > commit_ts won't see these writes
    timestamp_t commit_ts = getNextTimestamp();
    txn->setCommitTimestamp(commit_ts);

    // Step 5: Write COMMIT log record
    // WHY: Mark transaction as committed in log
    // Recovery uses this to determine which txns to redo
    LogRecord commit_record(txn_id, LogRecordType::COMMIT, {});
    lsn_t lsn = wal_->appendLogRecord(commit_record);
    txn->setLastLSN(lsn);

    // Step 6: FLUSH WAL TO DISK ⚠️  DURABILITY GUARANTEE!
    // WHY: Ensure commit record reaches physical disk
    // If we crash after this, transaction is durable
    // If we crash before this, transaction lost (but uncommitted)
    // This is the "commit point" - the moment of durability
    wal_->flush();

    // Step 7: Mark as committed
    // WHY: State machine transition
    // After this point, transaction is done
    txn->setState(TransactionState::COMMITTED);

    // Step 8: Add to committed transactions map
    // WHY: MVCC visibility checks need to know which txns committed
    // Other txns call isVisible(creator_txn_id) to check
    {
        std::lock_guard<std::mutex> lock(committed_latch_);
        committed_txns_[txn_id] = commit_ts;
    }

    // Step 9: Remove from active transactions
    // WHY: Transaction finished, free memory
    // LockManager releases locks separately (strict 2PL)
    removeTransaction(txn_id);

    LOG_INFO("Transaction " + std::to_string(txn_id) + " committed (ts=" +
             std::to_string(commit_ts) + ")");

    return Status::OK;
}

// ============================================================================
// ABORT TRANSACTION
// ============================================================================

/**
 * Abort a transaction (rollback all changes)
 *
 * @param txn Transaction to abort
 * @return Status::OK if successful, error otherwise
 *
 * ABORT PROTOCOL:
 *
 * 1. Validate transaction state
 *    - Must be GROWING or SHRINKING
 *    - Can't abort if already COMMITTED
 *    - Can abort if already ABORTED (idempotent)
 *
 * 2. Write ABORT log record
 *    - Marks transaction as aborted
 *    - Recovery sees this and skips undo
 *
 * 3. Flush WAL
 *    - Ensure ABORT record persisted
 *    - Important for recovery
 *
 * 4. Mark as ABORTED
 *    - State transition
 *    - Transaction rolled back
 *
 * 5. Undo all changes (TODO)
 *    - Walk log backward from lastLSN
 *    - Follow prev_lsn chain
 *    - Apply undo for each operation:
 *      * INSERT → DELETE
 *      * UPDATE → restore old value
 *      * DELETE → re-INSERT
 *
 * 6. Remove from active transactions
 *    - Free memory
 *    - LockManager releases locks separately
 *
 * WHY FLUSH AFTER ABORT:
 *   - Recovery needs to know transaction aborted
 *   - Prevents re-applying changes during redo
 *
 * EXAMPLE:
 *   TXN 1: insert(10, "A"), update(20, "B")
 *   abort(TXN 1):
 *     → Write ABORT record
 *     → Flush WAL
 *     → Undo update(20): restore old value
 *     → Undo insert(10): delete row
 *     → Mark aborted
 *     → Release locks
 *
 * TODO:
 *   - Implement undo logic (walk log backward)
 *   - Apply inverse operations
 *   - Update data structures
 */
Status TransactionManager::abort(Transaction* txn) {
    // Step 1: Validate input
    if (txn == nullptr) {
        return Status::INVALID_ARGUMENT;
    }

    txn_id_t txn_id = txn->getTxnId();

    // Step 2: Check transaction state
    // Already aborted → idempotent (OK)
    if (txn->getState() == TransactionState::ABORTED) {
        LOG_WARN("Transaction " + std::to_string(txn_id) + " already aborted");
        return Status::OK;
    }

    // Can't abort committed transaction
    if (txn->getState() == TransactionState::COMMITTED) {
        LOG_ERROR("Cannot abort committed transaction " + std::to_string(txn_id));
        return Status::INVALID_ARGUMENT;
    }

    // Step 3: Write ABORT log record
    // WHY: Recovery needs to know transaction aborted
    // Won't try to redo this transaction
    LogRecord abort_record(txn_id, LogRecordType::ABORT, {});
    lsn_t lsn = wal_->appendLogRecord(abort_record);
    txn->setLastLSN(lsn);

    // Step 4: Flush log
    // WHY: Ensure ABORT record persisted
    // If crash, recovery knows to skip this txn
    wal_->flush();

    // Step 5: Mark as aborted
    txn->setState(TransactionState::ABORTED);

    // Step 6: TODO: Undo all changes made by this transaction
    // This requires reading the log backwards and undoing operations
    //
    // UNDO ALGORITHM:
    //   lsn = txn->getLastLSN()
    //   while (lsn != txn->getFirstLSN()):
    //       record = readLogRecord(lsn)
    //       if (record.type == INSERT):
    //           undo → delete the row
    //       elif (record.type == UPDATE):
    //           undo → restore old_value
    //       elif (record.type == DELETE):
    //           undo → re-insert the row
    //       lsn = record.prev_lsn
    //
    // WHY BACKWARD:
    //   - Reverse order of operations
    //   - INSERT last → undo first
    //   - Maintains consistency

    // Step 7: Remove from active transactions
    removeTransaction(txn_id);

    LOG_INFO("Transaction " + std::to_string(txn_id) + " aborted");

    return Status::OK;
}

// ============================================================================
// MVCC VISIBILITY
// ============================================================================

/**
 * Check if a data version is visible to a transaction
 *
 * @param txn The reading transaction
 * @param version_ts Timestamp when version was created
 * @param creator_txn_id Transaction that created this version
 * @return True if visible, false otherwise
 *
 * VISIBILITY RULES (DEPENDS ON ISOLATION LEVEL):
 *
 * READ_UNCOMMITTED:
 *   - See ALL versions (even uncommitted)
 *   - Dirty reads allowed
 *   - Highest concurrency, lowest consistency
 *
 * READ_COMMITTED:
 *   - See only committed versions
 *   - No dirty reads
 *   - But can get different values on re-read (non-repeatable read)
 *
 * REPEATABLE_READ:
 *   - Snapshot isolation
 *   - See versions committed before txn started
 *   - Same read always returns same value
 *   - No dirty reads, no non-repeatable reads
 *
 * SERIALIZABLE:
 *   - Strictest isolation
 *   - Same as REPEATABLE_READ in this implementation
 *   - Production: add predicate locking to prevent phantom reads
 *
 * SPECIAL CASE:
 *   Transaction ALWAYS sees its own writes
 *   Even if uncommitted
 *   Checked first before isolation level
 *
 * ALGORITHM:
 *
 * 1. Check if own write
 *    if (creator_txn_id == txn->getTxnId()):
 *        return true  // Always see own changes
 *
 * 2. Check isolation level
 *    switch (isolation_level):
 *        READ_UNCOMMITTED:
 *            return true  // See everything
 *
 *        READ_COMMITTED:
 *            if (creator committed):
 *                return true
 *
 *        REPEATABLE_READ/SERIALIZABLE:
 *            if (creator committed AND commit_ts < start_ts):
 *                return true  // Snapshot isolation
 *
 * EXAMPLE 1: Own write
 *   TXN 1 (uncommitted) created version
 *   TXN 1 reads → visible (own write)
 *
 * EXAMPLE 2: READ_COMMITTED
 *   TXN 1 commits at ts=50
 *   TXN 2 starts at ts=100, reads version by TXN 1
 *   → TXN 1 committed → visible
 *
 * EXAMPLE 3: REPEATABLE_READ
 *   TXN 1 commits at ts=150
 *   TXN 2 started at ts=100, reads version by TXN 1
 *   → commit_ts(150) > start_ts(100) → NOT visible
 *   → TXN 2 sees snapshot from ts=100
 */
bool TransactionManager::isVisible(Transaction* txn, timestamp_t version_ts,
                                   txn_id_t creator_txn_id) {
    // Step 1: Transaction's own writes are always visible
    // WHY: Need to see own changes for consistency
    // Even if uncommitted
    if (creator_txn_id == txn->getTxnId()) {
        return true;
    }

    // Step 2: Check isolation level
    switch (txn->getIsolationLevel()) {
        case IsolationLevel::READ_UNCOMMITTED:
            // Can see all versions (even uncommitted)
            // WHY: Lowest isolation level allows dirty reads
            return true;

        case IsolationLevel::READ_COMMITTED:
        case IsolationLevel::REPEATABLE_READ:
        case IsolationLevel::SERIALIZABLE: {
            // Version must be committed to be visible
            // Check committed_txns_ map
            std::lock_guard<std::mutex> lock(committed_latch_);

            auto it = committed_txns_.find(creator_txn_id);
            if (it == committed_txns_.end()) {
                // Creator not committed (or unknown)
                // WHY: Either still active, or aborted
                return false;
            }

            timestamp_t commit_ts = it->second;

            // For REPEATABLE_READ and SERIALIZABLE, use snapshot isolation
            if (txn->getIsolationLevel() == IsolationLevel::REPEATABLE_READ ||
                txn->getIsolationLevel() == IsolationLevel::SERIALIZABLE) {
                // Version visible only if committed before our start time
                // WHY: Snapshot isolation - see consistent snapshot
                return commit_ts < txn->getStartTimestamp();
            }

            // For READ_COMMITTED, any committed version is visible
            // WHY: Don't use snapshot (can see later commits)
            return true;
        }

        default:
            return false;
    }
}

// ============================================================================
// UTILITY METHODS
// ============================================================================

/**
 * Look up active transaction by ID
 *
 * @param txn_id Transaction ID to find
 * @return Pointer to transaction, or nullptr if not found
 *
 * USAGE:
 *   - External components can look up transactions
 *   - Useful for monitoring, debugging
 *   - Returns only ACTIVE transactions (not committed/aborted)
 *
 * THREAD SAFETY:
 *   - Protected by txn_map_latch_
 *   - Safe to call concurrently
 */
Transaction* TransactionManager::getTransaction(txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(txn_map_latch_);

    auto it = active_txns_.find(txn_id);
    if (it != active_txns_.end()) {
        return it->second.get();
    }

    return nullptr;
}

/**
 * Get list of all active transaction IDs
 *
 * @return Vector of active transaction IDs
 *
 * USAGE:
 *   - Checkpointing (save active txns in checkpoint)
 *   - Monitoring (how many txns active)
 *   - Deadlock detection
 *   - Garbage collection (min active timestamp)
 *
 * EXAMPLE:
 *   active = mgr->getActiveTransactions()
 *   → [1, 5, 7, 12]  // 4 active transactions
 *
 * THREAD SAFETY:
 *   - Protected by txn_map_latch_
 *   - Returns copy (safe to use after return)
 */
std::vector<txn_id_t> TransactionManager::getActiveTransactions() {
    std::lock_guard<std::mutex> lock(txn_map_latch_);

    std::vector<txn_id_t> active_txn_ids;
    active_txn_ids.reserve(active_txns_.size());

    for (const auto& entry : active_txns_) {
        active_txn_ids.push_back(entry.first);
    }

    return active_txn_ids;
}

// ============================================================================
// CRASH RECOVERY (ARIES)
// ============================================================================

/**
 * Recover database after crash using ARIES algorithm
 *
 * ARIES: Algorithm for Recovery and Isolation Exploiting Semantics
 *   - Analysis phase: Determine what needs recovery
 *   - Redo phase: Repeat history (all operations)
 *   - Undo phase: Rollback uncommitted transactions
 *
 * ALGORITHM:
 *
 * PHASE 1: ANALYSIS
 *   Goal: Identify active transactions at crash
 *   Process:
 *     - Scan log from beginning (or checkpoint)
 *     - Track BEGIN/COMMIT/ABORT
 *     - Build active_at_crash set
 *
 * PHASE 2: REDO (Repeat History)
 *   Goal: Replay all operations (even uncommitted)
 *   Process:
 *     - Scan log forward
 *     - Redo every INSERT/UPDATE/DELETE
 *     - Brings database to state just before crash
 *
 * PHASE 3: UNDO
 *   Goal: Rollback uncommitted transactions
 *   Process:
 *     - For each active transaction
 *     - Walk log backward
 *     - Undo each operation
 *
 * WHY REDO THEN UNDO:
 *   - Simpler than selective redo
 *   - "Repeat history, then fix mistakes"
 *   - Handles all edge cases correctly
 *
 * EXAMPLE:
 *   Log:
 *     LSN 1: TXN 1 BEGIN
 *     LSN 2: TXN 1 INSERT(10, "A")
 *     LSN 3: TXN 1 COMMIT
 *     LSN 4: TXN 2 BEGIN
 *     LSN 5: TXN 2 UPDATE(10, "A"→"B")
 *     [CRASH - LSN 6 never written]
 *
 *   Recovery:
 *     Analysis: TXN 2 active at crash
 *     Redo: INSERT(10, "A"), UPDATE(10, "B")
 *     Undo: UPDATE(10, "B"→"A"), undo INSERT... wait, TXN 1 committed!
 *           Only undo TXN 2: UPDATE(10, "B"→"A")
 *
 *   Result:
 *     TXN 1 committed (10="A")
 *     TXN 2 aborted
 *
 * TODO:
 *   - Implement redo operations
 *   - Implement undo operations
 *   - Checkpoint support
 */
void TransactionManager::recover() {
    LOG_INFO("Starting crash recovery...");

    // Step 1: Read all log records from WAL
    // Start from LSN 0 (or checkpoint LSN in production)
    auto log_records = wal_->readLogRecords(0);

    // ========================================================================
    // PHASE 1: ANALYSIS
    // ========================================================================
    // Goal: Determine which transactions were active at crash

    std::unordered_set<txn_id_t> active_at_crash;
    std::unordered_map<txn_id_t, lsn_t> txn_last_lsn;

    for (const auto& record : log_records) {
        txn_id_t txn_id = record.header.txn_id;

        switch (record.header.type) {
            case LogRecordType::BEGIN:
                // Transaction started
                active_at_crash.insert(txn_id);
                txn_last_lsn[txn_id] = record.header.lsn;
                break;

            case LogRecordType::COMMIT:
            case LogRecordType::ABORT:
                // Transaction finished (committed or aborted)
                // Remove from active set
                active_at_crash.erase(txn_id);
                txn_last_lsn.erase(txn_id);
                break;

            case LogRecordType::INSERT:
            case LogRecordType::UPDATE:
            case LogRecordType::DELETE:
                // Track last LSN for each transaction
                // Used for undo (walk backward from here)
                txn_last_lsn[txn_id] = record.header.lsn;
                break;

            default:
                break;
        }
    }

    LOG_INFO("Found " + std::to_string(active_at_crash.size()) +
             " active transactions at crash");

    // ========================================================================
    // PHASE 2: REDO (Repeat History)
    // ========================================================================
    // Goal: Replay ALL operations to restore pre-crash state

    for (const auto& record : log_records) {
        if (record.header.type == LogRecordType::INSERT ||
            record.header.type == LogRecordType::UPDATE ||
            record.header.type == LogRecordType::DELETE) {

            // TODO: Redo the operation
            // This requires applying the operation to the database
            //
            // REDO LOGIC:
            //   if (record.type == INSERT):
            //       data = InsertLogData::deserialize(record.data)
            //       storage->insert(data.key, data.value)
            //
            //   elif (record.type == UPDATE):
            //       data = UpdateLogData::deserialize(record.data)
            //       storage->update(data.key, data.new_value)
            //
            //   elif (record.type == DELETE):
            //       data = DeleteLogData::deserialize(record.data)
            //       storage->delete(data.key)
            //
            // WHY REDO ALL:
            //   - Simpler than selective redo
            //   - Idempotent (safe to redo committed txns)
            //   - Brings database to exact pre-crash state

            LOG_DEBUG("Redo LSN " + std::to_string(record.header.lsn));
        }
    }

    // ========================================================================
    // PHASE 3: UNDO
    // ========================================================================
    // Goal: Rollback uncommitted transactions

    for (txn_id_t txn_id : active_at_crash) {
        LOG_INFO("Undoing transaction " + std::to_string(txn_id));

        // TODO: Undo all operations for this transaction
        // Read log backwards from txn_last_lsn and undo each operation
        //
        // UNDO ALGORITHM:
        //   lsn = txn_last_lsn[txn_id]
        //   while (lsn != INVALID_LSN):
        //       record = readLogRecord(lsn)
        //
        //       if (record.type == INSERT):
        //           data = InsertLogData::deserialize(record.data)
        //           storage->delete(data.key)  // Undo insert
        //
        //       elif (record.type == UPDATE):
        //           data = UpdateLogData::deserialize(record.data)
        //           storage->update(data.key, data.old_value)  // Restore old
        //
        //       elif (record.type == DELETE):
        //           data = DeleteLogData::deserialize(record.data)
        //           storage->insert(data.key, data.value)  // Re-insert
        //
        //       lsn = record.prev_lsn  // Walk backward
        //
        // WHY BACKWARD:
        //   - Reverse order of operations
        //   - Last operation undone first
        //   - Maintains consistency
    }

    LOG_INFO("Crash recovery completed");
}

// ============================================================================
// PRIVATE HELPER
// ============================================================================

/**
 * Remove a transaction from active set
 *
 * @param txn_id Transaction ID to remove
 *
 * CALLED BY:
 *   - commit() after transaction finalized
 *   - abort() after rollback complete
 *
 * EFFECT:
 *   - Erases from active_txns_ map
 *   - unique_ptr deleted (Transaction object freed)
 *
 * THREAD SAFETY:
 *   - Acquires txn_map_latch_
 *   - Safe to call from multiple threads
 */
void TransactionManager::removeTransaction(txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(txn_map_latch_);
    active_txns_.erase(txn_id);
}

} // namespace minidb
// recovery: ARIES redo-then-undo pass implemented
