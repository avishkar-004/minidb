/*
 * ============================================================================
 * FILE: types.h
 * ============================================================================
 * PURPOSE:
 *   Defines all fundamental types and constants used throughout MiniDB.
 *   This is the foundation of the type system for the entire database.
 *
 * WHAT YOU'LL LEARN:
 *   - Database type systems and identifiers
 *   - Page-based storage concepts
 *   - Transaction isolation levels
 *   - MVCC (Multi-Version Concurrency Control) basics
 *
 * KEY CONCEPTS:
 *   1. Page-Based Storage: Data stored in fixed-size blocks (pages)
 *   2. Buffer Pool: In-memory cache of pages (identified by frame_id)
 *   3. Transactions: ACID operations with different isolation guarantees
 *   4. Records: Identified by page + slot within that page (RID)
 *
 * DESIGN DECISIONS:
 *   - PAGE_SIZE = 4KB: Balance between memory usage and I/O efficiency
 *     (Common choices: 4KB, 8KB, 16KB. PostgreSQL uses 8KB, SQLite uses 4KB)
 *   - Using type aliases for clarity and easy refactoring
 * ============================================================================
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <optional>

namespace minidb {

// ============================================================================
// BASIC TYPE DEFINITIONS
// ============================================================================
// These type aliases make the code more readable and easier to refactor.
// Instead of uint32_t everywhere, we use page_id_t which clearly indicates
// "this is a page identifier" to anyone reading the code.

/** Single byte type - used for raw data storage */
using byte_t = uint8_t;

/** Page ID - uniquely identifies a page on disk (32-bit allows 4 billion pages) */
using page_id_t = uint32_t;

/** Frame ID - identifies a page slot in the buffer pool (in-memory cache) */
using frame_id_t = uint32_t;

/** Transaction ID - uniquely identifies a transaction (64-bit for long-running systems) */
using txn_id_t = uint64_t;

/** Log Sequence Number - position in the Write-Ahead Log (WAL) */
using lsn_t = uint64_t;

/** Timestamp - used for MVCC version ordering (monotonically increasing) */
using timestamp_t = uint64_t;

/** Slot ID - identifies a record within a page (16-bit = up to 65K records per page) */
using slot_id_t = uint16_t;

// ============================================================================
// INVALID/SENTINEL VALUES
// ============================================================================
// These special values indicate "not set" or "invalid" states.
// Common pattern in C++ for optional-like semantics before std::optional.

/** Page ID 0 is reserved as invalid (similar to nullptr for pointers) */
constexpr page_id_t INVALID_PAGE_ID = 0;

/** Maximum uint32 value means "no frame" */
constexpr frame_id_t INVALID_FRAME_ID = UINT32_MAX;

/** Transaction ID 0 means no transaction */
constexpr txn_id_t INVALID_TXN_ID = 0;

/** LSN 0 means no log record */
constexpr lsn_t INVALID_LSN = 0;

// ============================================================================
// SYSTEM CONFIGURATION CONSTANTS
// ============================================================================

/**
 * Page Size: 4KB (4096 bytes)
 *
 * WHY 4KB?
 * - Matches OS page size on most systems (efficient memory mapping)
 * - Small enough to fit many pages in buffer pool
 * - Large enough to hold reasonable amount of data
 *
 * ALTERNATIVES:
 * - PostgreSQL: 8KB (better for large rows, higher overhead)
 * - MySQL InnoDB: 16KB (even larger rows, more I/O per operation)
 * - SQLite: Variable (1KB-64KB, defaultto 4KB)
 */
constexpr size_t PAGE_SIZE = 4096;

/**
 * Buffer Pool Size: 1000 pages (~ 4MB with 4KB pages)
 *
 * The buffer pool is the in-memory cache that holds frequently accessed pages.
 * Larger buffer pool = fewer disk I/Os = better performance
 *
 * This is a default value - production systems would use much more
 * (e.g., PostgreSQL might use GBs of buffer pool)
 */
constexpr size_t BUFFER_POOL_SIZE = 1000;

// ============================================================================
// B+ TREE CONFIGURATION
// ============================================================================

/**
 * Maximum keys in an internal (non-leaf) B+ Tree node
 *
 * Internal nodes store: [K1, P1, K2, P2, ..., Kn, Pn, P(n+1)]
 * where K = key, P = page pointer
 *
 * 128 keys means ~129 pointers = high fanout = shallow tree
 * A 3-level tree with fanout 128 can hold: 128 * 128 * 128 = ~2 million records
 */
constexpr size_t BPLUSTREE_INTERNAL_MAX_SIZE = 128;

/**
 * Maximum key-value pairs in a leaf B+ Tree node
 *
 * Leaf nodes store: [K1, V1, K2, V2, ..., Kn, Vn, NextLeafPointer]
 *
 * The actual number might be less depending on value size.
 * This is the maximum number of ENTRIES, not bytes.
 */
constexpr size_t BPLUSTREE_LEAF_MAX_SIZE = 128;

// ============================================================================
// RECORD IDENTIFIER (RID)
// ============================================================================

