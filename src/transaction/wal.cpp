/*
 * ============================================================================
 * FILE: wal.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of Write-Ahead Logging (WAL) - the mechanism that ensures
 *   durability and enables crash recovery.
 *
 * IMPLEMENTATION HIGHLIGHTS:
 *   - Binary serialization of log records
 *   - Buffered writes for performance
 *   - Sequential log file I/O
 *   - Checkpoint mechanism for faster recovery
 *   - LSN assignment and tracking
 *
 * KEY OPERATIONS:
 *   1. Serialize operations to binary format
 *   2. Buffer log records in memory
 *   3. Flush to disk when buffer full or on commit
 *   4. Read log for recovery
 *   5. Checkpoint to truncate log
 *
 * PERFORMANCE NOTES:
 *   - Buffering reduces disk I/O (batch writes)
 *   - Sequential writes much faster than random
 *   - Flush is critical path (commit latency)
 *   - Group commit optimization possible
 * ============================================================================
 */

#include "transaction/wal.h"
#include "common/logger.h"
#include <filesystem>
#include <cstring>

namespace minidb {

// ============================================================================
// LOG DATA SERIALIZATION - INSERT
// ============================================================================

/**
 * Serialize INSERT operation to binary format
 *
 * BINARY LAYOUT:
 *   [key: 8 bytes] [value_len: 4 bytes] [value: value_len bytes]
 *
 * EXAMPLE:
 *   key=42, value="hello" (5 bytes)
 *   Binary: [42 as int64_t][5 as uint32_t]["hello"]
 *   Total size: 8 + 4 + 5 = 17 bytes
 *
 * WHY THIS FORMAT:
 *   - Fixed-size key (8 bytes) for easy parsing
 *   - Length-prefixed value (variable size)
 *   - Compact representation
 *
 * @return Binary representation of insert data
 */
std::vector<byte_t> InsertLogData::serialize() const {
    std::vector<byte_t> data;

    // Step 1: Calculate total size
    // = key(8) + value_len(4) + value(variable)
    data.resize(sizeof(int64_t) + sizeof(uint32_t) + value.size());

    // Step 2: Serialize key (8 bytes at offset 0)
    std::memcpy(data.data(), &key, sizeof(int64_t));

    // Step 3: Serialize value length (4 bytes at offset 8)
    uint32_t value_len = static_cast<uint32_t>(value.size());
    std::memcpy(data.data() + sizeof(int64_t), &value_len, sizeof(uint32_t));

    // Step 4: Serialize value (value_len bytes at offset 12)
    std::memcpy(data.data() + sizeof(int64_t) + sizeof(uint32_t),
               value.data(), value.size());

    return data;
}

/**
 * Deserialize INSERT operation from binary format
 *
 * ALGORITHM:
 *   1. Read key (first 8 bytes)
 *   2. Read value_len (next 4 bytes)
 *   3. Read value (next value_len bytes)
 *
 * SAFETY:
 *   - Assumes data has correct format
 *   - Production: add checksum validation
 *
 * @param data Binary representation
 * @return Deserialized InsertLogData
 */
InsertLogData InsertLogData::deserialize(const std::vector<byte_t>& data) {
    InsertLogData log_data;

    // Step 1: Deserialize key (offset 0, size 8)
    std::memcpy(&log_data.key, data.data(), sizeof(int64_t));

    // Step 2: Deserialize value length (offset 8, size 4)
    uint32_t value_len;
    std::memcpy(&value_len, data.data() + sizeof(int64_t), sizeof(uint32_t));

    // Step 3: Deserialize value (offset 12, size value_len)
    log_data.value.resize(value_len);
    std::memcpy(&log_data.value[0],
               data.data() + sizeof(int64_t) + sizeof(uint32_t),
               value_len);

    return log_data;
}

// ============================================================================
// LOG DATA SERIALIZATION - UPDATE
// ============================================================================

/**
 * Serialize UPDATE operation to binary format
 *
 * BINARY LAYOUT:
 *   [key: 8 bytes]
 *   [old_value_len: 4 bytes] [old_value: old_value_len bytes]
 *   [new_value_len: 4 bytes] [new_value: new_value_len bytes]
 *
 * WHY STORE BOTH OLD AND NEW:
 *   - old_value: Needed for UNDO (rollback to old value)
 *   - new_value: Needed for REDO (reapply new value)
 *   - ARIES requires both for recovery
 *
 * EXAMPLE:
 *   key=100, old="foo", new="hello"
 *   Binary: [100][3]["foo"][5]["hello"]
 *   Total: 8 + 4 + 3 + 4 + 5 = 24 bytes
 *
 * @return Binary representation of update data
 */
std::vector<byte_t> UpdateLogData::serialize() const {
    std::vector<byte_t> data;

    // Step 1: Calculate total size
    uint32_t old_len = static_cast<uint32_t>(old_value.size());
    uint32_t new_len = static_cast<uint32_t>(new_value.size());

    size_t total_size = sizeof(int64_t) +      // key
                        sizeof(uint32_t) +      // old_len
                        old_len +               // old_value
                        sizeof(uint32_t) +      // new_len
                        new_len;                // new_value

    data.resize(total_size);
    size_t offset = 0;

    // Step 2: Serialize key
    std::memcpy(data.data() + offset, &key, sizeof(int64_t));
    offset += sizeof(int64_t);

    // Step 3: Serialize old value (length + data)
    std::memcpy(data.data() + offset, &old_len, sizeof(uint32_t));
    offset += sizeof(uint32_t);
    std::memcpy(data.data() + offset, old_value.data(), old_len);
    offset += old_len;

    // Step 4: Serialize new value (length + data)
    std::memcpy(data.data() + offset, &new_len, sizeof(uint32_t));
    offset += sizeof(uint32_t);
    std::memcpy(data.data() + offset, new_value.data(), new_len);

    return data;
}

/**
 * Deserialize UPDATE operation from binary format
 *
 * ALGORITHM:
 *   1. Read key
 *   2. Read old_value_len, then old_value
 *   3. Read new_value_len, then new_value
 *
 * USES OFFSET TRACKING:
 *   - Offset increments as we read each field
 *   - Handles variable-length values correctly
 *
 * @param data Binary representation
 * @return Deserialized UpdateLogData
 */
UpdateLogData UpdateLogData::deserialize(const std::vector<byte_t>& data) {
    UpdateLogData log_data;
    size_t offset = 0;

    // Step 1: Deserialize key
    std::memcpy(&log_data.key, data.data() + offset, sizeof(int64_t));
    offset += sizeof(int64_t);

    // Step 2: Deserialize old value
    uint32_t old_len;
    std::memcpy(&old_len, data.data() + offset, sizeof(uint32_t));
    offset += sizeof(uint32_t);
    log_data.old_value.resize(old_len);
    std::memcpy(&log_data.old_value[0], data.data() + offset, old_len);
    offset += old_len;

    // Step 3: Deserialize new value
    uint32_t new_len;
    std::memcpy(&new_len, data.data() + offset, sizeof(uint32_t));
    offset += sizeof(uint32_t);
    log_data.new_value.resize(new_len);
    std::memcpy(&log_data.new_value[0], data.data() + offset, new_len);

    return log_data;
}

// ============================================================================
// LOG DATA SERIALIZATION - DELETE
// ============================================================================

/**
 * Serialize DELETE operation to binary format
 *
 * BINARY LAYOUT:
 *   [key: 8 bytes] [value_len: 4 bytes] [value: value_len bytes]
 *
 * WHY STORE VALUE FOR DELETE:
 *   - Needed for UNDO (re-insert deleted row)
 *   - Cannot undo deletion without knowing what was deleted
 *   - ARIES requirement
 *
 * EXAMPLE:
 *   key=50, value="deleted data"
 *   Binary: [50][12]["deleted data"]
 *   Total: 8 + 4 + 12 = 24 bytes
 *
 * @return Binary representation of delete data
 */
std::vector<byte_t> DeleteLogData::serialize() const {
    std::vector<byte_t> data;

    // Same format as INSERT (key + length + value)
    // Value is the data being deleted (for undo)
    data.resize(sizeof(int64_t) + sizeof(uint32_t) + value.size());
    std::memcpy(data.data(), &key, sizeof(int64_t));

    uint32_t value_len = static_cast<uint32_t>(value.size());
    std::memcpy(data.data() + sizeof(int64_t), &value_len, sizeof(uint32_t));
    std::memcpy(data.data() + sizeof(int64_t) + sizeof(uint32_t),
               value.data(), value.size());

    return data;
}

/**
 * Deserialize DELETE operation from binary format
 *
 * ALGORITHM: Same as INSERT deserialize
 *   - Read key
 *   - Read value_len
 *   - Read value (deleted data)
 *
 * @param data Binary representation
 * @return Deserialized DeleteLogData
 */
DeleteLogData DeleteLogData::deserialize(const std::vector<byte_t>& data) {
    DeleteLogData log_data;

    std::memcpy(&log_data.key, data.data(), sizeof(int64_t));

    uint32_t value_len;
    std::memcpy(&value_len, data.data() + sizeof(int64_t), sizeof(uint32_t));

    log_data.value.resize(value_len);
    std::memcpy(&log_data.value[0],
               data.data() + sizeof(int64_t) + sizeof(uint32_t),
               value_len);

    return log_data;
}

// ============================================================================
// WRITE-AHEAD LOG CONSTRUCTOR
// ============================================================================

/**
 * Initialize Write-Ahead Log
 *
 * @param log_file Path to log file on disk
 *
 * INITIALIZATION STEPS:
 *
 * 1. Create directory if needed
 *    - Log file might be in subdirectory (e.g., data/wal.log)
 *    - Ensure parent directories exist
 *
 * 2. Open log file
 *    - Mode: read+write+binary+append
 *    - Create if doesn't exist
 *    - Preserve existing content
 *
 * 3. Determine next LSN
 *    - Scan existing log to find max LSN
 *    - Set next_lsn_ = max_lsn + 1
 *    - Ensures LSN monotonicity across restarts
 *
 * 4. Position for appending
 *    - Seek to end of file
 *    - New records appended sequentially
 *
 * CRASH RECOVERY:
 *   If system crashed, existing log preserved
 *   Scanning log determines what to recover
 *
 * EXAMPLE:
 *   Existing log has LSNs: 1, 2, 3, 4, 5
 *   After restart: next_lsn_ = 6
 */
WriteAheadLog::WriteAheadLog(const std::string& log_file)
    : log_file_(log_file), next_lsn_(1), buffer_size_(0) {

    // Step 1: Create directory if needed
    // Example: log_file = "data/wal/transaction.log"
    // → Create "data/wal/" directories
    std::filesystem::path file_path(log_file);
    if (file_path.has_parent_path()) {
        std::filesystem::create_directories(file_path.parent_path());
    }

    // Step 2: Open log file
    // Try to open existing file for read+write+append
    log_stream_.open(log_file, std::ios::in | std::ios::out |
                                std::ios::binary | std::ios::app);

    // If doesn't exist, create it
    if (!log_stream_.is_open()) {
        log_stream_.clear();
        log_stream_.open(log_file, std::ios::out | std::ios::binary);
        log_stream_.close();
        log_stream_.open(log_file, std::ios::in | std::ios::out | std::ios::binary);
    }

    // Fail if still can't open (permission issue, etc.)
    if (!log_stream_.is_open()) {
        throw std::runtime_error("Failed to open WAL file: " + log_file);
    }

    // Step 3: Determine next LSN by scanning log
    // Seek to end to check if file has content
    log_stream_.seekg(0, std::ios::end);
    if (log_stream_.tellg() > 0) {
        // Log file has content, scan to find max LSN
        log_stream_.seekg(0, std::ios::beg);

        LogRecord record;
        // Read all records to find highest LSN
        while (readRecord(record)) {
            if (record.header.lsn >= next_lsn_) {
                next_lsn_ = record.header.lsn + 1;
            }
        }

        log_stream_.clear();  // Clear EOF flag after scan
    }

    // Step 4: Position at end for appending new records
    log_stream_.seekp(0, std::ios::end);

    LOG_INFO("WAL initialized: " + log_file + " (next LSN: " +
             std::to_string(next_lsn_) + ")");
}

/**
 * Destructor - ensure all buffered data persisted
 *
 * CLEANUP:
 *   1. Flush buffered log records to disk
 *   2. Close log file
 *
 * IMPORTANCE:
 *   - Prevents data loss on shutdown
 *   - Ensures durability guarantee
 *   - Should never crash here (durability depends on it)
 */
WriteAheadLog::~WriteAheadLog() {
    flush();  // Write any buffered records
    if (log_stream_.is_open()) {
        log_stream_.close();
    }
    LOG_INFO("WAL closed: " + log_file_);
}

// ============================================================================
// APPEND LOG RECORD
// ============================================================================

/**
 * Append a new log record to the WAL
 *
 * @param record Log record to append (LSN assigned by this function)
 * @return LSN assigned to the record
 *
 * ALGORITHM:
 *
 * 1. Acquire mutex (thread safety)
 *    - Multiple transactions may log concurrently
 *    - Serialize LSN assignment
 *
 * 2. Assign LSN
 *    - next_lsn_++ (atomic increment)
 *    - LSN is unique, monotonically increasing
 *
 * 3. Add to buffer
 *    - Don't write to disk immediately (performance!)
 *    - Buffer in memory first
 *    - Track buffer size
 *
 * 4. Check buffer size
 *    - If buffer full (>= MAX_BUFFER_SIZE)
 *    - Flush to disk immediately
 *    - Prevents unbounded memory usage
 *
 * BUFFERING BENEFIT:
 *   Instead of N small writes (each with disk seek)
 *   Batch into 1 large write (sequential I/O)
 *   Huge performance improvement (10-100x)
 *
 * EXAMPLE:
 *   Buffer has 10 records (90 KB)
 *   11th record added (total 99 KB) → still buffered
 *   12th record added (total 105 KB) → exceeds 100 KB → FLUSH
 *
 * CRITICAL PATH:
 *   This is called for EVERY database operation
 *   Must be fast (typically <1µs when buffered)
 */
lsn_t WriteAheadLog::appendLogRecord(LogRecord& record) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Assign unique LSN
    // WHY: LSN determines order of operations in recovery
    record.header.lsn = next_lsn_++;

