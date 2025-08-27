/*
 * ============================================================================
 * FILE: transaction_manager.h
 * ============================================================================
 * PURPOSE:
 *   TransactionManager - Coordinates all transactions to provide ACID guarantees.
 *   The central component that makes a database "transactional".
 *
 * WHAT YOU'LL LEARN:
 *   - ACID properties (Atomicity, Consistency, Isolation, Durability)
 *   - Transaction lifecycle (begin → operations → commit/abort)
 *   - Two-Phase Locking (2PL) protocol
 *   - MVCC (Multi-Version Concurrency Control)
 *   - Isolation levels and their trade-offs
 *   - Read/write conflict detection
 *
 * KEY CONCEPTS:
 *
 * 1. ACID PROPERTIES:
 *
 *    A = ATOMICITY: All-or-nothing execution
 *      - Either all operations succeed, or none do
 *      - Implemented via: WAL for rollback
 *      - Example: Bank transfer (debit + credit must both happen)
 *
 *    C = CONSISTENCY: Database stays in valid state
 *      - Application-defined invariants preserved
 *      - Example: account balance never negative
 *      - Maintained by: Application logic + database constraints
 *
 *    I = ISOLATION: Transactions don't interfere
 *      - Concurrent transactions appear to run serially
 *      - Implemented via: Locking or MVCC
 *      - Example: Two transfers don't see partial state
 *
 *    D = DURABILITY: Committed changes persist
 *      - Survive crashes, power failures
 *      - Implemented via: WAL
 *      - Example: Committed transfer survives server crash
 *
 * 2. TRANSACTION LIFECYCLE:
 *
 *    BEGIN → ACTIVE → COMMIT/ABORT → DONE
 *
 *    STATES:
 *      - GROWING: Acquiring locks, making changes
 *      - SHRINKING: Released first lock (can't acquire more - 2PL)
 *      - COMMITTED: Changes made durable
 *      - ABORTED: Changes rolled back
 *
 *    EXAMPLE:
 *      txn = mgr->begin();
 *      table->insert(txn, key, value);  // GROWING state
 *      table->update(txn, key, value);  // Still GROWING
 *      mgr->commit(txn);                // COMMITTED
 *
 * 3. TWO-PHASE LOCKING (2PL):
 *
 *    PROTOCOL: Transactions acquire locks in two phases
 *
 *    PHASE 1: GROWING
 *      - Can acquire locks (S or X)
 *      - Cannot release any locks
 *      - Transaction is "growing" its lock set
 *
 *    PHASE 2: SHRINKING
 *      - Can release locks
 *      - Cannot acquire new locks
 *      - Transaction is "shrinking" its lock set
 *
 *    WHY 2PL:
 *      - Guarantees serializability (isolation)
 *      - Prevents dirty reads, lost updates, etc.
 *      - Once start releasing, can't acquire more
 *
 *    STRICT 2PL (what we use):
 *      - Hold ALL locks until commit/abort
 *      - SHRINKING phase happens atomically at end
 *      - Prevents cascading aborts
 *
 *    EXAMPLE:
 *      TXN 1: Read(A), Read(B), Write(A), COMMIT
 *        - Acquires S(A), S(B), upgrades to X(A)
 *        - Holds all until commit
 *        - Then releases all at once
 *
 * 4. MULTI-VERSION CONCURRENCY CONTROL (MVCC):
 *
 *    IDEA: Keep multiple versions of each row
 *      - Readers see snapshot from their start time
 *      - Writers create new versions
 *      - No read-write conflicts!
 *
 *    VISIBILITY RULE:
 *      A version is visible to transaction T if:
 *        1. Version created before T started, AND
 *        2. Version not deleted before T started, AND
 *        3. Version created by committed transaction
 *
 *    EXAMPLE:
 *      Time 0: Row X = "A" (version 1, ts=0)
 *      Time 1: TXN 1 starts (sees ts=1)
 *      Time 2: TXN 2 updates X = "B" (version 2, ts=2)
 *      Time 3: TXN 2 commits
 *      Time 4: TXN 1 reads X → sees "A" (snapshot isolation)
 *      Time 5: TXN 3 starts, reads X → sees "B" (new snapshot)
 *
 *    BENEFITS:
 *      - Readers don't block writers
 *      - Writers don't block readers
 *      - Higher concurrency
 *
 *    COSTS:
 *      - More storage (multiple versions)
 *      - Garbage collection needed
 *      - More complex
 *
 * 5. ISOLATION LEVELS:
 *
 *    Level               Dirty  Non-Repeatable  Phantom
 *                        Read   Read            Read
 *    ----------------------------------------------------------------
 *    READ_UNCOMMITTED    Yes    Yes             Yes
 *    READ_COMMITTED      No     Yes             Yes
 *    REPEATABLE_READ     No     No              Yes
 *    SERIALIZABLE        No     No              No
 *
 *    DIRTY READ: Read uncommitted data
 *      Example: TXN 1 updates X, TXN 2 reads X, TXN 1 aborts
 *               TXN 2 saw data that never existed!
 *
 *    NON-REPEATABLE READ: Same read returns different value
 *      Example: TXN 1 reads X=10, TXN 2 updates X=20, TXN 1 reads X=20
 *
 *    PHANTOM READ: Range query returns different rows
 *      Example: TXN 1 finds 5 rows, TXN 2 inserts row, TXN 1 finds 6 rows
 *
 * 6. READ/WRITE SETS:
 *
 *    TRACKED FOR CONFLICT DETECTION:
 *      - read_set: All keys read by transaction
 *      - write_set: All keys written by transaction
 *
 *    CONFLICTS:
 *      - Read-Write: T1 reads X, T2 writes X
 *      - Write-Read: T1 writes X, T2 reads X
 *      - Write-Write: T1 writes X, T2 writes X
 *
 *    OPTIMISTIC CONCURRENCY CONTROL:
 *      - Check for conflicts at commit time
 *      - Abort if conflicts detected
 *      - Good for read-mostly workloads
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY MVCC + 2PL HYBRID:
 *    - MVCC for read-write concurrency
 *    - Locks for write-write conflicts
 *    - Best of both worlds
 *
 * 2. WHY TRACK START/COMMIT TIMESTAMPS:
 *    - Determine visibility in MVCC
 *    - Snapshot isolation
 *    - Consistent reads
 *
 * 3. WHY KEEP COMMITTED TRANSACTION MAP:
 *    - Check if version creator committed
 *    - MVCC visibility decision
 *    - Can be garbage collected
 *
 * COMPARISON WITH PRODUCTION DATABASES:
 *   - PostgreSQL: MVCC with snapshot isolation
 *   - MySQL InnoDB: MVCC with REPEATABLE READ default
 *   - Oracle: MVCC with read consistency
 *   - SQL Server: MVCC optional (snapshot isolation)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "transaction/wal.h"
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <memory>

namespace minidb {

// ============================================================================
// TRANSACTION CLASS
// ============================================================================

/**
 * Transaction - Represents a single database transaction
 *
 * ENCAPSULATES:
 *   - Transaction ID (unique identifier)
 *   - Isolation level (read consistency guarantees)
 *   - State (GROWING, SHRINKING, COMMITTED, ABORTED)
 *   - Timestamps (for MVCC visibility)
 *   - LSN range (for WAL recovery)
 *   - Read/write sets (for conflict detection)
 *
 * LIFECYCLE:
 *   1. Created by TransactionManager::begin()
 *   2. State = GROWING (can acquire locks)
 *   3. Execute operations (read/write)
 *   4. Commit or abort
 *   5. State = COMMITTED or ABORTED
 *   6. Released by TransactionManager
 *
 * USAGE:
 *   Transaction* txn = mgr->begin(IsolationLevel::READ_COMMITTED);
 *   txn->addReadKey(42);   // Track what we read
 *   txn->addWriteKey(42);  // Track what we wrote
 *   mgr->commit(txn);      // Finalize
 */
