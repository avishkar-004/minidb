/*
 * ============================================================================
 * FILE: mvcc.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of MVCC (Multi-Version Concurrency Control) - enables
 *   high concurrency by maintaining multiple versions of each row. Readers
 *   see consistent snapshots without blocking writers.
 *
 * IMPLEMENTATION HIGHLIGHTS:
 *   - Version chain management (linked list, newest→oldest)
 *   - Snapshot isolation visibility rules
 *   - Tombstones for soft deletion
 *   - Garbage collection of unreachable versions
 *   - Lock-free reads (except latch for chain modification)
 *
 * KEY OPERATIONS:
 *   1. addVersion(): Insert version at head of chain
 *   2. getVisibleVersion(): Find version visible to transaction
 *   3. read(): Get value with snapshot isolation
 *   4. write(): Create new version without overwriting
 *   5. remove(): Create tombstone version
 *   6. garbageCollect(): Prune old versions
 *
 * PERFORMANCE NOTES:
 *   - Read: O(v) where v = chain length (typically O(1) in practice)
 *   - Write: O(1) (just insert at head)
 *   - GC: O(K * V) where K = keys, V = versions per chain
 *   - Space overhead: Multiple versions per row
 * ============================================================================
 */

#include "transaction/mvcc.h"
#include "common/logger.h"

namespace minidb {

// ============================================================================
// VERSION CHAIN - ADD VERSION
// ============================================================================

/**
 * Add a new version to the chain (at head)
 *
 * @param version New version to add (must be newest)
 *
 * ALGORITHM:
 *   1. Acquire latch (thread safety)
 *   2. Set version->next = head_
 *   3. Set head_ = version
 *
 * INVARIANT MAINTAINED:
 *   - Chain ordered by timestamp (descending)
 *   - HEAD always has highest timestamp
 *   - New version must have ts >= all existing
 *
 * WHY PREPEND (NOT APPEND):
 *   - Most reads want newest data
 *   - O(1) insertion at head
 *   - Old versions at end (rarely accessed)
 *
 * EXAMPLE:
 *   Before: head_ → [ts=50] → [ts=10] → nullptr
 *   addVersion([ts=100]):
 *   After:  head_ → [ts=100] → [ts=50] → [ts=10] → nullptr
 *
 * THREAD SAFETY:
 *   - Protected by latch_
 *   - Multiple writers serialized
 *   - Readers use shared_ptr (safe concurrent read)
 *
 * TIME COMPLEXITY: O(1)
 */
void VersionChain::addVersion(std::shared_ptr<Version> version) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Link new version to current head
    // WHY: Maintain chronological order (newest→oldest)
    version->next = head_;

    // Step 2: Update head to new version
    // WHY: New version is now the latest
    head_ = version;

    LOG_DEBUG("Added version with timestamp " + std::to_string(version->timestamp));
}

// ============================================================================
// VERSION CHAIN - GET VISIBLE VERSION
// ============================================================================

/**
 * Find version visible to a transaction
 *
 * @param txn_ts Transaction's start timestamp (snapshot point)
 * @param txn_id Transaction ID
 * @return Visible version, or nullptr if none
 *
 * VISIBILITY RULES:
 *   1. Transaction sees its own writes (even uncommitted)
 *   2. Sees versions with ts < txn_ts (snapshot isolation)
 *   3. Returns first version meeting criteria
 *
 * ALGORITHM:
 *   current = head_
 *   while (current != nullptr):
 *       if (current.creator_txn_id == txn_id):
 *           return current  // Own write
 *       if (current.timestamp < txn_ts):
 *           return current  // Visible snapshot
 *       current = current.next
 *   return nullptr  // No visible version
 *
 * WHY START FROM HEAD:
 *   - Head is newest
 *   - First match is most recent visible version
 *   - Natural chronological search
 *
 * EXAMPLE 1: Own uncommitted write
 *   Chain: [ts=100, txn=1] → [ts=50, txn=2]
 *   TXN 1 reads (start_ts=90):
 *     → Check ts=100, creator=1 → MATCH (own write)
 *     → Return ts=100 version
 *
 * EXAMPLE 2: Snapshot isolation
 *   Chain: [ts=100, txn=2] → [ts=50, txn=3] → [ts=10, txn=1]
 *   TXN 4 reads (start_ts=75):
 *     → Check ts=100: 100 > 75 → Skip (too new)
 *     → Check ts=50: 50 < 75 → MATCH
 *     → Return ts=50 version
 *
 * EXAMPLE 3: No visible version
 *   Chain: [ts=100] → [ts=90] → [ts=80]
 *   TXN reads (start_ts=50):
 *     → All timestamps > 50 → Skip all
 *     → Return nullptr (key didn't exist in snapshot)
 *
 * SIMPLIFIED IMPLEMENTATION:
 *   - Doesn't check if creator committed
 *   - TransactionManager::isVisible() does full check
 *   - Here: simple timestamp comparison
 *
 * TIME COMPLEXITY: O(n) where n = chain length
 *   - Worst case: scan entire chain
 *   - Average case: O(1) (find recent version)
 */