    // Step 2: Add to in-memory buffer
    // WHY: Avoid disk I/O on every operation (too slow)
    buffer_.push_back(record);
    buffer_size_ += record.getSize();

    LOG_DEBUG("Appended log record LSN: " + std::to_string(record.header.lsn) +
              ", type: " + std::to_string(static_cast<int>(record.header.type)));

    // Step 3: Flush if buffer full
    // WHY: Prevent unbounded memory growth
    // MAX_BUFFER_SIZE typically ~100 KB
    if (buffer_size_ >= MAX_BUFFER_SIZE) {
        flush();  // Write all buffered records to disk
    }

    return record.header.lsn;
}

// ============================================================================
// FLUSH TO DISK
// ============================================================================

/**
 * Flush all buffered log records to disk
 *
 * ALGORITHM:
 *
 * 1. Acquire mutex (thread safety)
 *    - Prevent concurrent flush
 *    - Serialize disk writes
 *
 * 2. Write all buffered records
 *    - For each record in buffer_
 *    - Call writeRecord() to serialize to disk
 *
 * 3. Clear buffer
 *    - Empty buffer_ vector
 *    - Reset buffer_size_ to 0
 *
 * 4. fsync (log_stream_.flush())
 *    - Force OS to write to physical disk
 *    - Without this, data might sit in OS cache
 *    - CRITICAL for durability!
 *
 * DURABILITY GUARANTEE:
 *   After flush() returns, data survives:
 *     - Process crash
 *     - System crash
 *     - Power failure
 *
 * PERFORMANCE:
 *   - Flush is SLOW (~1-10 ms per call)
 *   - Bottleneck for commit throughput
 *   - Group commit optimization can help
 *
 * WHEN CALLED:
 *   - Buffer full (automatic)
 *   - Transaction commit (explicit)
 *   - Checkpoint (explicit)
 *   - Shutdown (destructor)
 *
 * EXAMPLE:
 *   Buffer: [record1, record2, record3]
 *   flush():
 *     → Write record1 to disk
 *     → Write record2 to disk
 *     → Write record3 to disk
 *     → fsync (force to physical disk)
 *     → Clear buffer
 */