class Transaction {
public:
    /**
     * Construct a new transaction
     *
     * @param txn_id Unique transaction identifier
     * @param isolation_level Isolation level for this transaction
     *
     * INITIALIZATION:
     *   - State starts as GROWING (2PL growing phase)
     *   - Start timestamp = txn_id (simple timestamp assignment)
     *   - Read/write sets empty
     *   - LSNs invalid until first log write
     */
    Transaction(txn_id_t txn_id, IsolationLevel isolation_level)
        : txn_id_(txn_id),
          isolation_level_(isolation_level),
          state_(TransactionState::GROWING),
          start_ts_(txn_id) {}

    // ========================================================================
    // BASIC ACCESSORS
    // ========================================================================

    txn_id_t getTxnId() const { return txn_id_; }
    IsolationLevel getIsolationLevel() const { return isolation_level_; }

    /**
     * Get current transaction state
     *
     * STATES:
     *   - GROWING: Acquiring locks, executing operations
     *   - SHRINKING: Released at least one lock (2PL)
     *   - COMMITTED: Finalized successfully
     *   - ABORTED: Rolled back
     */
    TransactionState getState() const { return state_; }
    void setState(TransactionState state) { state_ = state; }

    // ========================================================================
    // MVCC TIMESTAMP MANAGEMENT
    // ========================================================================

