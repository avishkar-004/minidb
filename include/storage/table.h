/**
 * ============================================================================
 * FILE: table.h
 * ============================================================================
 * PURPOSE:
 *   Defines the Table class representing a database table with indexed access.
 *   Table is the main abstraction for storing and retrieving records.
 *
 * WHAT YOU'LL LEARN:
 *   - How database tables are implemented
 *   - Index-organized table design (using B+ Tree)
 *   - CRUD operations (Create, Read, Update, Delete)
 *   - Range query support
 *   - Abstraction layers in database systems
 *
 * KEY CONCEPTS:
 *
 * 1. TABLE ABSTRACTION:
 *    - Logical collection of records (rows)
 *    - In SQL: "CREATE TABLE users (id INT, name VARCHAR)"
 *    - Provides structured access to data
 *    - Hides physical storage details from users
 *
 * 2. INDEX-ORGANIZED TABLE:
 *    - Data stored directly in index structure (B+ Tree)
 *    - No separate heap file
 *    - Similar to MySQL InnoDB's clustered index
 *
 *    EXAMPLE:
 *      INSERT INTO users VALUES (10, "Alice")
 *        ↓
 *      B+ Tree: key=10 → value="Alice"
 *
 * 3. CRUD OPERATIONS:
 *    - CREATE (Insert): Add new record
 *    - READ (Get): Retrieve by key
 *    - UPDATE: Modify existing record (delete + insert)
 *    - DELETE (Remove): Remove record
 *
 * 4. RANGE QUERIES:
 *    - Scan all records in key range [start, end]
 *    - Efficient due to B+ Tree sequential leaf access
 *    - Example: "SELECT * FROM users WHERE id BETWEEN 10 AND 20"
 *
 * DESIGN DECISIONS:
 *
 * 1. Why B+ Tree:
 *    ✓ O(log n) point queries
 *    ✓ Efficient range scans (sequential leaf access)
 *    ✓ Good disk performance (high fanout)
 *    ✗ Insert/delete may require rebalancing
 *
 * 2. Why Index-Organized:
 *    ✓ No duplication (data stored once in index)
 *    ✓ Fast primary key access
 *    ✓ Simpler implementation
 *    ✗ Secondary indexes more complex
 *    ✗ All queries must use primary key
 *
 * ALTERNATIVE DESIGNS:
 *
 * 1. Heap + Index:
 *    - Data in unordered heap file
 *    - B+ Tree index points to heap (RIDs)
 *    - PostgreSQL approach
 *    ✓ Flexible (multiple indexes)
 *    ✗ Double I/O (index + heap lookup)
 *
 * 2. Hash Table:
 *    - Fast O(1) point queries
 *    ✗ No range scans
 *    ✗ No ordering
 *    - Good for key-value stores (Redis, Memcached)
 *
 * PRODUCTION DATABASE COMPARISON:
 *
 * MySQL InnoDB:
 *   - Index-organized (clustered index on primary key)
 *   - Secondary indexes point to primary key
 *   - Our approach is similar!
 *
 * PostgreSQL:
 *   - Heap + indexes
 *   - All indexes (including PK) point to heap (CTID)
 *   - More flexible but double lookup
 *
 * SQLite:
 *   - rowid-based B-Tree
 *   - Integer primary key = rowid (fast)
 *   - Other types use separate index
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "storage/buffer_pool.h"
#include "storage/bplustree.h"
#include "storage/record.h"
#include <string>
#include <memory>

namespace minidb {

// ============================================================================
// TABLE CLASS
// ============================================================================

/**
 * Table represents a database table with indexed access
 *
 * DESIGN:
 *   - Index-organized: Data stored in B+ Tree
 *   - Primary key: int64_t (no composite keys yet)
 *   - Value: std::string (can be extended to schema)
 *
 * ARCHITECTURE:
 *
 *   Table (this class)
 *     ↓ delegates to
 *   B+ Tree Index
 *     ↓ uses
 *   Buffer Pool Manager
 *     ↓ uses
 *   Disk Manager
 *
 * EXAMPLE USAGE:
 *
 *   // Create table
 *   Table users("users", buffer_pool);
 *
 *   // Insert records
 *   users.insert(1, "Alice");
 *   users.insert(2, "Bob");
 *
 *   // Point query
 *   auto value = users.get(1);  // Returns "Alice"
 *
 *   // Range scan
 *   auto results = users.scan(1, 10);  // All records with keys 1-10
 *
 *   // Delete
 *   users.remove(2);
 *
 * THREAD SAFETY:
 *   - Delegates to B+ Tree locking
 *   - Page-level latches in buffer pool
 *   - See BPlusTree for details
 */