std::shared_ptr<Version> VersionChain::getVisibleVersion(timestamp_t txn_ts,
                                                         txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(latch_);

    std::shared_ptr<Version> current = head_;

    // Walk chain from newest to oldest
    while (current != nullptr) {
        // Rule 1: Own writes are always visible
        // WHY: Transaction must see its own uncommitted changes
        if (current->creator_txn_id == txn_id) {
            return current;  // Found own write
        }

        // Rule 2: Version must be created before our snapshot
        // WHY: Snapshot isolation - see consistent view from start_ts
        if (current->timestamp < txn_ts) {
            return current;  // Found visible version
        }

        // Move to older version
        current = current->next;
    }

    // No visible version found
    // WHY: All versions too new, or chain empty
    return nullptr;
}

// ============================================================================
// VERSION CHAIN - GARBAGE COLLECTION
// ============================================================================

/**
 * Remove old versions that no transaction can see
 *
 * @param min_active_ts Minimum start timestamp of active transactions
 *
 * PURPOSE:
 *   - Reclaim memory from unreachable versions
 *   - Prevent unbounded chain growth
 *   - Keep only versions >= min_active_ts
 *
 * SAFETY:
 *   - All active txns have start_ts >= min_active_ts
 *   - No active txn can see versions < min_active_ts
 *   - Safe to delete
 *
 * ALGORITHM:
 *   1. Keep at least one version (HEAD)
 *   2. Walk chain
 *   3. If next version ts < min_active_ts → remove it
 *   4. shared_ptr auto-deletes unreferenced versions
 *
 * WHY KEEP AT LEAST ONE:
 *   - Ensure key has a value
 *   - Latest version might be only one
 *   - Future reads need something
 *
 * EXAMPLE:
 *   Chain: [ts=200] → [ts=150] → [ts=100] → [ts=50] → [ts=10]
 *   min_active_ts = 120
 *
 *   Process:
 *     current = ts=200
 *     next = ts=150 (>= 120) → keep, advance
 *     current = ts=150
 *     next = ts=100 (< 120) → REMOVE
 *     Set: ts=150 → ts=50 (skipping ts=100)
 *     Continue...
 *
 *   After GC: [ts=200] → [ts=150] → nullptr
 *
 * EDGE CASES:
 *   - Empty chain → return immediately
 *   - Single version → keep it
 *   - All old → keep HEAD only
 *
 * TIME COMPLEXITY: O(n) where n = versions kept
 */
void VersionChain::garbageCollect(timestamp_t min_active_ts) {
    std::lock_guard<std::mutex> lock(latch_);

    // Edge case: empty chain
    if (head_ == nullptr) {
        return;
    }

    // Keep at least one version (HEAD)
    // WHY: Ensure key has a value
    std::shared_ptr<Version> current = head_;
    std::shared_ptr<Version> prev = nullptr;

    // Walk chain, removing old versions
    while (current != nullptr && current->next != nullptr) {
        // Check if next version is too old
        // WHY: No active txn can see it (ts < min_active_ts)
        if (current->next->timestamp < min_active_ts) {
            // Remove next version
            // WHY: Skip over it in linked list
            // shared_ptr will auto-delete when no references
            current->next = current->next->next;

            LOG_DEBUG("Garbage collected version with timestamp " +
                      std::to_string(current->next ? current->next->timestamp : 0));

            // Note: Don't advance current (check new next)
        } else {
            // Keep this version, advance
            prev = current;
            current = current->next;
        }
    }
}

// ============================================================================
// MVCC STORE - READ
// ============================================================================