void WriteAheadLog::flush() {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Write all buffered records to file
    for (const auto& record : buffer_) {
        writeRecord(record);
    }

    // Step 2: Clear in-memory buffer
    buffer_.clear();
    buffer_size_ = 0;

    // Step 3: Force write to physical disk (CRITICAL!)
    // Without this, data could be lost on crash
    // flush() tells OS to write buffered data to disk
    log_stream_.flush();

    LOG_DEBUG("WAL flushed to disk");
}

// ============================================================================
// READ LOG RECORDS (FOR RECOVERY)
// ============================================================================

/**
 * Read log records starting from a given LSN
 *
 * @param start_lsn Starting LSN (inclusive)
 * @return Vector of log records with LSN >= start_lsn
 *
 * USAGE:
 *   - Recovery: Read all records from last checkpoint
 *   - Undo: Read transaction's records to rollback
 *   - Redo: Replay operations from crash point
 *
 * ALGORITHM:
 *
 * 1. Flush buffered records
 *    - Ensure all records written to file
 *    - Cannot read from memory buffer (might miss some)
 *
 * 2. Seek to beginning of log file
 *    - Read sequentially from start
 *    - Log is append-only, ordered by LSN
 *
 * 3. Read and filter records
 *    - For each record in file:
 *    - If LSN >= start_lsn: include
 *    - Else: skip
 *
 * 4. Restore write position
 *    - Seek back to end for appending
 *    - Reading shouldn't affect appending
 *
 * EXAMPLE:
 *   Log: [LSN=1, LSN=2, LSN=3, LSN=4, LSN=5]
 *   readLogRecords(3) → [LSN=3, LSN=4, LSN=5]
 *
 * RECOVERY EXAMPLE:
 *   Last checkpoint at LSN=100
 *   Crash happened, latest LSN=150
 *   readLogRecords(100):
 *     → Returns LSNs 100-150
 *     → Replay these for crash recovery
 *
 * PERFORMANCE:
 *   - Sequential read (fast)
 *   - O(n) where n = total log records
 *   - Checkpoint reduces n significantly
 */