    /**
     * Get start timestamp (snapshot time for MVCC)
     *
     * USAGE:
     *   - Determines which versions are visible
     *   - See versions created before this timestamp
     *   - Snapshot isolation
     */
    timestamp_t getStartTimestamp() const { return start_ts_; }

    /**
     * Get commit timestamp
     *
     * USAGE:
     *   - When this transaction's writes become visible
     *   - Set at commit time
     *   - Used by other transactions for visibility check
     */
    timestamp_t getCommitTimestamp() const { return commit_ts_; }
    void setCommitTimestamp(timestamp_t ts) { commit_ts_ = ts; }

    // ========================================================================
    // WAL LSN TRACKING
    // ========================================================================

    /**
     * Get first LSN written by this transaction
     *
     * USAGE:
     *   - Start point for undo during abort
     *   - Recovery uses this to find transaction's log records
     */
    lsn_t getFirstLSN() const { return first_lsn_; }
    void setFirstLSN(lsn_t lsn) { first_lsn_ = lsn; }

    /**
     * Get last LSN written by this transaction
     *
     * USAGE:
     *   - Tracks latest log record
     *   - Forms linked list via prev_lsn in each record
     *   - Used for undo (walk backward from last to first)
     */
    lsn_t getLastLSN() const { return last_lsn_; }
    void setLastLSN(lsn_t lsn) { last_lsn_ = lsn; }

    // ========================================================================
    // READ/WRITE SET TRACKING
    // ========================================================================

    /**
     * Record that this transaction read a key
     *
     * USAGE:
     *   - Conflict detection (optimistic concurrency control)
     *   - Check for write-read conflicts at commit
     *
     * @param key Key that was read
     */
    void addReadKey(int64_t key) { read_set_.insert(key); }

    /**
     * Record that this transaction wrote a key
     *
     * USAGE:
     *   - Conflict detection
     *   - Check for read-write and write-write conflicts
     *
     * @param key Key that was written
     */
    void addWriteKey(int64_t key) { write_set_.insert(key); }

    /**
     * Get all keys read by this transaction
     */
    const std::unordered_set<int64_t>& getReadSet() const { return read_set_; }

    /**
     * Get all keys written by this transaction
     */
    const std::unordered_set<int64_t>& getWriteSet() const { return write_set_; }

private:
    // ========================================================================
    // MEMBER VARIABLES
    // ========================================================================

    txn_id_t txn_id_;                       // Unique transaction ID
    IsolationLevel isolation_level_;         // Isolation level (READ_COMMITTED, etc.)
    TransactionState state_;                 // Current state (GROWING, COMMITTED, etc.)

    timestamp_t start_ts_;                   // Start timestamp (MVCC snapshot time)
    timestamp_t commit_ts_;                  // Commit timestamp (when writes visible)

    lsn_t first_lsn_;                       // First log record LSN
    lsn_t last_lsn_;                        // Last log record LSN (for undo chain)

    std::unordered_set<int64_t> read_set_;  // Keys read (for conflict detection)
    std::unordered_set<int64_t> write_set_; // Keys written (for conflict detection)
};

// ============================================================================
// TRANSACTION MANAGER CLASS
// ============================================================================

