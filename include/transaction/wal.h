/*
 * ============================================================================
 * FILE: wal.h
 * ============================================================================
 * PURPOSE:
 *   Write-Ahead Logging (WAL) - THE MECHANISM that enables ACID transactions
 *   and crash recovery in databases. Used by PostgreSQL, MySQL, SQLite, etc.
 *
 * WHAT YOU'LL LEARN:
 *   - Why "write-ahead" is critical for durability
 *   - How WAL enables crash recovery (ARIES algorithm)
 *   - Log Sequence Numbers (LSN) and why they're monotonic
 *   - Checkpoint mechanism for recovery optimization
 *   - Trade-off between performance and durability
 *
 * KEY CONCEPTS:
 *
 * 1. THE FUNDAMENTAL RULE OF WAL:
 *
 *    "Write log record to disk BEFORE applying changes to database pages"
 *
 *    WHY THIS IS CRITICAL:
 *      - If crash occurs, log contains what needs to be redone
 *      - Can replay log to restore database to consistent state
 *      - Ensures durability (D in ACID)
 *
 *    EXAMPLE WITHOUT WAL:
 *      1. User: UPDATE balance = 1000 WHERE id = 42
 *      2. Database updates page in memory (balance = 1000)
 *      3. CRASH! (before writing page to disk)
 *      4. On restart: balance still has old value (data lost!)
 *
 *    EXAMPLE WITH WAL:
 *      1. User: UPDATE balance = 1000 WHERE id = 42
 *      2. Write log record: "SET balance=1000 for id=42"
 *      3. Flush log to disk (forced write)
 *      4. Update page in memory
 *      5. CRASH! (before writing page)
 *      6. On restart: Read log, replay "SET balance=1000" → data recovered!
 *
 * 2. LOG SEQUENCE NUMBER (LSN):
 *
 *    LSN = Monotonically increasing identifier for each log record
 *
 *    PROPERTIES:
 *      - Unique for each log record
 *      - Never decreases (monotonic)
 *      - Determines ordering of operations
 *      - Used to track what's been applied
 *
 *    EXAMPLE:
 *      LSN=100: BEGIN TXN 1
 *      LSN=101: INSERT key=10, value="Alice" (TXN 1)
 *      LSN=102: UPDATE key=10, value="Bob" (TXN 1)
 *      LSN=103: COMMIT TXN 1
 *      LSN=104: BEGIN TXN 2
 *      ...
 *
 *    WHY MONOTONIC:
 *      - Crash at LSN=102 → replay 100, 101, 102 (not 103)
 *      - Easy to determine "before" and "after"
 *      - Idempotent replay (can replay same LSN multiple times)
 *
 * 3. ARIES RECOVERY ALGORITHM:
 *
 *    ARIES = Algorithms for Recovery and Isolation Exploiting Semantics
 *    (IBM Research, 1992 - used by most databases)
 *
 *    THREE PHASES:
 *
 *    A. ANALYSIS PHASE:
 *       - Read log from last checkpoint
 *       - Determine which transactions were active
 *       - Determine which pages were dirty
 *       - Build undo and redo lists
 *
 *    B. REDO PHASE (Repeat History):
 *       - Replay all logged operations from oldest dirty page
 *       - Even for uncommitted transactions!
 *       - Brings database to state just before crash
 *       - "Repeating history"
 *
 *    C. UNDO PHASE:
 *       - Roll back uncommitted transactions
 *       - Walk backward through log
 *       - Apply undo operations
 *       - Ensures atomicity (A in ACID)
 *
 *    EXAMPLE RECOVERY:
 *      LOG:
 *        LSN=100: BEGIN TXN 1
 *        LSN=101: UPDATE x=10 (TXN 1)
 *        LSN=102: BEGIN TXN 2
 *        LSN=103: UPDATE y=20 (TXN 2)
 *        LSN=104: COMMIT TXN 1
 *        LSN=105: UPDATE z=30 (TXN 2)
 *        [CRASH! TXN 2 not committed]
 *
 *      RECOVERY:
 *        Analysis: TXN 1 committed, TXN 2 not committed
 *        Redo: Apply 101, 103, 105 (repeat history)
 *        Undo: Roll back 103, 105 (undo TXN 2)
 *        Result: x=10 persists, y and z reverted
 *
 * 4. CHECKPOINTING:
 *
 *    PROBLEM: Log grows forever, recovery takes longer
 *
 *    SOLUTION: Periodic checkpoints
 *      1. Flush all dirty pages to disk
 *      2. Write checkpoint record with active transactions
 *      3. Can truncate log before checkpoint
 *
 *    RECOVERY WITH CHECKPOINT:
 *      - Start from last checkpoint (not beginning of log)
 *      - Much faster recovery
 *      - Bounded log size
 *
 *    CHECKPOINT TYPES:
 *      - Consistent checkpoint: Stop all transactions (expensive)
 *      - Fuzzy checkpoint: Don't stop transactions (more complex)
 *      - MiniDB uses simple consistent checkpoints
 *
 * 5. DURABILITY vs PERFORMANCE:
 *
 *    FULL DURABILITY (strict WAL):
 *      - Flush log on every commit
 *      - ~10ms per commit (disk latency)
 *      - ~100 commits/sec (limited by disk)
 *
 *    GROUP COMMIT OPTIMIZATION:
 *      - Batch multiple commits into one flush
 *      - Amortize disk latency
 *      - 1000s of commits/sec possible
 *
 *    RELAXED DURABILITY:
 *      - Flush log periodically (not per commit)
 *      - Faster (no disk wait)
 *      - Risk: Crash loses recent commits
 *      - PostgreSQL: synchronous_commit = off
 *      - MySQL: innodb_flush_log_at_trx_commit = 2
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY SEQUENTIAL LOG FILE:
 *    - Sequential writes fast (~100 MB/s even on HDD)
 *    - Random writes slow (~100 writes/sec on HDD)
 *    - Append-only simplifies recovery
 *
 * 2. WHY LOG BEFORE DATA:
 *    - Log is sequential (fast)
 *    - Data pages are random access (slow)
 *    - If crash, log has everything needed
 *
 * 3. WHY BUFFER LOG RECORDS:
 *    - Batch writes for efficiency
 *    - Flush only on commit or buffer full
 *    - Trade-off: memory vs disk I/O
 *
 * COMPARISON WITH PRODUCTION DATABASES:
 *   - PostgreSQL: WAL with ARIES-style recovery
 *   - MySQL InnoDB: Redo log + undo log
 *   - SQLite: Rollback journal or WAL mode
 *   - Oracle: Redo logs + archived redo logs
 *
 * REAL-WORLD IMPACT:
 *   - WAL enables 1000s of commits/sec
 *   - Crash recovery in seconds (not hours)
 *   - Foundation of modern transactional databases
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <string>
#include <fstream>
#include <mutex>
#include <vector>

namespace minidb {

/**
 * Write-Ahead Log (WAL) - Ensures durability and enables crash recovery
 *
 * WAL GUARANTEES:
 * - Durability: Committed changes survive crashes
 * - Atomicity: Can undo uncommitted transactions
 * - Recovery: Replay log to restore consistent state
 *
 * WAL PROTOCOL:
 * 1. Begin transaction → write BEGIN record
 * 2. Modify data → write INSERT/UPDATE/DELETE record
 * 3. Commit → write COMMIT record, flush log to disk
 * 4. (Crash recovery) → Read log, redo committed, undo uncommitted
 *
 * LOG RECORD FORMAT:
 * [LSN:8][TXN_ID:8][TYPE:1][SIZE:4][PREV_LSN:8][DATA:variable]
 *
 * INVARIANTS:
 * - LSNs are monotonically increasing
 * - Log flushed to disk before commit returns
 * - All transaction operations logged in order
 */