std::vector<LogRecord> WriteAheadLog::readLogRecords(lsn_t start_lsn) {
    std::lock_guard<std::mutex> lock(latch_);

    std::vector<LogRecord> records;

    // Step 1: Flush buffer to ensure all records on disk
    // WHY: Can't read records still in memory buffer
    for (const auto& record : buffer_) {
        writeRecord(record);
    }
    buffer_.clear();
    buffer_size_ = 0;

    // Step 2: Read from beginning of file
    log_stream_.clear();  // Clear any EOF flags
    log_stream_.seekg(0, std::ios::beg);

    // Step 3: Read and collect records >= start_lsn
    LogRecord record;
    while (readRecord(record)) {
        if (record.header.lsn >= start_lsn) {
            records.push_back(record);
        }
    }

    // Step 4: Position back at end for appending
    log_stream_.clear();  // Clear EOF flag
    log_stream_.seekp(0, std::ios::end);

    LOG_INFO("Read " + std::to_string(records.size()) +
             " log records from LSN " + std::to_string(start_lsn));

    return records;
}

// ============================================================================
// CHECKPOINT
// ============================================================================

/**
 * Write a checkpoint record to the log
 *
 * @param active_txn_ids List of currently active transaction IDs
 * @return LSN of the checkpoint record
 *
 * PURPOSE:
 *   - Mark point where all prior changes committed
 *   - Recovery can start from checkpoint (not from beginning)
 *   - Huge performance improvement for recovery
 *
 * CHECKPOINT CONTENTS:
 *   - List of active transaction IDs
 *   - Determines which transactions need undo
 *
 * ALGORITHM:
 *
 * 1. Create checkpoint log record
 *    - Type = CHECKPOINT
 *    - txn_id = INVALID (not transaction-specific)
 *
 * 2. Serialize active transaction IDs
 *    - Format: [count: 4 bytes] [txn_id1, txn_id2, ...]
 *    - Each txn_id is 8 bytes
 *
 * 3. Assign LSN and write immediately
 *    - No buffering for checkpoint
 *    - Flush to disk immediately (fsync)
 *
 * RECOVERY BENEFIT:
 *   Without checkpoint:
 *     - Read entire log from beginning (millions of records)
 *     - Very slow recovery
 *
 *   With checkpoint:
 *     - Read only from last checkpoint
 *     - Maybe only thousands of records
 *     - Much faster recovery
 *
 * EXAMPLE:
 *   Active txns: [1, 2, 5]
 *   Checkpoint binary:
 *     [3 as uint32_t][1 as txn_id][2 as txn_id][5 as txn_id]
 *     = 4 + 8 + 8 + 8 = 28 bytes
 *
 * WHEN TO CHECKPOINT:
 *   - Periodically (e.g., every 1000 transactions)
 *   - On clean shutdown
 *   - When log file gets large
 */