/**
 * TransactionManager - Coordinates all transactions for ACID guarantees
 *
 * RESPONSIBILITIES:
 *   - Allocate unique transaction IDs
 *   - Track active and committed transactions
 *   - Assign timestamps for MVCC
 *   - Coordinate with WAL for durability
 *   - Implement MVCC visibility rules
 *   - Recover from crashes
 *
 * CONCURRENCY:
 *   - Thread-safe (multiple transactions concurrently)
 *   - Uses mutexes to protect shared state
 *   - Atomic counters for ID/timestamp allocation
 *
 * INTERACTION WITH OTHER COMPONENTS:
 *   - WAL: Writes transaction log records
 *   - LockManager: Acquires/releases locks (2PL)
 *   - BufferPool: Fetches/unpins pages
 *   - Storage: Reads/writes actual data
 */
class TransactionManager {
public:
    /**
     * Construct transaction manager
     *
     * @param wal Write-ahead log for durability
     *
     * INITIALIZATION:
     *   - next_txn_id_ = 0
     *   - next_timestamp_ = 0
     *   - active_txns_ empty
     *   - committed_txns_ empty
     */
    explicit TransactionManager(WriteAheadLog* wal);

    /**
     * Destructor - abort any active transactions
     *
     * CLEANUP:
     *   - Abort all uncommitted transactions
     *   - Clear transaction maps
     */
    ~TransactionManager();

    // Disable copy and move - transaction manager is singleton
    TransactionManager(const TransactionManager&) = delete;
    TransactionManager& operator=(const TransactionManager&) = delete;

    // ========================================================================
    // TRANSACTION LIFECYCLE OPERATIONS
    // ========================================================================

    /**
     * Begin a new transaction
     *
     * ALGORITHM:
     *   1. Allocate unique transaction ID
     *   2. Assign start timestamp (for MVCC snapshot)
     *   3. Create Transaction object
     *   4. Add to active_txns_ map
     *   5. Write BEGIN log record
     *   6. Return transaction pointer
     *
     * @param isolation_level Isolation level (READ_COMMITTED, REPEATABLE_READ, etc.)
     * @return Pointer to new transaction
     *
     * USAGE:
     *   Transaction* txn = txn_mgr->begin(IsolationLevel::READ_COMMITTED);
     *   // ... perform operations ...
     *   txn_mgr->commit(txn);
     *
     * THREAD SAFETY: Safe to call concurrently
     * TIME COMPLEXITY: O(1)
     */
    Transaction* begin(IsolationLevel isolation_level = IsolationLevel::READ_COMMITTED);

    /**
     * Commit a transaction
     *
     * ALGORITHM:
     *   1. Check transaction is in valid state
     *   2. Write COMMIT log record
     *   3. Flush WAL to disk (CRITICAL for durability!)
     *   4. Assign commit timestamp
     *   5. Add to committed_txns_ map (for MVCC visibility)
     *   6. Remove from active_txns_
     *   7. Change state to COMMITTED
     *   8. Release all locks (2PL shrinking phase)
     *
     * @param txn Transaction to commit
     * @return Status::OK on success, error otherwise
     *
     * DURABILITY GUARANTEE:
     *   - WAL flushed before returning
     *   - If this function returns, changes will survive crash
     *
     * EXAMPLE:
     *   Status status = txn_mgr->commit(txn);
     *   if (status != Status::OK) {
     *       // Commit failed, transaction aborted
     *   }
     *
     * BLOCKING: Yes (waits for WAL flush ~1-10ms)
     * TIME COMPLEXITY: O(1) + O(WAL flush)
     */
    Status commit(Transaction* txn);

    /**
     * Abort a transaction (rollback all changes)
     *
     * ALGORITHM:
     *   1. Write ABORT log record
     *   2. Walk backward through transaction's log records
     *   3. For each operation, apply undo:
     *      - INSERT → delete the row
     *      - UPDATE → restore old value
     *      - DELETE → re-insert the row
     *   4. Remove from active_txns_
     *   5. Change state to ABORTED
     *   6. Release all locks
     *
     * @param txn Transaction to abort
     * @return Status::OK on success, error otherwise
     *
     * UNDO PROCESS:
     *   - Start at txn->getLastLSN()
     *   - Follow prev_lsn chain backward
     *   - Apply undo for each operation
     *   - Stop at txn->getFirstLSN()
     *
     * EXAMPLE:
     *   try {
     *       // ... operations ...
     *   } catch (...) {
     *       txn_mgr->abort(txn);  // Rollback on error
     *   }
     *
     * TIME COMPLEXITY: O(number of operations in transaction)
     */
    Status abort(Transaction* txn);