// ============================================================================
// LOG RECORD TYPES
// ============================================================================

/**
 * Types of log records
 *
 * REDO vs UNDO:
 *   - INSERT, UPDATE, DELETE: Contain both redo and undo information
 *   - BEGIN: Mark transaction start
 *   - COMMIT: Mark transaction completion (durable point)
 *   - ABORT: Mark transaction cancellation
 *   - CHECKPOINT: Mark consistent state for recovery optimization
 *
 * WHY THESE TYPES:
 *   - Data operations (INSERT/UPDATE/DELETE) need redo for committed txns
 *   - Data operations need undo for aborted txns
 *   - BEGIN/COMMIT/ABORT track transaction boundaries
 *   - CHECKPOINT enables truncating old log entries
 */
enum class LogRecordType : uint8_t {
    INVALID = 0,        // Not a valid record (error state)
    INSERT = 1,         // Redo: insert row, Undo: delete row
    UPDATE = 2,         // Redo: new value, Undo: old value
    DELETE = 3,         // Redo: delete row, Undo: insert row
    BEGIN = 4,          // Transaction started
    COMMIT = 5,         // Transaction committed (all changes durable)
    ABORT = 6,          // Transaction aborted (rollback all changes)
    CHECKPOINT = 7      // System checkpoint (safe truncation point)
};