class Table {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Create a new table
     *
     * PARAMETERS:
     *   name: Table name (e.g., "users", "products")
     *   buffer_pool: Buffer pool manager for page caching
     *
     * INITIALIZATION:
     *   - Creates empty B+ Tree index
     *   - No pages allocated yet (lazy)
     *   - First insert will allocate root page
     *
     * EXAMPLE:
     *   BufferPoolManager* bpm = ...;
     *   Table users("users", bpm);
     *
     * NOTE: This does NOT persist table metadata
     *       (In production: catalog stores table definitions)
     */
    Table(const std::string& name, BufferPoolManager* buffer_pool);

    /**
     * Destructor
     *
     * CLEANUP:
     *   - B+ Tree automatically flushed (unique_ptr cleanup)
     *   - Pages remain in buffer pool cache
     *   - Buffer pool manager handles final flush
     */
    ~Table() = default;

    // ========================================================================
    // CRUD OPERATIONS
    // ========================================================================

    /**
     * Insert a new record into the table
     *
     * SQL EQUIVALENT:
     *   INSERT INTO table_name VALUES (key, value)
     *
     * PARAMETERS:
     *   key: Primary key (must be unique)
     *   value: Record data
     *
     * ALGORITHM:
     *   1. Delegate to B+ Tree insert
     *   2. B+ Tree finds leaf page for key
     *   3. Insert key-value pair
     *   4. Split if leaf is full
     *
     * EXAMPLE:
     *   Status s = table.insert(42, "Alice");
     *   if (s.isOk()) {
     *       // Success
     *   } else {
     *       // Key already exists (duplicate)
     *   }
     *
     * RETURNS:
     *   Status::OK if successful
     *   Status::KeyExists if key already present
     *
     * TIME COMPLEXITY: O(log n)
     *   - Tree height is log base fanout of n
     *
     * CONCURRENCY:
     *   - B+ Tree uses crabbing protocol
     *   - See lock_manager.h for details
     */
    Status insert(int64_t key, const std::string& value);

    /**
     * Retrieve a record by primary key (point query)
     *
     * SQL EQUIVALENT:
     *   SELECT * FROM table_name WHERE key = ?
     *
     * PARAMETERS:
     *   key: Primary key to search for
     *
     * ALGORITHM:
     *   1. Delegate to B+ Tree search
     *   2. Traverse from root to leaf
     *   3. Binary search in leaf for key
     *   4. Return value if found
     *
     * EXAMPLE:
     *   auto value = table.get(42);
     *   if (value.has_value()) {
     *       std::cout << "Found: " << value.value() << "\n";
     *   } else {
     *       std::cout << "Key not found\n";
     *   }
     *
     * RETURNS:
     *   std::optional with value if key exists
     *   std::nullopt if key not found
     *
     * TIME COMPLEXITY: O(log n)
     *   - Single path from root to leaf
     *
     * WHY OPTIONAL:
     *   - Type-safe way to indicate "not found"
     *   - No exceptions needed
     *   - Alternative: return Status + out parameter
     */
    std::optional<std::string> get(int64_t key);

    /**
     * Delete a record from the table
     *
     * SQL EQUIVALENT:
     *   DELETE FROM table_name WHERE key = ?
     *
     * PARAMETERS:
     *   key: Primary key of record to delete
     *
     * ALGORITHM:
     *   1. Delegate to B+ Tree remove
     *   2. Find leaf containing key
     *   3. Remove key-value pair
     *   4. Merge or redistribute if underflow
     *
     * EXAMPLE:
     *   Status s = table.remove(42);
     *   if (s.isOk()) {
     *       // Record deleted
     *   } else {
     *       // Key not found
     *   }
     *
     * RETURNS:
     *   Status::OK if deleted
     *   Status::KeyNotFound if key doesn't exist
     *
     * TIME COMPLEXITY: O(log n)
     *   - May trigger merge/redistribute
     *
     * NOTE: Physical deletion (not MVCC tombstone)
     *       In production with MVCC: mark as deleted, GC later
     */
    Status remove(int64_t key);

    // ========================================================================
    // QUERY OPERATIONS
    // ========================================================================

    /**
     * Range scan - retrieve all records in key range
     *
     * SQL EQUIVALENT:
     *   SELECT * FROM table_name WHERE key BETWEEN start_key AND end_key
     *
     * PARAMETERS:
     *   start_key: Lower bound (inclusive)
     *   end_key: Upper bound (inclusive)
     *
     * ALGORITHM:
     *   1. Find leaf containing start_key
     *   2. Scan sequentially through leaf pages
     *   3. Collect all keys in range [start, end]
     *   4. Stop when key > end_key or reach end
     *
     * EXAMPLE:
     *   // Get all records with keys 10-20
     *   auto results = table.scan(10, 20);
     *   for (const auto& kv : results) {
     *       std::cout << kv.key << ": " << kv.value << "\n";
     *   }
     *
     * RETURNS:
     *   Vector of KeyValuePair structs
     *   Empty vector if no records in range
     *
     * TIME COMPLEXITY: O(log n + k)
     *   log n: Find starting leaf
     *   k: Number of results (sequential scan)
     *
     * WHY EFFICIENT:
     *   - B+ Tree leaves are linked (sibling pointers)
     *   - Sequential disk I/O (prefetching)
     *   - No repeated root-to-leaf traversals
     *
     * USE CASES:
     *   - Date ranges: "transactions between Jan 1 and Jan 31"
     *   - Age ranges: "users aged 18-25"
     *   - Price ranges: "products $10-$50"
     */
    std::vector<KeyValuePair> scan(int64_t start_key, int64_t end_key);