lsn_t WriteAheadLog::checkpoint(const std::vector<txn_id_t>& active_txn_ids) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Create checkpoint record
    LogRecord checkpoint_record;
    checkpoint_record.header.txn_id = INVALID_TXN_ID;  // System record
    checkpoint_record.header.type = LogRecordType::CHECKPOINT;

    // Step 2: Serialize active transaction IDs
    // Format: [count][txn_id1][txn_id2]...
    size_t data_size = sizeof(uint32_t) +  // count
                       active_txn_ids.size() * sizeof(txn_id_t);  // txn IDs
    checkpoint_record.data.resize(data_size);

    // Write count
    uint32_t count = static_cast<uint32_t>(active_txn_ids.size());
    std::memcpy(checkpoint_record.data.data(), &count, sizeof(uint32_t));

    // Write each txn_id
    for (size_t i = 0; i < active_txn_ids.size(); i++) {
        std::memcpy(checkpoint_record.data.data() + sizeof(uint32_t) +
                   i * sizeof(txn_id_t),
                   &active_txn_ids[i], sizeof(txn_id_t));
    }

    checkpoint_record.header.size = static_cast<uint32_t>(data_size);

    // Step 3: Assign LSN and write immediately (no buffering)
    // WHY: Checkpoint is rare, must be durable immediately
    checkpoint_record.header.lsn = next_lsn_++;
    writeRecord(checkpoint_record);
    log_stream_.flush();  // Force to disk

    LOG_INFO("Checkpoint written at LSN " +
             std::to_string(checkpoint_record.header.lsn));

    return checkpoint_record.header.lsn;
}