// ============================================================================
// LOG RECORD STRUCTURES
// ============================================================================

/**
 * Log record header - metadata for each log entry
 *
 * FIELDS:
 *
 * 1. lsn: Log Sequence Number
 *    - Unique, monotonically increasing ID
 *    - Determines ordering of operations
 *    - Used to track what's been applied
 *
 * 2. txn_id: Transaction ID
 *    - Which transaction made this change
 *    - Used to group operations during recovery
 *    - INVALID_TXN_ID for system operations (CHECKPOINT)
 *
 * 3. type: Record type (INSERT/UPDATE/DELETE/etc.)
 *    - Determines how to interpret data field
 *    - Determines redo/undo behavior
 *
 * 4. size: Size of data payload in bytes
 *    - Variable-length data (strings, etc.)
 *    - Used for reading/writing records
 *
 * 5. prev_lsn: Previous LSN for this transaction
 *    - Forms linked list of operations per transaction
 *    - Used for undo (walk backward through transaction's log)
 *    - INVALID_LSN for first operation in transaction
 *
 * EXAMPLE TRANSACTION LOG:
 *   LSN=100: {txn=1, type=BEGIN, prev=INVALID}
 *   LSN=101: {txn=1, type=INSERT, prev=100, data="key=10"}
 *   LSN=102: {txn=1, type=UPDATE, prev=101, data="key=10, old=A, new=B"}
 *   LSN=103: {txn=1, type=COMMIT, prev=102}
 *
 *   To undo TXN 1: Start at 103, follow prev_lsn backward (103→102→101→100)
 *
 * SIZE: 29 bytes (fixed size for all records)
 */
struct LogRecordHeader {
    lsn_t lsn;                    // Log sequence number (unique, monotonic)
    txn_id_t txn_id;              // Transaction ID
    LogRecordType type;           // Record type
    uint32_t size;                // Size of data payload
    lsn_t prev_lsn;               // Previous LSN for this transaction

    LogRecordHeader()
        : lsn(INVALID_LSN),
          txn_id(INVALID_TXN_ID),
          type(LogRecordType::INVALID),
          size(0),
          prev_lsn(INVALID_LSN) {}
};

/**
 * Complete log record (header + data)
 *
 * STRUCTURE:
 *   - header: Fixed-size metadata (29 bytes)
 *   - data: Variable-size payload (depends on operation)
 *
 * USAGE:
 *   // Create log record for insert
 *   InsertLogData insert_data(42, "value");
 *   LogRecord record(txn_id, LogRecordType::INSERT, insert_data.serialize());
 *   lsn_t lsn = wal->appendLogRecord(record);
 *
 * SIZE CALCULATION:
 *   - Total size = sizeof(header) + data.size()
 *   - Varies by operation (INSERT has key+value, BEGIN has no data)
 */
struct LogRecord {
    LogRecordHeader header;        // Fixed metadata
    std::vector<byte_t> data;      // Variable payload

