/**
 * ============================================================================
 * FILE: table.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of Table class - database table operations.
 *
 * WHAT YOU'LL LEARN:
 *   - How table operations delegate to underlying index
 *   - Wrapper pattern for abstraction layers
 *   - Simple, clean implementation through composition
 *
 * KEY CONCEPT: DELEGATION PATTERN
 *   Table is a thin wrapper around B+ Tree index
 *   - Provides higher-level semantics (table operations)
 *   - Hides index implementation details
 *   - Enables future extensibility (swap index types, add features)
 *
 * ARCHITECTURE:
 *   User → Table (this file) → B+ Tree → Buffer Pool → Disk
 *
 * ============================================================================
 */

#include "storage/table.h"

namespace minidb {

// ============================================================================
// LIFECYCLE
// ============================================================================

/**
 * Construct a new table with a B+ Tree index
 *
 * INITIALIZATION STEPS:
 *   1. Store table name
 *   2. Create empty B+ Tree index
 *   3. Pass buffer pool to index for page management
 *
 * WHAT HAPPENS:
 *   - No disk I/O yet (lazy initialization)
 *   - B+ Tree root page allocated on first insert
 *   - Buffer pool ready to cache pages
 *
 * EXAMPLE:
 *   BufferPoolManager bpm("data.db", 100);
 *   Table users("users", &bpm);
 *   // Table ready, but no pages allocated yet
 *
 * MEMORY OWNERSHIP:
 *   - Table owns the B+ Tree (unique_ptr)
 *   - B+ Tree borrows buffer pool (raw pointer, no ownership)
 *   - Caller manages buffer pool lifetime
 *
 * WHY unique_ptr FOR INDEX:
 *   - Automatic cleanup (RAII)
 *   - Move semantics (can move table efficiently)
 *   - Prevents copying (tables should not be copied)
 */
Table::Table(const std::string& name, BufferPoolManager* buffer_pool)
    : name_(name),                                    // Step 1: Store name
      index_(std::make_unique<BPlusTree>(buffer_pool)) {  // Step 2-3: Create index
    // Initialization complete - ready for operations
}

// ============================================================================
// CRUD OPERATIONS
// ============================================================================

/**
 * Insert a record into the table
 *
 * DELEGATION:
 *   Table::insert → BPlusTree::insert → Buffer pool → Disk
 *
 * WHAT HAPPENS INSIDE B+ TREE:
 *   1. Traverse from root to appropriate leaf
 *   2. Check if key already exists
 *   3. Insert key-value pair in sorted order
 *   4. Split leaf if full (may propagate up)
 *   5. Update parent pointers if structure changed
 *
 * EXAMPLE:
 *   Table users("users", bpm);
 *
 *   // Insert first record
 *   users.insert(1, "Alice");
 *   // → B+ Tree creates root page
 *   // → Inserts (1, "Alice") in leaf
 *
 *   // Insert second record
 *   users.insert(2, "Bob");
 *   // → Adds to same leaf (if space)
 *   // → Or splits if leaf is full
 *
 * ERROR HANDLING:
 *   Returns Status::KeyExists if duplicate key
 *   Propagates any errors from B+ Tree
 *
 * COMPLEXITY: O(log n)
 *   - Amortized O(1) for splits (rare)
 */
Status Table::insert(int64_t key, const std::string& value) {
    // Delegate to B+ Tree - it handles all the complexity
    return index_->insert(key, value);
}

/**
 * Retrieve a record by primary key
 *
 * DELEGATION:
 *   Table::get → BPlusTree::search → Buffer pool → Disk
 *
 * WHAT HAPPENS INSIDE B+ TREE:
 *   1. Start at root page
 *   2. Binary search to find child pointer
 *   3. Follow pointer to next level
 *   4. Repeat until reaching leaf
 *   5. Binary search in leaf for key
 *   6. Return value if found, nullopt otherwise
 *
 * EXAMPLE:
 *   auto value = users.get(42);
 *   if (value.has_value()) {
 *       std::cout << "User: " << value.value() << "\n";
 *   } else {
 *       std::cout << "User not found\n";
 *   }
 *
 * CACHING:
 *   - Frequently accessed pages stay in buffer pool
 *   - Root page almost always cached (hot page)
 *   - Internal nodes often cached
 *   - Leaf pages may be evicted (LRU)
 *
 * COMPLEXITY: O(log n)
 *   - Best case: O(1) if tree height = 1 (small table)
 *   - Worst case: O(log n) tree traversal
 *   - Practical: 3-4 disk reads for millions of records
 */
std::optional<std::string> Table::get(int64_t key) {
    // Delegate to B+ Tree search
    return index_->search(key);
}

/**
 * Delete a record from the table
 *
 * DELEGATION:
 *   Table::remove → BPlusTree::remove → Buffer pool → Disk
 *
 * WHAT HAPPENS INSIDE B+ TREE:
 *   1. Find leaf containing key
 *   2. Remove key-value pair
 *   3. Check if leaf is underflowing (< min occupancy)
 *   4. If underflow:
 *      a. Try to borrow from sibling
 *      b. If can't borrow, merge with sibling
 *      c. May propagate changes up the tree
 *
 * EXAMPLE:
 *   Status s = users.remove(42);
 *   if (s.isOk()) {
 *       std::cout << "User deleted\n";
 *   } else {
 *       std::cout << "User not found\n";
 *   }
 *
 * PERFORMANCE NOTE:
 *   - Physical deletion (not MVCC)
 *   - Space immediately reclaimed
 *   - May cause tree rebalancing (costly)
 *   - In production: Often use tombstones instead
 *
 * COMPLEXITY: O(log n)
 *   - Amortized O(1) for merge/redistribute
 */
Status Table::remove(int64_t key) {
    // Delegate to B+ Tree remove
    return index_->remove(key);
}

// ============================================================================
// QUERY OPERATIONS
// ============================================================================

/**
 * Range scan - get all records in key range
 *
 * DELEGATION:
 *   Table::scan → BPlusTree::rangeScan → Buffer pool → Disk
 *
 * WHAT HAPPENS INSIDE B+ TREE:
 *   1. Find leaf containing start_key (log n traversal)
 *   2. Collect all keys >= start_key in this leaf
 *   3. Follow sibling pointers to next leaf
 *   4. Continue until key > end_key or no more leaves
 *
 * EXAMPLE:
 *   // Get users with IDs 100-200
 *   auto results = users.scan(100, 200);
 *
 *   std::cout << "Found " << results.size() << " users:\n";
 *   for (const auto& kv : results) {
 *       std::cout << "  ID " << kv.key << ": " << kv.value << "\n";
 *   }
 *
 * WHY EFFICIENT:
 *   - Leaf pages linked (no re-traversing from root)
 *   - Sequential disk I/O (prefetching helps)
 *   - All results in sorted order (no sorting needed)
 *
 * USE CASES:
 *   - Date ranges: "orders from Jan 1 to Jan 31"
 *   - Price ranges: "products between $10 and $50"
 *   - Pagination: "users 101-200"
 *   - Analytics: "sales in Q1 2024"
 *
 * COMPLEXITY: O(log n + k)
 *   log n: Find starting leaf
 *   k: Number of results (sequential scan)
 *
 * MEMORY CONSIDERATION:
 *   - Returns all results in vector (memory allocation)
 *   - For large ranges, consider iterator pattern
 *   - Production databases use cursors for large result sets
 *
 * EXAMPLE WITH EMPTY RANGE:
 *   auto results = users.scan(500, 600);
 *   // If no users in range → returns empty vector
 *   assert(results.empty());
 */
std::vector<KeyValuePair> Table::scan(int64_t start_key, int64_t end_key) {
    // Delegate to B+ Tree range scan
    return index_->rangeScan(start_key, end_key);
}

} // namespace minidb

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * WHY IS TABLE SO SIMPLE?
 *
 * This file demonstrates the DELEGATION PATTERN:
 *   - Table provides high-level interface (insert, get, remove, scan)
 *   - B+ Tree handles low-level details (tree structure, splitting, etc.)
 *   - Clean separation of concerns
 *
 * BENEFITS:
 *   1. Simplicity: Table code is easy to understand
 *   2. Testability: Can mock B+ Tree for testing
 *   3. Flexibility: Can swap index implementations
 *   4. Maintainability: Changes to B+ Tree don't affect Table interface
 *
 * FUTURE EXTENSIONS:
 *
 * 1. Schema Support:
 *    Status Table::insert(const Row& row) {
 *        // Validate against schema
 *        if (!schema_->validate(row)) {
 *            return Status::InvalidRow;
 *        }
 *        // Serialize row
 *        std::string serialized = row.serialize();
 *        return index_->insert(row.getPrimaryKey(), serialized);
 *    }
 *
 * 2. Statistics Tracking:
 *    Status Table::insert(int64_t key, const std::string& value) {
 *        auto status = index_->insert(key, value);
 *        if (status.isOk()) {
 *            row_count_++;         // Track insertions
 *            updateHistogram(key); // For query optimization
 *        }
 *        return status;
 *    }
 *
 * 3. Secondary Indexes:
 *    Status Table::insert(int64_t key, const std::string& value) {
 *        // Insert into primary index
 *        auto status = primary_index_->insert(key, value);
 *        if (!status.isOk()) return status;
 *
 *        // Update secondary indexes
 *        for (auto& [col_name, index] : secondary_indexes_) {
 *            auto index_key = extractColumn(value, col_name);
 *            index->insert(index_key, key);  // Index key → primary key
 *        }
 *        return Status::OK;
 *    }
 *
 * 4. Transaction Integration:
 *    Status Table::insert(Transaction* txn, int64_t key, const std::string& value) {
 *        // Acquire lock
 *        if (!lock_manager_->lockKey(txn->id(), key, LockMode::EXCLUSIVE)) {
 *            return Status::DeadlockAborted;
 *        }
 *
 *        // Log operation
 *        wal_->logInsert(txn->id(), table_name_, key, value);
 *
 *        // Perform insert
 *        return index_->insert(key, value);
 *    }
 *
 * COMPARISON WITH PRODUCTION DATABASES:
 *
 * MySQL InnoDB (storage/innobase/handler/ha_innodb.cc):
 *   - ha_innobase::write_row() - similar to our insert
 *   - ha_innobase::index_read() - similar to our get
 *   - Handles clustering, MVCC, locking, foreign keys
 *   - Much more complex but same core idea
 *
 * PostgreSQL (src/backend/access/heap/):
 *   - heap_insert() - insert into heap
 *   - index_insert() - update all indexes
 *   - Separate heap and index (not index-organized)
 *
 * SQLite (src/vdbe.c):
 *   - OP_Insert opcode - bytecode interpreter
 *   - More low-level but conceptually similar
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: Why delegate everything to B+ Tree?
 * A: Separation of concerns. Table is logical abstraction, B+ Tree handles
 *    physical storage. Enables swapping implementations, testing, evolution.
 *
 * Q: Could you use a different index structure?
 * A: Yes! Could use hash index (O(1) lookups, no ranges), skip list,
 *    radix tree, etc. Just implement same interface.
 *
 * Q: How would you add UPDATE operation?
 * A: Simple: remove(key) + insert(key, new_value)
 *    Optimized: In-place update if value size unchanged
 *    MVCC: Create new version, mark old as obsolete
 *
 * Q: What if value is very large (e.g., 1MB)?
 * A: Store value out-of-line (like PostgreSQL TOAST):
 *    - Index stores: key → value_id
 *    - Separate file stores: value_id → actual_value
 *    - Keeps B+ Tree nodes small and efficient
 */