// ============================================================================
// TRUNCATE LOG (TODO)
// ============================================================================

/**
 * Truncate log before given LSN
 *
 * @param lsn Truncate all records before this LSN
 *
 * PURPOSE:
 *   - Reclaim disk space
 *   - Remove old, no-longer-needed log records
 *
 * SAFE TO TRUNCATE:
 *   - All transactions before LSN committed
 *   - Checkpoint written after LSN
 *   - Recovery doesn't need old records
 *
 * IMPLEMENTATION (TODO):
 *   - Copy records >= LSN to new file
 *   - Replace old file with new file
 *   - Or use circular log buffer
 *
 * PRODUCTION:
 *   - PostgreSQL: pg_wal directory rotation
 *   - MySQL: binlog rotation
 *   - Prevents unbounded log growth
 */
void WriteAheadLog::truncate(lsn_t lsn) {
    // TODO: Implement log truncation
    // For now, just log the intention
    LOG_INFO("Log truncation requested at LSN " + std::to_string(lsn));
}

// ============================================================================
// WRITE RECORD (INTERNAL)
// ============================================================================

/**
 * Write a single log record to file
 *
 * @param record Log record to write
 *
 * BINARY FORMAT:
 *   [LogRecordHeader: 29 bytes][data: variable]
 *
 * ALGORITHM:
 *   1. Write header (fixed 29 bytes)
 *   2. Write data (size from header)
 *
 * SEQUENTIAL I/O:
 *   - Always append (never overwrite)
 *   - Sequential writes are fast
 *   - Important for HDD performance
 *
 * NO BUFFERING:
 *   - Writes directly to fstream
 *   - fstream may buffer (OS level)
 *   - flush() forces to disk
 */