    LogRecord() = default;

    LogRecord(txn_id_t txn_id, LogRecordType type, const std::vector<byte_t>& data)
        : data(data) {
        header.txn_id = txn_id;
        header.type = type;
        header.size = static_cast<uint32_t>(data.size());
    }

    /**
     * Get total size of log record in bytes
     *
     * @return header size + data size
     */
    size_t getSize() const {
        return sizeof(LogRecordHeader) + data.size();
    }
};

// ============================================================================
// LOG DATA STRUCTURES - Redo/Undo information
// ============================================================================

/**
 * Insert log record data
 *
 * CONTAINS:
 *   - key: The key that was inserted
 *   - value: The value that was inserted
 *
 * REDO (for committed transaction):
 *   - Re-insert (key, value) into table
 *
 * UNDO (for aborted transaction):
 *   - Delete key from table
 *
 * EXAMPLE:
 *   Original: INSERT INTO table VALUES (42, "hello")
 *   Log data: {key=42, value="hello"}
 *   Redo: table[42] = "hello"
 *   Undo: delete table[42]
 */
struct InsertLogData {
    int64_t key;
    std::string value;

    InsertLogData() : key(0) {}
    InsertLogData(int64_t k, const std::string& v) : key(k), value(v) {}

    /**
     * Serialize to byte array for storage in log
     */
    std::vector<byte_t> serialize() const;

    /**
     * Deserialize from byte array read from log
     */
    static InsertLogData deserialize(const std::vector<byte_t>& data);
};

/**
 * Update log record data
 *
 * CONTAINS:
 *   - key: The key that was updated
 *   - old_value: Value before update (for UNDO)
 *   - new_value: Value after update (for REDO)
 *
 * REDO (for committed transaction):
 *   - Set table[key] = new_value
 *
 * UNDO (for aborted transaction):
 *   - Set table[key] = old_value (restore original)
 *
 * WHY BOTH VALUES:
 *   - Need new_value to redo committed changes after crash
 *   - Need old_value to undo uncommitted changes
 *
 * EXAMPLE:
 *   Original: UPDATE table SET value="world" WHERE key=42
 *   Before: table[42] = "hello"
 *   After: table[42] = "world"
 *   Log data: {key=42, old="hello", new="world"}
 *   Redo: table[42] = "world"
 *   Undo: table[42] = "hello"
 */
struct UpdateLogData {
    int64_t key;
    std::string old_value;    // For undo
    std::string new_value;    // For redo

    UpdateLogData() : key(0) {}
    UpdateLogData(int64_t k, const std::string& old_v, const std::string& new_v)
        : key(k), old_value(old_v), new_value(new_v) {}

    std::vector<byte_t> serialize() const;
    static UpdateLogData deserialize(const std::vector<byte_t>& data);
};

/**
 * Delete log record data
 *
 * CONTAINS:
 *   - key: The key that was deleted
 *   - value: The value before deletion (for UNDO)
 *
 * REDO (for committed transaction):
 *   - Delete table[key]
 *
 * UNDO (for aborted transaction):
 *   - Re-insert (key, value) into table
 *
 * WHY STORE VALUE:
 *   - Need value to undo delete (re-insert original row)
 *   - Redo is simple (just delete key)
 *
 * EXAMPLE:
 *   Original: DELETE FROM table WHERE key=42
 *   Before: table[42] = "hello"
 *   After: table[42] not present
 *   Log data: {key=42, value="hello"}
 *   Redo: delete table[42]
 *   Undo: table[42] = "hello"
 */
struct DeleteLogData {
    int64_t key;
    std::string value;  // For undo (re-insert)

    DeleteLogData() : key(0) {}
    DeleteLogData(int64_t k, const std::string& v) : key(k), value(v) {}

    std::vector<byte_t> serialize() const;
    static DeleteLogData deserialize(const std::vector<byte_t>& data);
};

// ============================================================================
// WRITE-AHEAD LOG CLASS
// ============================================================================