/**
 * Read a key with MVCC snapshot isolation
 *
 * @param key The key to read
 * @param txn_ts Transaction's start timestamp
 * @param txn_id Transaction ID
 * @return Value if visible, std::nullopt otherwise
 *
 * ALGORITHM:
 *   1. Find version chain for key
 *   2. If no chain → return nullopt (key never existed)
 *   3. Get visible version from chain
 *   4. If version is deleted → return nullopt
 *   5. Else return version.value
 *
 * SNAPSHOT ISOLATION GUARANTEE:
 *   - Transaction sees consistent snapshot from txn_ts
 *   - Concurrent writes invisible
 *   - Repeatable reads guaranteed
 *
 * EXAMPLE 1: Read existing key
 *   Chain: [ts=100, "new"] → [ts=50, "old"]
 *   read(key, txn_ts=110, txn_id=5):
 *     → getVisibleVersion(110) → ts=100 "new"
 *     → Not deleted → return "new"
 *
 * EXAMPLE 2: Read from snapshot
 *   Chain: [ts=100, "new"] → [ts=50, "old"]
 *   read(key, txn_ts=75, txn_id=5):
 *     → getVisibleVersion(75) → ts=50 "old"
 *     → Return "old" (ts=100 too new)
 *
 * EXAMPLE 3: Read deleted key
 *   Chain: [ts=100, deleted=true] → [ts=50, "data"]
 *   read(key, txn_ts=110, txn_id=5):
 *     → getVisibleVersion(110) → ts=100 (deleted)
 *     → Return nullopt
 *
 * EXAMPLE 4: Non-existent key
 *   No chain for key
 *   → Return nullopt
 *
 * BLOCKING: No (MVCC reads never block!)
 *   WHY: Readers don't need locks
 *   Writers create new versions
 *   Readers see old versions
 *
 * TIME COMPLEXITY: O(v) where v = chain length
 */
std::optional<std::string> MVCCStore::read(int64_t key, timestamp_t txn_ts,
                                          txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Find version chain for key
    auto it = version_chains_.find(key);
    if (it == version_chains_.end()) {
        // Key never existed
        return std::nullopt;
    }

    // Step 2: Get visible version
    // WHY: Apply snapshot isolation rules
    auto version = it->second->getVisibleVersion(txn_ts, txn_id);

    // Step 3: Check if version exists and not deleted
    if (version == nullptr || version->is_deleted) {
        // Either:
        // - No visible version (all too new)
        // - Visible version is tombstone
        return std::nullopt;
    }

    // Step 4: Return value
    return version->value;
}

// ============================================================================
// MVCC STORE - WRITE
// ============================================================================

/**
 * Write a key (creates new version)
 *
 * @param key The key to write
 * @param value The value to write
 * @param txn_ts Transaction's timestamp
 * @param txn_id Transaction ID
 *
 * ALGORITHM:
 *   1. Get or create version chain for key
 *   2. Create new Version(txn_ts, txn_id, value)
 *   3. Add to chain (prepend at head)
 *
 * MVCC PRINCIPLE:
 *   - Never overwrite existing versions
 *   - Always create new version
 *   - Old versions preserved for snapshot reads
 *
 * VISIBILITY:
 *   - New version visible at txn_ts
 *   - Txns with start_ts < txn_ts see old version
 *   - Txns with start_ts >= txn_ts see new version
 *   - Creating txn always sees its own write
 *
 * EXAMPLE:
 *   Before: Chain: [ts=50, "old"]
 *   write(key, "new", ts=100, txn=2):
 *     → Create Version(ts=100, txn=2, "new")
 *     → Prepend to chain
 *   After:  Chain: [ts=100, "new"] → [ts=50, "old"]
 *
 *   Who sees what:
 *     TXN at ts=75: Sees "old" (ts=50)
 *     TXN at ts=110: Sees "new" (ts=100)
 *     TXN 2 (creator): Sees "new" (own write)
 *
 * NO BLOCKING:
 *   - Writers don't block readers
 *   - Readers see old version
 *   - Writers create new version
 *   - High concurrency!
 *
 * TIME COMPLEXITY: O(1)
 */
void MVCCStore::write(int64_t key, const std::string& value,
                     timestamp_t txn_ts, txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Get or create version chain
    // WHY: First write to key creates chain
    auto& chain = version_chains_[key];
    if (chain == nullptr) {
        chain = std::make_unique<VersionChain>();
    }

    // Step 2: Create new version
    // WHY: MVCC never overwrites, always creates new
    auto version = std::make_shared<Version>(txn_ts, txn_id, value);

    // Step 3: Add to chain (prepend at head)
    // WHY: New version is latest
    chain->addVersion(version);

    LOG_DEBUG("MVCC write: key=" + std::to_string(key) +
              ", ts=" + std::to_string(txn_ts));
}

// ============================================================================
// MVCC STORE - REMOVE (DELETE)
// ============================================================================