    // ========================================================================
    // MVCC VISIBILITY
    // ========================================================================

    /**
     * Check if a data version is visible to a transaction (MVCC)
     *
     * VISIBILITY RULES:
     *   A version is visible if ALL of:
     *     1. Version created before txn started (version_ts < txn->start_ts)
     *     2. Creator transaction committed
     *     3. Version not deleted yet (or deleted after txn started)
     *
     * @param txn The reading transaction
     * @param version_ts Timestamp when version was created
     * @param creator_txn_id Transaction that created this version
     * @return True if visible, false otherwise
     *
     * ALGORITHM:
     *   if (version_ts > txn->getStartTimestamp())
     *       return false  // Created after we started (too new)
     *
     *   if (creator_txn_id == txn->getTxnId())
     *       return true   // We created it (always visible to self)
     *
     *   if (creator_txn_id in committed_txns_)
     *       return true   // Creator committed (visible)
     *
     *   return false  // Creator not committed or unknown
     *
     * EXAMPLE:
     *   Time 0: TXN 1 inserts row X (version_ts=0, creator=TXN1)
     *   Time 1: TXN 1 commits
     *   Time 2: TXN 2 starts (start_ts=2)
     *   Time 3: TXN 2 reads X
     *           → isVisible(TXN2, ts=0, creator=TXN1)
     *           → version_ts(0) < start_ts(2) ✓
     *           → TXN1 committed ✓
     *           → return true (visible)
     *
     * WHY THIS MATTERS:
     *   - Enables snapshot isolation
     *   - Readers see consistent snapshot
     *   - No read-write blocking
     */
    bool isVisible(Transaction* txn, timestamp_t version_ts,
                  txn_id_t creator_txn_id);

    // ========================================================================
    // UTILITY OPERATIONS
    // ========================================================================

    /**
     * Get next timestamp for MVCC
     *
     * @return Monotonically increasing timestamp
     *
     * USAGE:
     *   - Assign to new data versions
     *   - Track when changes made
     *   - Determine visibility
     *
     * THREAD SAFETY: Atomic operation
     */
    timestamp_t getNextTimestamp() {
        return next_timestamp_.fetch_add(1);
    }

    /**
     * Look up active transaction by ID
     *
     * @param txn_id Transaction ID to find
     * @return Pointer to transaction, or nullptr if not active
     */
    Transaction* getTransaction(txn_id_t txn_id);

    /**
     * Get list of all active transaction IDs
     *
     * @return Vector of active transaction IDs
     *
     * USAGE:
     *   - Checkpointing (save active txns)
     *   - Monitoring
     *   - Deadlock detection
     */
    std::vector<txn_id_t> getActiveTransactions();

    // ========================================================================
    // CRASH RECOVERY
    // ========================================================================

    /**
     * Recover database after crash using WAL
     *
     * ARIES RECOVERY ALGORITHM:
     *
     * Phase 1: ANALYSIS
     *   - Read log from last checkpoint
     *   - Determine which transactions were active at crash
     *   - Determine which pages were dirty
     *
     * Phase 2: REDO (Repeat History)
     *   - Replay ALL logged operations
     *   - Even for uncommitted transactions!
     *   - Brings database to state just before crash
     *
     * Phase 3: UNDO
     *   - Roll back uncommitted transactions
     *   - Walk backward through their log records
     *   - Apply undo operations
     *
     * RESULT:
     *   - Committed transactions persisted
     *   - Uncommitted transactions rolled back
     *   - Database in consistent state
     *
     * CALLED: Once at database startup
     */
    void recover();

private:
    // ========================================================================
    // PRIVATE HELPER METHODS
    // ========================================================================

    /**
     * Allocate a new transaction ID
     *
     * IMPLEMENTATION:
     *   - Uses atomic fetch_add for thread safety
     *   - Monotonically increasing (never reused)
     *   - No gaps even if transaction aborts
     *
     * @return Unique transaction ID
     *
     * THREAD SAFETY: Atomic operation, safe to call concurrently
     * TIME COMPLEXITY: O(1)
     */
    txn_id_t allocateTxnId() {
        return next_txn_id_.fetch_add(1);
    }