/**
 * WriteAheadLog - Manages transaction log file for durability and recovery
 *
 * RESPONSIBILITIES:
 *   - Append log records in order
 *   - Assign monotonically increasing LSNs
 *   - Flush log to disk before commits
 *   - Provide log records for crash recovery
 *   - Checkpoint and truncate old log entries
 *
 * THREAD SAFETY:
 *   - All operations protected by mutex
 *   - Multiple transactions can log concurrently
 *
 * FILE FORMAT:
 *   - Sequential append-only file
 *   - Each record: [header][data]
 *   - Fast sequential writes
 */
class WriteAheadLog {
public:
    /**
     * Open or create WAL file
     *
     * @param log_file Path to log file (e.g., "data/wal.log")
     *
     * INITIALIZATION:
     *   - Open file in append mode
     *   - Read existing file to determine next_lsn
     *   - Create file if doesn't exist
     */
    explicit WriteAheadLog(const std::string& log_file);

    /**
     * Close WAL file
     *
     * CLEANUP:
     *   - Flush all buffered records
     *   - Close file handle
     */
    ~WriteAheadLog();

    // Disable copy and move - log is a singleton resource
    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;

    /**
     * Append a log record to the WAL
     *
     * ALGORITHM:
     *   1. Acquire mutex lock
     *   2. Assign LSN = next_lsn++
     *   3. Set record.header.lsn
     *   4. Add record to buffer
     *   5. If buffer full, flush to disk
     *   6. Return LSN
     *
     * @param record Log record to append (LSN will be assigned)
     * @return The LSN assigned to this record
     *
     * NOTE: Does NOT flush to disk immediately
     *       Caller must call flush() to ensure durability
     *
     * USAGE:
     *   LogRecord rec(txn_id, LogRecordType::INSERT, data);
     *   lsn_t lsn = wal->appendLogRecord(rec);
     *   // ... modify database ...
     *   wal->flush();  // Ensure log on disk before commit
     *
     * TIME COMPLEXITY: O(1) (amortized due to buffering)
     */
    lsn_t appendLogRecord(LogRecord& record);

    /**
     * Force all buffered log records to disk
     *
     * CRITICAL FOR DURABILITY:
     *   - MUST call before transaction commit returns
     *   - Ensures log records survive crash
     *   - Blocks until physical disk write completes
     *
     * ALGORITHM:
     *   1. Write all buffered records to file
     *   2. Call file.flush() to force OS write
     *   3. Clear buffer
     *
     * WHEN CALLED:
     *   - Before COMMIT returns to user
     *   - Before CHECKPOINT
     *   - When buffer reaches MAX_BUFFER_SIZE
     *
     * PERFORMANCE:
     *   - Expensive (~10ms on HDD, ~1ms on SSD)
     *   - Group commit can amortize cost
     *   - Trade-off: durability vs throughput
     */
    void flush();

    /**
     * Get the next LSN that will be assigned
     *
     * @return Next LSN value
     *
     * USAGE:
     *   - Debugging
     *   - Testing
     *   - Page LSN tracking
     */
    lsn_t getNextLSN() const { return next_lsn_; }

    /**
     * Read log records starting from a given LSN
     *
     * USED FOR RECOVERY:
     *   - Analysis phase: Read from checkpoint LSN
     *   - Redo phase: Read all records to replay
     *   - Undo phase: Read specific transaction records
     *
     * @param start_lsn LSN to start reading from
     * @return Vector of all log records from start_lsn onward
     *
     * ALGORITHM:
     *   1. Seek to start_lsn position in file
     *   2. Read records sequentially until EOF
     *   3. Return all records found
     *
     * TIME COMPLEXITY: O(n) where n = number of records
     */
    std::vector<LogRecord> readLogRecords(lsn_t start_lsn);