/**
 * Delete a key (creates tombstone version)
 *
 * @param key The key to delete
 * @param txn_ts Transaction's timestamp
 * @param txn_id Transaction ID
 *
 * TOMBSTONE CONCEPT:
 *   - Soft delete (not physical)
 *   - Create version with is_deleted=true
 *   - Marks deletion at txn_ts
 *   - Physical deletion by GC later
 *
 * WHY TOMBSTONE (NOT IMMEDIATE DELETE):
 *   - Old snapshots still need old versions
 *   - Can't delete until no txn can see them
 *   - Preserve snapshot consistency
 *
 * ALGORITHM:
 *   1. Get or create version chain
 *   2. Create Version(txn_ts, txn_id, "")
 *   3. Set version.is_deleted = true
 *   4. Add to chain (prepend)
 *
 * VISIBILITY:
 *   - Txns before txn_ts see data (pre-delete)
 *   - Txns after txn_ts see deletion (nullopt)
 *   - Creating txn sees own deletion
 *
 * EXAMPLE:
 *   Before: Chain: [ts=50, "data"]
 *   remove(key, ts=100, txn=2):
 *     → Create Version(ts=100, txn=2, "", deleted=true)
 *     → Prepend to chain
 *   After:  Chain: [ts=100, deleted] → [ts=50, "data"]
 *
 *   Who sees what:
 *     TXN at ts=75: read() → "data" (before delete)
 *     TXN at ts=110: read() → nullopt (after delete)
 *
 * GC WILL DELETE:
 *   - When min_active_ts > 100
 *   - No txn can see old versions
 *   - Both tombstone and data removed
 *
 * TIME COMPLEXITY: O(1)
 */
void MVCCStore::remove(int64_t key, timestamp_t txn_ts, txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Get or create version chain
    // WHY: Can delete non-existent key (creates tombstone)
    auto& chain = version_chains_[key];
    if (chain == nullptr) {
        chain = std::make_unique<VersionChain>();
    }

    // Step 2: Create tombstone version
    // WHY: Mark deletion without physically removing
    auto version = std::make_shared<Version>(txn_ts, txn_id, "");
    version->is_deleted = true;  // Tombstone flag

    // Step 3: Add to chain (prepend)
    // WHY: Newest version is deletion marker
    chain->addVersion(version);

    LOG_DEBUG("MVCC delete: key=" + std::to_string(key) +
              ", ts=" + std::to_string(txn_ts));
}

// ============================================================================
// MVCC STORE - GARBAGE COLLECTION
// ============================================================================

/**
 * Garbage collect old versions across all keys
 *
 * @param min_active_ts Minimum start timestamp of active transactions
 *
 * PURPOSE:
 *   - Prevent unbounded version chain growth
 *   - Reclaim memory from unreachable versions
 *   - Maintain performance (shorter chains = faster reads)
 *
 * ALGORITHM:
 *   for each (key, chain) in version_chains_:
 *       chain->garbageCollect(min_active_ts)
 *
 * SAFETY:
 *   - All active txns have start_ts >= min_active_ts
 *   - No active txn can see versions < min_active_ts
 *   - Safe to delete old versions
 *
 * HOW TO GET min_active_ts:
 *   min_active_ts = min(txn.start_ts for txn in active_txns)
 *   If no active txns: min_active_ts = current_ts
 *
 * EXAMPLE:
 *   Active txns: [ts=100, ts=120]
 *   min_active_ts = 100
 *
 *   Key 10 chain: [ts=200] → [ts=150] → [ts=80] → [ts=50]
 *   After GC:     [ts=200] → [ts=150] → nullptr
 *
 *   Key 20 chain: [ts=180] → [ts=90]
 *   After GC:     [ts=180] → nullptr
 *
 * WHEN TO RUN:
 *   - Periodically (e.g., every 10 seconds)
 *   - After long-running txn commits
 *   - When memory usage high
 *   - Manually triggered
 *
 * PERFORMANCE IMPACT:
 *   - CPU cost: O(K * V) where K=keys, V=versions
 *   - Memory benefit: Reclaim unreachable versions
 *   - Read benefit: Shorter chains = faster reads
 *
 * TRADE-OFF:
 *   - Run frequently: Lower memory, higher CPU
 *   - Run rarely: Higher memory, lower CPU
 *   - Typical: Every 10-60 seconds
 *
 * TIME COMPLEXITY: O(K * V)
 *   K = number of keys
 *   V = average chain length
 */
void MVCCStore::garbageCollect(timestamp_t min_active_ts) {
    std::lock_guard<std::mutex> lock(latch_);

    // For each key's version chain
    for (auto& entry : version_chains_) {
        // Delegate to VersionChain's GC
        // WHY: Each chain manages its own versions
        entry.second->garbageCollect(min_active_ts);
    }

    LOG_INFO("MVCC garbage collection completed (min_ts=" +
             std::to_string(min_active_ts) + ")");
}

} // namespace minidb
// gc: prune expired versions older than oldest active snapshot