    /**
     * Remove a transaction from active set
     *
     * CALLED BY:
     *   - commit() after finalizing transaction
     *   - abort() after rollback complete
     *
     * @param txn_id Transaction ID to remove
     *
     * IMPLEMENTATION:
     *   - Acquires txn_map_latch_ (mutex protection)
     *   - Erases from active_txns_ map
     *   - Releases unique_ptr (deletes Transaction object)
     */
    void removeTransaction(txn_id_t txn_id);

    // ========================================================================
    // PRIVATE MEMBER VARIABLES
    // ========================================================================

    /**
     * Write-ahead log for durability
     *
     * USAGE:
     *   - Write BEGIN/COMMIT/ABORT records
     *   - Write operation undo/redo records
     *   - Flush log to ensure durability
     */
    WriteAheadLog* wal_;

    /**
     * Next transaction ID to allocate
     *
     * PROPERTIES:
     *   - Atomic for thread safety
     *   - Monotonically increasing
     *   - Never wraps around (uint64_t = 2^64 transactions)
     *   - At 1M txns/sec, would take 584,942 years to overflow
     */
    std::atomic<txn_id_t> next_txn_id_;

    /**
     * Next timestamp to allocate (for MVCC)
     *
     * PROPERTIES:
     *   - Atomic for thread safety
     *   - Monotonically increasing
     *   - Used for snapshot isolation
     *   - Assigned at transaction start and commit
     */
    std::atomic<timestamp_t> next_timestamp_;

    /**
     * Map of active transactions (txn_id → Transaction object)
     *
     * LIFECYCLE:
     *   - Added by begin()
     *   - Removed by commit() or abort()
     *   - Protected by txn_map_latch_
     *
     * USAGE:
     *   - Look up transaction by ID
     *   - Iterate over active transactions
     *   - Checkpointing
     */
    std::unordered_map<txn_id_t, std::unique_ptr<Transaction>> active_txns_;

    /**
     * Mutex protecting active_txns_ map
     *
     * CRITICAL SECTIONS:
     *   - begin() (insert new transaction)
     *   - removeTransaction() (erase transaction)
     *   - getTransaction() (lookup)
     *   - getActiveTransactions() (iteration)
     */
    std::mutex txn_map_latch_;

    /**
     * Map of committed transactions (txn_id → commit timestamp)
     *
     * PURPOSE: MVCC visibility check
     *   - isVisible() checks if creator committed
     *   - Keeps transaction metadata after commit
     *   - Can be garbage collected periodically
     *
     * EXAMPLE:
     *   TXN 1 commits at ts=100
     *   committed_txns_[1] = 100
     *   Later: TXN 2 reads version created by TXN 1
     *          → Checks committed_txns_[1] exists → version visible
     *
     * OPTIMIZATION:
     *   - Could use bitmap for space efficiency
     *   - Could prune old entries (if no active txn needs them)
     */
    std::unordered_map<txn_id_t, timestamp_t> committed_txns_;