/**
 * Record ID - Uniquely identifies a record in the database
 *
 * CONCEPT:
 *   Every record has a unique address: (page_id, slot_id)
 *   - page_id: Which page the record is on
 *   - slot_id: Which slot within that page
 *
 * EXAMPLE:
 *   RID{100, 5} means: Page 100, Slot 5
 *
 * WHY THIS DESIGN?
 *   - Compact: Only 6 bytes (4 + 2)
 *   - Fast lookup: page_id → fetch page, slot_id → find record
 *   - Stable: RID doesn't change when record updated (in some designs)
 *
 * USED FOR:
 *   - Index entries (key → RID)
 *   - Foreign key references
 *   - Cursor positions
 */
struct RID {
    page_id_t page_id;  // Which page (4 bytes)
    slot_id_t slot_id;  // Which slot in that page (2 bytes)

    /** Default constructor: creates invalid RID */
    RID() : page_id(INVALID_PAGE_ID), slot_id(0) {}

    /** Construct RID with specific page and slot */
    RID(page_id_t page_id, slot_id_t slot_id)
        : page_id(page_id), slot_id(slot_id) {}

    /** Check if two RIDs point to the same record */
    bool operator==(const RID& other) const {
        return page_id == other.page_id && slot_id == other.slot_id;
    }

    /** Check if two RIDs are different */
    bool operator!=(const RID& other) const {
        return !(*this == other);
    }

    /** Check if RID is valid (has a real page) */
    bool isValid() const {
        return page_id != INVALID_PAGE_ID;
    }
};

// ============================================================================
// PAGE TYPES
// ============================================================================

/**
 * Different types of pages in the database
 *
 * WHY DIFFERENT TYPES?
 *   Different pages store different data structures and need different handling.
 *
 * TYPES:
 *   - TABLE_PAGE: Stores actual records (heap file organization)
 *   - INDEX_INTERNAL_PAGE: B+ Tree internal nodes (keys + pointers)
 *   - INDEX_LEAF_PAGE: B+ Tree leaf nodes (keys + values)
 *   - HEADER_PAGE: Metadata about the database file
 */
enum class PageType : uint8_t {
    INVALID = 0,              // Uninitialized or freed page
    TABLE_PAGE = 1,           // Contains table records
    INDEX_INTERNAL_PAGE = 2,  // B+ Tree internal node
    INDEX_LEAF_PAGE = 3,      // B+ Tree leaf node
    HEADER_PAGE = 4,          // Database metadata
};

// ============================================================================
// TRANSACTION ISOLATION LEVELS
// ============================================================================

/**
 * Isolation Levels - How much can concurrent transactions "see" each other
 *
 * SQL STANDARD (from weakest to strongest):
 *
 * 1. READ_UNCOMMITTED: Can see uncommitted changes (dirty reads)
 *    - Fastest but least safe
 *    - Rarely used in practice
 *
 * 2. READ_COMMITTED: Only see committed changes
 *    - Default in PostgreSQL, Oracle
 *    - Prevents dirty reads
 *    - But same query can return different results (non-repeatable reads)
 *
 * 3. REPEATABLE_READ: Same read always returns same result
 *    - Default in MySQL
 *    - Prevents dirty + non-repeatable reads
 *    - But new rows can appear (phantom reads)
 *
 * 4. SERIALIZABLE: Complete isolation (as if transactions ran sequentially)
 *    - Safest but slowest
 *    - Prevents all anomalies
 *
 * TRADE-OFF: Isolation ↑ = Concurrency ↓
 */
enum class IsolationLevel {
    READ_UNCOMMITTED,   // Weakest: can see uncommitted data
    READ_COMMITTED,     // Default: only see committed data
    REPEATABLE_READ,    // Stronger: consistent reads within transaction
    SERIALIZABLE        // Strongest: complete isolation
};

// ============================================================================
// TRANSACTION STATE
// ============================================================================

/**
 * States of a transaction lifecycle
 *
 * TWO-PHASE LOCKING (2PL) PROTOCOL:
 *   Transactions go through two phases:
 *
 *   1. GROWING: Acquiring locks, no releases allowed
 *      - Transaction starts here
 *      - Can read/write data
 *      - Locks accumulate
 *
 *   2. SHRINKING: Releasing locks, no new acquisitions allowed
 *      - Entered after first lock release
 *      - No new locks can be acquired
 *      - Eventually commit or abort
 *
 *   3. COMMITTED: Transaction successfully completed
 *      - Changes are permanent
 *      - All locks released
 *
 *   4. ABORTED: Transaction failed or rolled back
 *      - Changes are undone
 *      - All locks released
 *
 * WHY 2PL?
 *   Guarantees serializability (transactions appear to run sequentially)
 */
enum class TransactionState {
    GROWING,      // Acquiring locks (active transaction)
    SHRINKING,    // Releasing locks (committing/aborting)
    COMMITTED,    // Successfully committed
    ABORTED       // Rolled back
};

// ============================================================================
// LOCK MODES
// ============================================================================