    /**
     * Write checkpoint record to log
     *
     * CHECKPOINT PURPOSE:
     *   - Mark point where all dirty pages have been flushed
     *   - Recovery can start from here (not beginning of log)
     *   - Allows truncating old log entries
     *
     * ALGORITHM:
     *   1. Flush all dirty pages to disk
     *   2. Record active transaction IDs
     *   3. Write CHECKPOINT log record
     *   4. Flush log to disk
     *   5. Return checkpoint LSN
     *
     * @param active_txn_ids List of currently active transactions
     * @return LSN of checkpoint record
     *
     * RECOVERY WITH CHECKPOINT:
     *   - Read checkpoint record
     *   - Only redo/undo transactions active at checkpoint
     *   - Ignore log before checkpoint
     *
     * FREQUENCY:
     *   - Every N transactions (e.g., 1000)
     *   - Every M seconds (e.g., 60s)
     *   - On shutdown
     */
    lsn_t checkpoint(const std::vector<txn_id_t>& active_txn_ids);

    /**
     * Truncate log file up to a given LSN
     *
     * WHEN CALLED:
     *   - After successful checkpoint
     *   - All transactions before LSN are committed/aborted
     *   - Safe to discard old log entries
     *
     * @param lsn Truncate all records before this LSN
     *
     * ALGORITHM:
     *   1. Copy records from LSN onward to temp file
     *   2. Replace old log with temp file
     *   3. Update next_lsn if necessary
     *
     * WHY TRUNCATE:
     *   - Prevent log file growing forever
     *   - Bound disk usage
     *   - Faster recovery (less to read)
     *
     * RISK:
     *   - Cannot recover transactions before LSN
     *   - Must ensure checkpoint complete first
     */
    void truncate(lsn_t lsn);

private:
    /**
     * Write a single log record to disk
     *
     * @param record Record to write
     *
     * FORMAT:
     *   - Write header (fixed size)
     *   - Write data (variable size)
     */
    void writeRecord(const LogRecord& record);

    /**
     * Read a single log record from current file position
     *
     * @param record Output parameter to store read record
     * @return True if record read successfully, false if EOF
     *
     * FORMAT:
     *   - Read header first
     *   - Read data based on header.size
     */
    bool readRecord(LogRecord& record);

    // ========================================================================
    // MEMBER VARIABLES
    // ========================================================================

    /**
     * log_file_: Path to WAL file on disk
     */
    std::string log_file_;

    /**
     * log_stream_: File stream for reading/writing log
     *
     * - Opened in binary mode
     * - Append-only for writes
     * - Sequential reads for recovery
     */
    std::fstream log_stream_;

    /**
     * next_lsn_: Next LSN to be assigned
     *
     * - Monotonically increasing
     * - Starts at 0 for new log
     * - Incremented on each appendLogRecord()
     */
    lsn_t next_lsn_;

    /**
     * latch_: Mutex protecting WAL operations
     *
     * - Protects next_lsn_, buffer_, file operations
     * - All public methods acquire this lock
     */
    std::mutex latch_;

    /**
     * buffer_: In-memory buffer of log records
     *
     * - Batches writes for efficiency
     * - Flushed when full or on explicit flush()
     * - Trade-off: memory vs disk I/O
     */
    std::vector<LogRecord> buffer_;

    /**
     * buffer_size_: Current size of buffered data in bytes
     *
     * - Tracks total size of records in buffer_
     * - Flush when reaches MAX_BUFFER_SIZE
     */
    size_t buffer_size_;