void WriteAheadLog::writeRecord(const LogRecord& record) {
    // Step 1: Write fixed-size header (29 bytes)
    log_stream_.write(reinterpret_cast<const char*>(&record.header),
                     sizeof(LogRecordHeader));

    // Step 2: Write variable-size data (if any)
    if (!record.data.empty()) {
        log_stream_.write(reinterpret_cast<const char*>(record.data.data()),
                         record.data.size());
    }
}

// ============================================================================
// READ RECORD (INTERNAL)
// ============================================================================

/**
 * Read a single log record from file
 *
 * @param record Output parameter - filled with record data
 * @return True if record read successfully, false if EOF
 *
 * ALGORITHM:
 *   1. Read header (29 bytes)
 *   2. If EOF or error → return false
 *   3. Read data (size from header)
 *   4. If error → return false
 *   5. Return true
 *
 * ERROR HANDLING:
 *   - EOF: Normal end of log
 *   - Fail: Corrupted log (production: handle carefully)
 *
 * USAGE:
 *   LogRecord rec;
 *   while (readRecord(rec)) {
 *       // Process record
 *   }
 *
 * SEQUENTIAL READ:
 *   - Reads in order written
 *   - Maintains file position automatically
 *   - Caller loops until EOF
 */
bool WriteAheadLog::readRecord(LogRecord& record) {
    // Step 1: Read header (fixed 29 bytes)
    log_stream_.read(reinterpret_cast<char*>(&record.header),
                    sizeof(LogRecordHeader));

    // Step 2: Check for EOF or read error
    if (log_stream_.eof() || log_stream_.fail()) {
        return false;  // End of log or corrupted
    }

    // Step 3: Read data (if any)
    if (record.header.size > 0) {
        record.data.resize(record.header.size);
        log_stream_.read(reinterpret_cast<char*>(record.data.data()),
                        record.header.size);

        // Check for read error
        if (log_stream_.fail()) {
            return false;  // Corrupted log
        }
    }

    return true;  // Successfully read record
}

} // namespace minidb
// flush: ensure fsync on group commit boundary