/**
 * Types of locks that can be acquired
 *
 * LOCK COMPATIBILITY MATRIX:
 *
 *           | SHARED | EXCLUSIVE |
 *   --------+--------+-----------+
 *   SHARED  |   ✓    |     ✗     |
 *   EXCLUSIVE|  ✗    |     ✗     |
 *
 * SHARED (S) LOCK:
 *   - Multiple transactions can hold S lock on same item
 *   - Used for READ operations
 *   - "I'm reading this, don't let anyone modify it"
 *
 * EXCLUSIVE (X) LOCK:
 *   - Only one transaction can hold X lock
 *   - Used for WRITE operations
 *   - "I'm modifying this, don't let anyone else touch it"
 *
 * INTENTION LOCKS (for hierarchical locking):
 *   - Used when locking tables/pages/rows at multiple granularities
 *   - IS: Intent to acquire S lock on finer granularity
 *   - IX: Intent to acquire X lock on finer granularity
 *   - Not fully used in current simple implementation
 */
enum class LockMode {
    SHARED,                // Read lock (multiple readers OK)
    EXCLUSIVE,             // Write lock (exclusive access)
    INTENTION_SHARED,      // Intent to read at finer granularity
    INTENTION_EXCLUSIVE    // Intent to write at finer granularity
};

// ============================================================================
// VALUE TYPE (FOR MVCC)
// ============================================================================

/**
 * Value with versioning information for MVCC
 *
 * MULTI-VERSION CONCURRENCY CONTROL (MVCC):
 *   Instead of locking for reads, keep multiple versions of data.
 *   Each version has a timestamp.
 *
 * EXAMPLE:
 *   Time 0: value = "hello" (version = 0)
 *   Time 5: value = "world" (version = 5)
 *
 *   Transaction at time 3 sees "hello"
 *   Transaction at time 7 sees "world"
 *
 * BENEFITS:
 *   - Readers don't block writers
 *   - Writers don't block readers
 *   - Better concurrency
 *
 * COST:
 *   - More storage (multiple versions)
 *   - Garbage collection needed
 */
struct Value {
    std::string data;        // Actual value
    timestamp_t version;     // When this version was created

    /** Create empty value */
    Value() : version(0) {}

    /** Create value with specific version */
    explicit Value(const std::string& data, timestamp_t version = 0)
        : data(data), version(version) {}

    /** Get size of value in bytes */
    size_t size() const { return data.size(); }

    /** Check if value is empty */
    bool empty() const { return data.empty(); }
};

// ============================================================================
// OPERATION STATUS CODES
// ============================================================================

/**
 * Result codes for database operations
 *
 * Similar to HTTP status codes or errno in Unix.
 * Used to communicate success/failure without exceptions.
 *
 * USAGE:
 *   Status s = table->insert(key, value);
 *   if (s != Status::OK) {
 *       // Handle error
 *   }
 *
 * WHY NOT EXCEPTIONS?
 *   - More control over error handling
 *   - Better performance (no stack unwinding)
 *   - Common in database systems (RocksDB, LevelDB use similar pattern)
 */
enum class Status {
    OK,                    // Operation succeeded
    NOT_FOUND,            // Key not found in index
    DUPLICATE_KEY,        // Key already exists (for unique indexes)
    OUT_OF_MEMORY,        // Buffer pool full, can't allocate page
    IO_ERROR,             // Disk read/write failed
    INVALID_ARGUMENT,     // Bad parameter passed
    TRANSACTION_ABORTED,  // Transaction was aborted
    DEADLOCK              // Deadlock detected
};

// ============================================================================
// HELPER FUNCTIONS
// ============================================================================

/**
 * Convert Status enum to human-readable string
 *
 * USAGE:
 *   Status s = table->insert(key, value);
 *   if (s != Status::OK) {
 *       LOG_ERROR("Insert failed: " + statusToString(s));
 *   }
 *
 * Inline function: compiler can optimize away function call overhead
 */
inline std::string statusToString(Status status) {
    switch (status) {
        case Status::OK: return "OK";
        case Status::NOT_FOUND: return "NOT_FOUND";
        case Status::DUPLICATE_KEY: return "DUPLICATE_KEY";
        case Status::OUT_OF_MEMORY: return "OUT_OF_MEMORY";
        case Status::IO_ERROR: return "IO_ERROR";
        case Status::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
        case Status::TRANSACTION_ABORTED: return "TRANSACTION_ABORTED";
        case Status::DEADLOCK: return "DEADLOCK";
        default: return "UNKNOWN";
    }
}

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *   1. Type aliases improve code readability
 *   2. Page-based storage is foundation of most databases
 *   3. Isolation levels trade-off between safety and performance
 *   4. MVCC enables high concurrency by avoiding read locks
 *   5. Status codes provide clear error handling
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 10-14 (storage, indexing, transactions)
 *   - PostgreSQL source: src/include/storage/itemid.h (similar RID concept)
 *   - "Designing Data-Intensive Applications" Ch. 7 (transactions & isolation)
 *
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 *   - What is a page in database systems?
 *   - Explain different transaction isolation levels
 *   - What is MVCC and why is it useful?
 *   - How do databases identify records?
 * ============================================================================
 */