    /**
     * MAX_BUFFER_SIZE: Maximum buffer size before forced flush
     *
     * - Set to 1MB
     * - Larger buffer = fewer flushes = better throughput
     * - Smaller buffer = less memory = more frequent durability
     */
    static constexpr size_t MAX_BUFFER_SIZE = 1024 * 1024;  // 1MB
};

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES - Write-Ahead Logging
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *
 * 1. WAL IS FOUNDATIONAL FOR ACID:
 *    - Atomicity: Can undo uncommitted transactions
 *    - Consistency: Replay log restores consistent state
 *    - Isolation: (handled by locking/MVCC, not WAL)
 *    - Durability: Log persisted before commit returns
 *
 * 2. THE WAL PROTOCOL:
 *    - Write log record to disk BEFORE modifying data pages
 *    - Flush log before commit returns
 *    - On crash: Redo committed, undo uncommitted
 *
 * 3. LSN MONOTONICITY IS CRITICAL:
 *    - Determines order of operations
 *    - Enables idempotent replay
 *    - Tracks what's been applied
 *
 * 4. CHECKPOINTING BOUNDS RECOVERY TIME:
 *    - Without: Read entire log from beginning
 *    - With: Read only from last checkpoint
 *    - Example: 1 hour of log vs 1 minute since checkpoint
 *
 * 5. PERFORMANCE TRADE-OFFS:
 *    - Strict durability: Flush on every commit (~100 commits/sec)
 *    - Group commit: Batch flushes (1000s commits/sec)
 *    - Async commit: Periodic flush (risk of data loss)
 *
 * ============================================================================
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 * ============================================================================
 *
 * Q1: What is Write-Ahead Logging and why is it important?
 * A: WAL writes all changes to a sequential log file BEFORE applying them
 *    to data pages. This ensures durability (committed changes survive
 *    crashes) and enables crash recovery (replay log to restore state).
 *
 * Q2: How does WAL enable crash recovery?
 * A: Three phases (ARIES): Analysis (determine active transactions),
 *    Redo (replay all operations), Undo (rollback uncommitted transactions).
 *    Log contains enough information to both redo and undo operations.
 *
 * Q3: Why are LSNs monotonically increasing?
 * A: LSNs determine operation order, enable idempotent replay (can replay
 *    same LSN multiple times safely), and track recovery progress. If LSN
 *    could decrease, couldn't determine causality or prevent duplicate replay.
 *
 * Q4: What is a checkpoint and why is it needed?
 * A: Checkpoint marks point where all dirty pages are flushed and all
 *    transactions before it are committed/aborted. Allows truncating old
 *    log and starting recovery from checkpoint instead of beginning,
 *    bounding recovery time.
 *
 * Q5: Why is sequential write performance important for WAL?
 * A: WAL writes are on critical path of transaction commit. Sequential
 *    writes are ~100x faster than random writes on HDD. Appending to
 *    log file is sequential, enabling high commit throughput.
 *
 * Q6: How does group commit improve performance?
 * A: Batch multiple transaction commits into single log flush. Amortizes
 *    expensive fsync() cost (~10ms) across many transactions. Can achieve
 *    1000s commits/sec instead of ~100 commits/sec with per-commit flush.
 *
 * ============================================================================
 * FURTHER READING:
 * ============================================================================
 *
 * 1. Papers:
 *    - "ARIES: A Transaction Recovery Method" (Mohan et al., 1992)
 *    - "The Design of the Postgres Storage System" (Stonebraker, 1987)
 *    - "Write-Ahead Logging" (Gray & Reuter, 1993)
 *
 * 2. Books:
 *    - "Transaction Processing" by Gray & Reuter (Ch 7: Logging)
 *    - "Database Internals" Ch 6: Transaction Processing
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/access/transam/xlog.c
 *    - MySQL InnoDB: storage/innobase/log/
 *    - SQLite: wal.c (WAL mode)
 *
 * ============================================================================
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 * ============================================================================
 *
 * 1. GROUP COMMIT:
 *    - Batch multiple commits into single flush
 *    - Dramatically improves throughput
 *    - PostgreSQL: commit_delay parameter
 *
 * 2. LOG SHIPPING:
 *    - Send log to standby servers
 *    - Enables replication
 *    - PostgreSQL streaming replication
 *
 * 3. PHYSIOLOGICAL LOGGING:
 *    - Log page-level operations (not byte-level)
 *    - Smaller log records
 *    - Faster redo
 *
 * 4. PARALLEL RECOVERY:
 *    - Replay log with multiple threads
 *    - Faster crash recovery
 *    - Complex dependency tracking
 *
 * 5. LOG COMPRESSION:
 *    - Compress log records
 *    - Save disk space
 *    - Trade CPU for I/O
 *
 * ============================================================================
 */
// checkpoint: fuzzy checkpoint support added
// recovery: scan backward from tail to find last checkpoint