    // ========================================================================
    // METADATA
    // ========================================================================

    /**
     * Get table name
     *
     * EXAMPLE:
     *   std::cout << "Table: " << table.getName() << "\n";
     *
     * USED BY:
     *   - Query execution (logging)
     *   - Error messages
     *   - Catalog operations
     */
    const std::string& getName() const { return name_; }

private:
    // ========================================================================
    // INTERNAL STATE
    // ========================================================================

    /**
     * name_: Table name
     *
     * EXAMPLES: "users", "products", "orders"
     *
     * IN PRODUCTION:
     *   - Stored in system catalog
     *   - Unique within database/schema
     *   - Used for SQL queries
     */
    std::string name_;

    /**
     * index_: B+ Tree index storing all table data
     *
     * DESIGN CHOICE: Index-organized table
     *   - All data stored in B+ Tree
     *   - No separate heap file
     *   - Primary key = search key
     *
     * OWNERSHIP:
     *   - unique_ptr: Table owns the index
     *   - Automatic cleanup on destruction
     *
     * ALTERNATIVE:
     *   - Heap file + separate indexes
     *   - More flexible but slower lookups
     */
    std::unique_ptr<BPlusTree> index_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * EXTENDING TABLE FUNCTIONALITY:
 *
 * 1. Schema Support:
 *    class Table {
 *        Schema* schema_;  // Column definitions
 *
 *        Status insert(const Row& row);  // Type-checked
 *        Row get(int64_t key);           // Structured return
 *    };
 *
 * 2. Secondary Indexes:
 *    class Table {
 *        BPlusTree* primary_index_;           // Key → Data
 *        std::map<std::string, BPlusTree*> secondary_indexes_;  // Other columns
 *
 *        // Example: Index on email column
 *        addSecondaryIndex("email");
 *        auto user = getByEmail("alice@example.com");
 *    };
 *
 * 3. Statistics:
 *    class Table {
 *        size_t row_count_;
 *        size_t page_count_;
 *        Histogram key_distribution_;
 *
 *        // For query optimization
 *        TableStats getStats();
 *    };
 *
 * 4. Partitioning:
 *    class PartitionedTable : public Table {
 *        std::vector<Table*> partitions_;
 *
 *        // Range partitioning
 *        insert(key, value) {
 *            int partition = key / 1000;
 *            partitions_[partition]->insert(key, value);
 *        }
 *    };
 *
 * PRODUCTION FEATURES:
 *
 * 1. MySQL InnoDB:
 *    - Clustered index (table) on primary key
 *    - Secondary indexes point to primary key value
 *    - AUTO_INCREMENT for primary keys
 *    - Foreign key constraints
 *
 * 2. PostgreSQL:
 *    - Heap storage (unordered)
 *    - All indexes point to heap (CTID)
 *    - TOAST for large values
 *    - Partial indexes, expression indexes
 *
 * 3. SQLite:
 *    - Rowid table (similar to our approach)
 *    - Optional WITHOUT ROWID (index-organized)
 *    - Virtual tables (custom storage)
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: Index-organized table vs heap + index?
 * A: Index-organized: Data in index, fast PK access, harder secondary indexes
 *    Heap + index: Flexible, multiple indexes, double lookup cost
 *
 * Q: Why B+ Tree for tables?
 * A: Logarithmic lookups, efficient range scans, good disk characteristics,
 *    self-balancing maintains performance
 *
 * Q: How to handle duplicate keys?
 * A: Option 1: Return error (our approach)
 *    Option 2: Allow duplicates with RID tie-breaker
 *    Option 3: Replace old value (UPSERT semantics)
 *
 * Q: How to implement UPDATE operation?
 * A: Simple: Delete old + Insert new (2 operations)
 *    Optimized: In-place update if value size unchanged
 *    MVCC: Create new version, keep old for snapshots
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 14: Indexing
 *   - MySQL InnoDB storage: https://dev.mysql.com/doc/refman/8.0/en/innodb-storage-engine.html
 *   - PostgreSQL heap: https://www.postgresql.org/docs/current/storage-page-layout.html
 *   - SQLite file format: https://www.sqlite.org/fileformat2.html
 */

} // namespace minidb