    /**
     * Mutex protecting committed_txns_ map
     *
     * CRITICAL SECTIONS:
     *   - commit() (insert)
     *   - isVisible() (lookup)
     */
    std::mutex committed_latch_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/*
 * KEY TAKEAWAYS:
 *
 * 1. ACID is the foundation of transactional databases
 *    - Every change either fully happens or doesn't happen (Atomicity)
 *    - Data stays valid according to application rules (Consistency)
 *    - Concurrent transactions don't see partial state (Isolation)
 *    - Committed changes survive crashes (Durability)
 *
 * 2. Two-Phase Locking guarantees serializability
 *    - Acquire all locks before releasing any
 *    - Prevents read-write and write-write conflicts
 *    - Trade-off: Reduced concurrency, potential deadlocks
 *
 * 3. MVCC enables high read concurrency
 *    - Keep multiple versions of each row
 *    - Readers don't block writers, writers don't block readers
 *    - Trade-off: More storage, garbage collection complexity
 *
 * 4. Timestamps determine visibility in snapshot isolation
 *    - Each transaction sees snapshot from its start time
 *    - Provides consistent reads without blocking
 *    - Prevents many anomalies (dirty reads, non-repeatable reads)
 *
 * 5. WAL + Transactions = Durability + Atomicity
 *    - WAL ensures committed changes persist (Durability)
 *    - Undo log records enable rollback (Atomicity)
 *    - ARIES recovery brings system to consistent state after crash
 *
 * INTERVIEW QUESTIONS (Try to answer before looking up!):
 *
 * 1. What's the difference between READ_COMMITTED and REPEATABLE_READ?
 *    Hint: Can you read the same row twice and get different values?
 *
 * 2. Why can't you acquire new locks in 2PL's shrinking phase?
 *    Hint: What anomaly would this enable?
 *
 * 3. How does MVCC avoid the need for read locks?
 *    Hint: What does a reader see?
 *
 * 4. Why must WAL be flushed before commit() returns?
 *    Hint: What happens if we crash immediately after commit returns?
 *
 * 5. In MVCC, can a transaction see its own uncommitted writes?
 *    Hint: Look at isVisible() implementation.
 *
 * 6. What happens if two transactions both try to update the same row?
 *    Hint: Write-write conflict - one must wait or abort.
 *
 * 7. How does the system recover uncommitted transactions after crash?
 *    Hint: ARIES undo phase - walk backward through WAL.
 *
 * 8. Why use txn_id as start timestamp?
 *    Hint: Simplification - IDs are already monotonic.
 *
 * 9. What would happen if we didn't track read/write sets?
 *    Hint: Couldn't detect conflicts for optimistic concurrency control.
 *
 * 10. Why do we need both active_txns_ and committed_txns_ maps?
 *     Hint: Active tracks lifecycle, committed tracks visibility.
 *
 * FURTHER READING:
 *
 * 1. Research Papers:
 *    - "ARIES: A Transaction Recovery Method" (Mohan et al., 1992)
 *      → The recovery algorithm every database uses
 *    - "A Critique of ANSI SQL Isolation Levels" (Berenson et al., 1995)
 *      → Anomalies that each isolation level prevents/allows
 *    - "Serializable Snapshot Isolation in PostgreSQL" (Ports & Grittner, 2012)
 *      → How PostgreSQL implements SERIALIZABLE with MVCC
 *
 * 2. Textbooks:
 *    - Database Systems: The Complete Book (Garcia-Molina et al.)
 *      → Chapter 18 (Concurrency Control), Chapter 19 (Logging/Recovery)
 *    - Transaction Processing (Gray & Reuter)
 *      → The definitive book on transactions, though quite dense
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/access/transam/xact.c
 *      → Transaction management implementation
 *    - PostgreSQL: src/backend/storage/buffer/bufmgr.c
 *      → See how MVCC interacts with buffer management
 *    - SQLite: src/wal.c
 *      → Simpler WAL implementation to study
 *
 * 4. Blog Posts:
 *    - "How Postgres Makes Transactions Atomic" (brandur.org)
 *      → Illustrated explanation of MVCC + WAL
 *    - "Understanding Database Isolation Levels" (fauna.com)
 *      → Clear examples of each isolation level's behavior
 *
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 *
 * 1. Group Commit:
 *    - Batch multiple transaction commits into one WAL flush
 *    - Huge throughput improvement (10x+)
 *    - Trade-off: Slightly higher latency per transaction
 *
 * 2. Snapshot Isolation (SSI):
 *    - Detect serialization anomalies at runtime
 *    - Abort only when conflict detected
 *    - Allows SERIALIZABLE without strict 2PL
 *
 * 3. Lock-Free Reads:
 *    - Use MVCC for all reads (no read locks)
 *    - Only writers acquire locks
 *    - Much higher read concurrency
 *
 * 4. Committed Transaction Garbage Collection:
 *    - Prune old entries from committed_txns_ map
 *    - Keep only those needed by active transactions
 *    - Prevents unbounded memory growth
 *
 * 5. Savepoints:
 *    - Partial rollback within transaction
 *    - SAVEPOINT s1; ... ROLLBACK TO s1;
 *    - Allows error recovery without aborting entire transaction
 *
 * 6. Read-Only Optimization:
 *    - Skip WAL writes for read-only transactions
 *    - Skip commit timestamp assignment
 *    - Much lower overhead
 *
 * 7. Distributed Transactions (2PC):
 *    - Two-Phase Commit protocol
 *    - Atomic commit across multiple nodes
 *    - PREPARE → COMMIT/ABORT phases
 */

} // namespace minidb
// refactor: state transitions validated via enum class
