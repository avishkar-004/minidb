/*
 * ============================================================================
 * FILE: mvcc.h
 * ============================================================================
 * PURPOSE:
 *   MVCC (Multi-Version Concurrency Control) - Enables high concurrency by
 *   keeping multiple versions of each data item. Readers see consistent
 *   snapshots without blocking writers.
 *
 * WHAT YOU'LL LEARN:
 *   - Multi-version storage architecture
 *   - Version chains and visibility rules
 *   - Snapshot isolation
 *   - Tombstones for deletions
 *   - Garbage collection of old versions
 *   - Read without locking
 *
 * KEY CONCEPTS:
 *
 * 1. THE MVCC IDEA:
 *
 *    TRADITIONAL LOCKING:
 *      - Readers acquire shared locks
 *      - Writers acquire exclusive locks
 *      - Readers block writers, writers block readers
 *      - Low concurrency
 *
 *    MVCC APPROACH:
 *      - Keep multiple versions of each row
 *      - Readers see snapshot from their start time
 *      - Writers create new versions
 *      - Readers don't block writers!
 *      - Writers don't block readers!
 *      - Much higher concurrency
 *
 *    EXAMPLE:
 *      Time 0: Row X = "A" (version 1, ts=0)
 *      Time 1: TXN 1 starts (sees ts=1)
 *      Time 2: TXN 2 updates X = "B" (creates version 2, ts=2)
 *      Time 3: TXN 1 reads X
 *              → Sees version 1 ("A") - snapshot isolation!
 *              → TXN 2's update invisible to TXN 1
 *      Time 4: TXN 3 starts (sees ts=4)
 *      Time 5: TXN 3 reads X
 *              → Sees version 2 ("B") - newer snapshot
 *
 * 2. VERSION STRUCTURE:
 *
 *    Each version contains:
 *      - timestamp: When version created
 *      - creator_txn_id: Which transaction created it
 *      - value: The actual data
 *      - is_deleted: Tombstone flag
 *      - next: Pointer to older version
 *
 *    EXAMPLE VERSION CHAIN:
 *      Key 42:
 *        HEAD → [ts=100, txn=3, value="new", deleted=false]
 *               → [ts=50, txn=2, value="old", deleted=false]
 *               → [ts=10, txn=1, value="orig", deleted=false]
 *               → nullptr
 *
 *      Timeline:
 *        Time 10: TXN 1 inserts "orig"
 *        Time 50: TXN 2 updates to "old"
 *        Time 100: TXN 3 updates to "new"
 *
 *      Who sees what:
 *        TXN at ts=25: Sees "orig" (version ts=10)
 *        TXN at ts=75: Sees "old" (version ts=50)
 *        TXN at ts=150: Sees "new" (version ts=100)
 *
 * 3. VISIBILITY RULES:
 *
 *    A version is visible to transaction T if:
 *      1. version.timestamp <= T.start_timestamp
 *         (Created before T started)
 *      2. version.creator_txn committed
 *         (Creator committed successfully)
 *      3. !version.is_deleted OR deleted after T started
 *         (Not deleted, or deleted after T's snapshot)
 *      4. OR version.creator_txn_id == T.txn_id
 *         (T always sees its own writes)
 *
 *    ALGORITHM:
 *      Walk version chain from newest to oldest
 *      Return first visible version
 *      If none visible, key doesn't exist (for this txn)
 *
 *    EXAMPLE:
 *      Versions: [ts=100, txn=2], [ts=50, txn=1]
 *      TXN 3 starts at ts=75
 *      → Check ts=100: 100 > 75, skip (too new)
 *      → Check ts=50: 50 <= 75, TXN 1 committed ✓
 *      → Return version ts=50
 *
 * 4. TOMBSTONES (DELETION):
 *
 *    PROBLEM: Can't delete old versions immediately
 *      - Old transactions might still need them
 *      - Violates snapshot isolation
 *
 *    SOLUTION: Tombstone (soft delete)
 *      - Create new version with is_deleted=true
 *      - Marks row as deleted at this timestamp
 *      - Old transactions see pre-delete versions
 *      - New transactions see deletion
 *
 *    EXAMPLE:
 *      Time 0: Insert X="A" (version ts=0, deleted=false)
 *      Time 10: TXN 1 starts
 *      Time 20: Delete X (version ts=20, deleted=true)
 *      Time 30: TXN 2 starts
 *
 *      TXN 1 reads X: Sees version ts=0 ("A") - before delete
 *      TXN 2 reads X: Sees version ts=20 (deleted) - returns null
 *
 *    PHYSICAL DELETION:
 *      - Happens later via garbage collection
 *      - When no active txn can see old versions
 *
 * 5. VERSION CHAIN:
 *
 *    STRUCTURE: Linked list, newest to oldest
 *      HEAD → v3 → v2 → v1 → nullptr
 *
 *    WHY NEWEST FIRST:
 *      - Most txns read recent data
 *      - Fast common case (find first version)
 *      - Old versions rarely accessed
 *
 *    INSERTION:
 *      - Always add at HEAD
 *      - New version points to old HEAD
 *      - Update HEAD to new version
 *
 *    TRAVERSAL:
 *      - Start at HEAD
 *      - Follow next pointers
 *      - Stop at first visible version
 *
 *    EXAMPLE USAGE:
 *      Read key 42 at ts=75:
 *        HEAD → [ts=100] (too new, skip)
 *             → [ts=50] (visible! return)
 *             → [ts=10] (not reached)
 *
 * 6. GARBAGE COLLECTION:
 *
 *    PROBLEM: Version chains grow unbounded
 *      - Every update creates new version
 *      - Old versions accumulate
 *      - Memory exhaustion
 *
 *    SOLUTION: Periodically remove old versions
 *      - Find minimum active transaction timestamp
 *      - Delete versions older than min_active_ts
 *      - No active txn can see them
 *
 *    ALGORITHM:
 *      min_ts = minimum start timestamp of all active txns
 *      for each version chain:
 *          walk chain
 *          keep versions with timestamp >= min_ts
 *          delete versions with timestamp < min_ts
 *
 *    EXAMPLE:
 *      Active txns: TXN 1 (start_ts=50), TXN 2 (start_ts=60)
 *      min_active_ts = 50
 *
 *      Chain: [ts=100] → [ts=80] → [ts=40] → [ts=20]
 *
 *      After GC: [ts=100] → [ts=80] → nullptr
 *                (Deleted ts=40, ts=20 - no txn can see)
 *
 *    WHEN TO RUN:
 *      - Periodically (e.g., every 10 seconds)
 *      - When memory usage high
 *      - After long-running txn commits
 *
 * 7. SNAPSHOT ISOLATION:
 *
 *    DEFINITION: Each transaction sees consistent snapshot
 *      - Snapshot = database state at txn start time
 *      - All reads see same version
 *      - Other txns' changes invisible
 *
 *    PROPERTIES:
 *      - Repeatable reads (same read returns same value)
 *      - No dirty reads (uncommitted data invisible)
 *      - No fuzzy reads (concurrent updates invisible)
 *
 *    ANOMALIES PREVENTED:
 *      ✓ Dirty Read: Can't see uncommitted data
 *      ✓ Non-Repeatable Read: Snapshot doesn't change
 *      ✗ Write Skew: Two txns read, then write (not prevented)
 *
 *    EXAMPLE WRITE SKEW:
 *      Invariant: X + Y >= 0
 *      Initially: X=50, Y=50
 *
 *      TXN 1: Read X=50, Y=50, Write X=-40 (relies on Y=50)
 *      TXN 2: Read X=50, Y=50, Write Y=-40 (relies on X=50)
 *      Both commit
 *      Result: X=-40, Y=-40 (violates invariant!)
 *
 *      Snapshot isolation doesn't prevent this
 *      (Need SERIALIZABLE for full protection)
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY LINKED LIST FOR VERSION CHAIN:
 *    - Simple insertion (add at head)
 *    - Natural chronological order
 *    - Easy garbage collection (truncate tail)
 *
 * 2. WHY NEWEST FIRST:
 *    - Most reads want recent data
 *    - Optimize common case
 *    - Old versions rarely accessed
 *
 * 3. WHY TOMBSTONES:
 *    - Can't physically delete (old txns need versions)
 *    - Soft delete preserves snapshot consistency
 *    - Actual deletion deferred to GC
 *
 * 4. WHY GARBAGE COLLECT:
 *    - Prevent unbounded memory growth
 *    - Only keep versions that txns can see
 *    - Trade CPU (GC work) for memory
 *
 * COMPARISON WITH PRODUCTION DATABASES:
 *   - PostgreSQL: MVCC in heap (VACUUM for GC)
 *   - MySQL InnoDB: MVCC in undo log + rollback segments
 *   - Oracle: MVCC in undo tablespace
 *   - SQL Server: MVCC in tempdb (optional, off by default)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <vector>
#include <memory>
#include <mutex>

namespace minidb {

// ============================================================================
// VERSION STRUCTURE
// ============================================================================

/**
 * Version - A single version of a record in MVCC
 *
 * REPRESENTS: One snapshot of a row at a specific time
 *
 * FIELDS:
 *   - timestamp: When this version was created (txn commit time)
 *   - creator_txn_id: Which transaction created this version
 *   - value: The actual data stored
 *   - is_deleted: True if this is a tombstone (deletion marker)
 *   - next: Pointer to next older version (linked list)
 *
 * LIFECYCLE:
 *   1. Created when transaction writes/deletes
 *   2. Linked into version chain (at head)
 *   3. Visible to transactions per visibility rules
 *   4. Eventually garbage collected when no txn can see it
 *
 * EXAMPLE:
 *   Initial insert:
 *     Version(ts=10, txn=1, value="hello", deleted=false, next=nullptr)
 *
 *   Update:
 *     Version(ts=20, txn=2, value="world", deleted=false, next=<version ts=10>)
 *
 *   Delete:
 *     Version(ts=30, txn=3, value="", deleted=true, next=<version ts=20>)
 *
 * MEMORY:
 *   - Size = ~40 bytes + value size
 *   - Stored on heap (shared_ptr)
 *   - Deleted by GC when unreachable
 */
struct Version {
    /**
     * Timestamp when this version was created
     *
     * USAGE:
     *   - Determines visibility (version_ts <= txn_start_ts)
     *   - Orders versions (newer first)
     *   - Used for garbage collection
     */
    timestamp_t timestamp;

    /**
     * Transaction that created this version
     *
     * USAGE:
     *   - Check if creator committed (visibility)
     *   - Transaction always sees its own writes
     *   - Debugging/auditing
     */
    txn_id_t creator_txn_id;

    /**
     * The actual data value
     *
     * NOTES:
     *   - Can be any serialized data (string, binary, etc.)
     *   - Empty if is_deleted=true (tombstone)
     *   - Compressed in production systems
     */
    std::string value;

    /**
     * Tombstone flag for deletions
     *
     * TRUE = This version represents deletion
     *   - value is empty
     *   - Reads return "key not found"
     *   - Prevents immediate physical deletion
     *
     * FALSE = Normal data version
     *   - value contains actual data
     *   - Reads return this value (if visible)
     */
    bool is_deleted;

    /**
     * Pointer to next older version
     *
     * STRUCTURE:
     *   - Forms linked list: newest → ... → oldest → nullptr
     *   - Traversed during reads (find visible version)
     *   - Truncated during garbage collection
     *
     * EXAMPLE:
     *   HEAD: [ts=100, next=ptr] →
     *         [ts=50, next=ptr] →
     *         [ts=10, next=nullptr]
     */
    std::shared_ptr<Version> next;

    /**
     * Construct a new version
     *
     * @param ts Timestamp when created
     * @param txn_id Transaction that created this
     * @param val The data value
     *
     * INITIALIZATION:
     *   - is_deleted = false (normal data version)
     *   - next = nullptr (no older version yet)
     */
    Version(timestamp_t ts, txn_id_t txn_id, const std::string& val)
        : timestamp(ts),
          creator_txn_id(txn_id),
          value(val),
          is_deleted(false),
          next(nullptr) {}
};

// ============================================================================
// VERSION CHAIN CLASS
// ============================================================================

/**
 * VersionChain - Manages multiple versions of a single key
 *
 * STRUCTURE:
 *   - Linked list of versions (newest to oldest)
 *   - HEAD always points to latest version
 *   - Each version points to next older version
 *
 * INVARIANTS:
 *   - Versions ordered by timestamp (descending)
 *   - HEAD has highest timestamp
 *   - Timestamps monotonically decrease along chain
 *
 * THREAD SAFETY:
 *   - Protected by internal latch_
 *   - Multiple readers can traverse (shared_ptr)
 *   - Writes are serialized
 *
 * EXAMPLE STATE:
 *   head_ → [ts=100, "new"] → [ts=50, "old"] → [ts=10, "orig"] → nullptr
 *
 * OPERATIONS:
 *   - addVersion(): Insert at head (newest)
 *   - getVisibleVersion(): Find version visible to txn
 *   - garbageCollect(): Remove old versions
 */
class VersionChain {
public:
    VersionChain() : head_(nullptr) {}

    /**
     * Add a new version to the chain
     *
     * @param version The new version (must be newest)
     *
     * ALGORITHM:
     *   1. Acquire latch_
     *   2. Set version->next = head_
     *   3. Set head_ = version
     *   4. Release latch_
     *
     * PRECONDITION:
     *   - version.timestamp >= head_.timestamp
     *   - New version must be newer than all existing
     *
     * EXAMPLE:
     *   Before: head_ → [ts=50]
     *   Call: addVersion([ts=100])
     *   After: head_ → [ts=100] → [ts=50]
     *
     * TIME COMPLEXITY: O(1)
     * THREAD SAFETY: Thread-safe (uses latch_)
     */
    void addVersion(std::shared_ptr<Version> version);

    /**
     * Get the visible version for a transaction
     *
     * @param txn_ts Transaction's start timestamp
     * @param txn_id Transaction ID
     * @return The visible version, or nullptr if none
     *
     * ALGORITHM:
     *   current = head_
     *   while (current != nullptr):
     *       if (current.timestamp <= txn_ts):
     *           if (current.creator_txn_id == txn_id):
     *               return current  // Own write
     *           if (current.creator committed):
     *               if (!current.is_deleted):
     *                   return current  // Visible!
     *       current = current.next
     *   return nullptr  // No visible version
     *
     * VISIBILITY RULES:
     *   1. Version created before txn started (ts <= txn_ts)
     *   2. Creator committed, OR it's our own write
     *   3. Not deleted
     *
     * EXAMPLE 1: Find visible version
     *   Chain: [ts=100] → [ts=50] → [ts=10]
     *   TXN at ts=75
     *   → Skip ts=100 (too new)
     *   → Return ts=50 (visible)
     *
     * EXAMPLE 2: See own uncommitted write
     *   Chain: [ts=100, txn=1] → [ts=50, txn=2]
     *   TXN 1 reads (ts=90, txn_id=1)
     *   → Version ts=100 created by txn=1 (self)
     *   → Return ts=100 even if uncommitted
     *
     * EXAMPLE 3: Deleted version
     *   Chain: [ts=100, deleted=true] → [ts=50, deleted=false]
     *   TXN at ts=110
     *   → See ts=100 but is_deleted=true
     *   → Return nullptr (key deleted)
     *
     * TIME COMPLEXITY: O(n) where n = chain length (average case: O(1))
     * THREAD SAFETY: Thread-safe (read-only with shared_ptr)
     */
    std::shared_ptr<Version> getVisibleVersion(timestamp_t txn_ts,
                                               txn_id_t txn_id);

    /**
     * Garbage collect old versions
     *
     * @param min_active_ts Minimum timestamp of active transactions
     *
     * PURPOSE:
     *   - Remove versions that no transaction can see
     *   - Prevent unbounded memory growth
     *   - Keep only versions >= min_active_ts
     *
     * ALGORITHM:
     *   1. Walk chain from head
     *   2. Keep versions with timestamp >= min_active_ts
     *   3. Truncate chain at first version < min_active_ts
     *   4. Deleted versions automatically freed (shared_ptr)
     *
     * SAFETY:
     *   - All active txns have start_ts >= min_active_ts
     *   - Therefore, no active txn can see versions < min_active_ts
     *   - Safe to delete
     *
     * EXAMPLE:
     *   Active txns: [ts=50, ts=60, ts=70]
     *   min_active_ts = 50
     *
     *   Before: [ts=100] → [ts=80] → [ts=40] → [ts=20]
     *   After:  [ts=100] → [ts=80] → nullptr
     *           (Deleted ts=40, ts=20)
     *
     *   Why safe: No txn has start_ts < 50, so none can see ts=40 or ts=20
     *
     * EDGE CASE:
     *   If min_active_ts=0, delete nothing (all versions potentially visible)
     *   If min_active_ts=infinity, delete all but head (no active txns)
     *
     * TIME COMPLEXITY: O(n) where n = versions to keep
     * THREAD SAFETY: Thread-safe (uses latch_)
     */
    void garbageCollect(timestamp_t min_active_ts);

    /**
     * Get the latest version (HEAD of chain)
     *
     * @return The newest version, or nullptr if chain empty
     *
     * USAGE:
     *   - Check if key exists (head != nullptr)
     *   - Get latest value (may not be visible to txn)
     *   - Monitoring/debugging
     *
     * NOTE: Latest version may not be visible to transaction!
     *       Use getVisibleVersion() for reads.
     */
    std::shared_ptr<Version> getLatestVersion() { return head_; }

private:
    /**
     * Head of version chain (newest version)
     *
     * INVARIANT: head_.timestamp >= all other versions
     *
     * nullptr = key never existed or deleted + GC'd
     */
    std::shared_ptr<Version> head_;

    /**
     * Mutex protecting version chain modifications
     *
     * CRITICAL SECTIONS:
     *   - addVersion() (insert at head)
     *   - garbageCollect() (truncate chain)
     *
     * NOT NEEDED FOR:
     *   - getVisibleVersion() (read-only, shared_ptr)
     *   - getLatestVersion() (atomic read)
     */
    std::mutex latch_;
};

// ============================================================================
// MVCC STORE CLASS
// ============================================================================

/**
 * MVCCStore - Manages version chains for all keys
 *
 * RESPONSIBILITIES:
 *   - Maintain version chains per key
 *   - Implement read/write/delete operations
 *   - Coordinate garbage collection
 *   - Provide MVCC semantics
 *
 * STORAGE:
 *   - Map: key → VersionChain
 *   - Each key has independent version chain
 *   - Chains created on first write
 *
 * OPERATIONS:
 *   - read(): Get visible version for txn
 *   - write(): Add new version to chain
 *   - remove(): Add tombstone version
 *   - garbageCollect(): Clean up all chains
 *
 * EXAMPLE CONTENTS:
 *   version_chains_[10] → chain for key 10
 *   version_chains_[20] → chain for key 20
 *   version_chains_[30] → nullptr (key 30 never written)
 *
 * THREAD SAFETY:
 *   - Global latch_ protects version_chains_ map
 *   - Each VersionChain has own latch for chain ops
 */
class MVCCStore {
public:
    MVCCStore() = default;

    /**
     * Read a key with MVCC visibility
     *
     * @param key The key to read
     * @param txn_ts Transaction's start timestamp
     * @param txn_id Transaction ID
     * @return The visible value, or std::nullopt if not visible/deleted
     *
     * ALGORITHM:
     *   1. Find version chain for key
     *   2. If no chain exists, return nullopt (key never existed)
     *   3. Call chain->getVisibleVersion(txn_ts, txn_id)
     *   4. If version found and not deleted, return value
     *   5. Else return nullopt
     *
     * SNAPSHOT ISOLATION:
     *   - Transaction sees database state at txn_ts
     *   - Concurrent updates invisible
     *   - Repeatable reads guaranteed
     *
     * EXAMPLES:
     *
     *   Example 1: Read existing key
     *     Chain: [ts=50, "hello"] → [ts=10, "world"]
     *     read(key, txn_ts=60, txn_id=5)
     *     → Returns "hello" (most recent visible)
     *
     *   Example 2: Read from snapshot
     *     Chain: [ts=100, "new"] → [ts=50, "old"]
     *     read(key, txn_ts=75, txn_id=5)
     *     → Returns "old" (newer version invisible)
     *
     *   Example 3: Read deleted key
     *     Chain: [ts=100, deleted=true] → [ts=50, "data"]
     *     read(key, txn_ts=110, txn_id=5)
     *     → Returns nullopt (key deleted)
     *
     *   Example 4: Read non-existent key
     *     No chain exists for key
     *     → Returns nullopt
     *
     * BLOCKING: No (MVCC reads never block)
     * TIME COMPLEXITY: O(v) where v = versions in chain (avg O(1))
     */
    std::optional<std::string> read(int64_t key, timestamp_t txn_ts,
                                   txn_id_t txn_id);

    /**
     * Write a new version of a key
     *
     * @param key The key to write
     * @param value The value to write
     * @param txn_ts Transaction's timestamp
     * @param txn_id Transaction ID
     *
     * ALGORITHM:
     *   1. Create new Version(txn_ts, txn_id, value)
     *   2. Find or create version chain for key
     *   3. Add version to chain (becomes new HEAD)
     *
     * EFFECT:
     *   - Creates new version visible at txn_ts
     *   - Old versions remain (for older snapshots)
     *   - No data overwritten (multi-version!)
     *
     * EXAMPLES:
     *
     *   Example 1: First write to key
     *     Before: No chain exists
     *     write(key=10, "hello", ts=50, txn=1)
     *     After: Chain: [ts=50, "hello"]
     *
     *   Example 2: Update existing key
     *     Before: Chain: [ts=50, "old"]
     *     write(key=10, "new", ts=100, txn=2)
     *     After: Chain: [ts=100, "new"] → [ts=50, "old"]
     *
     *   Example 3: Concurrent writes
     *     TXN 1: write(key, "A", ts=50, txn=1)
     *     TXN 2: write(key, "B", ts=51, txn=2)
     *     Result: [ts=51, "B"] → [ts=50, "A"]
     *     (Last writer wins at physical level)
     *
     * BLOCKING: Minimal (only while inserting into map)
     * TIME COMPLEXITY: O(1)
     */
    void write(int64_t key, const std::string& value,
              timestamp_t txn_ts, txn_id_t txn_id);

    /**
     * Delete a key (creates tombstone version)
     *
     * @param key The key to delete
     * @param txn_ts Transaction's timestamp
     * @param txn_id Transaction ID
     *
     * ALGORITHM:
     *   1. Create new Version(txn_ts, txn_id, "")
     *   2. Set version.is_deleted = true
     *   3. Add to version chain (tombstone at HEAD)
     *
     * TOMBSTONE:
     *   - Marks key as deleted at txn_ts
     *   - Old snapshots still see pre-delete versions
     *   - New snapshots see deletion (return nullopt)
     *   - Physical deletion deferred to GC
     *
     * EXAMPLES:
     *
     *   Example 1: Delete existing key
     *     Before: Chain: [ts=50, "data"]
     *     remove(key, ts=100, txn=2)
     *     After: Chain: [ts=100, deleted=true] → [ts=50, "data"]
     *
     *     Read at ts=75: Returns "data" (before delete)
     *     Read at ts=110: Returns nullopt (after delete)
     *
     *   Example 2: Delete non-existent key
     *     Before: No chain
     *     remove(key, ts=100, txn=2)
     *     After: Chain: [ts=100, deleted=true]
     *     (Creates tombstone even if key didn't exist)
     *
     *   Example 3: Re-insert after delete
     *     Delete at ts=100
     *     Insert at ts=200
     *     Chain: [ts=200, "new"] → [ts=100, deleted] → [ts=50, "old"]
     *
     * WHY NOT IMMEDIATE DELETION:
     *   - Old transactions might still read old versions
     *   - Violates snapshot isolation
     *   - Tombstone preserves correctness
     *
     * BLOCKING: Minimal
     * TIME COMPLEXITY: O(1)
     */
    void remove(int64_t key, timestamp_t txn_ts, txn_id_t txn_id);

    /**
     * Garbage collect old versions across all keys
     *
     * @param min_active_ts Minimum start timestamp of active transactions
     *
     * ALGORITHM:
     *   for each (key, chain) in version_chains_:
     *       chain->garbageCollect(min_active_ts)
     *
     * EFFECT:
     *   - Removes versions older than min_active_ts
     *   - Frees memory for unreachable versions
     *   - Shortens version chains
     *
     * WHEN TO CALL:
     *   - Periodically (e.g., every 10 seconds)
     *   - After long-running transaction commits
     *   - When memory usage high
     *
     * HOW TO GET min_active_ts:
     *   min_active_ts = min(txn.start_ts for txn in active_txns)
     *   If no active txns: min_active_ts = current_ts
     *
     * EXAMPLE:
     *   Active txns: [ts=100, ts=120]
     *   min_active_ts = 100
     *
     *   Key 10: [ts=200] → [ts=150] → [ts=80] → [ts=50]
     *   After GC: [ts=200] → [ts=150] → nullptr
     *   (Deleted ts=80, ts=50)
     *
     *   Key 20: [ts=180] → [ts=90]
     *   After GC: [ts=180] → nullptr
     *   (Deleted ts=90)
     *
     * TRADE-OFF:
     *   - CPU cost: Walk all version chains
     *   - Memory benefit: Reclaim old versions
     *   - Run frequency: More often = less memory, more CPU
     *
     * TIME COMPLEXITY: O(K * V) where K=keys, V=versions per chain
     */
    void garbageCollect(timestamp_t min_active_ts);

private:
    /**
     * Map from key to version chain
     *
     * STRUCTURE:
     *   key → unique_ptr<VersionChain>
     *
     * LIFECYCLE:
     *   - Created on first write to key
     *   - Exists until GC removes all versions
     *   - nullptr means key never written
     *
     * EXAMPLE:
     *   version_chains_[10] → VersionChain for key 10
     *   version_chains_[20] → VersionChain for key 20
     */
    std::unordered_map<int64_t, std::unique_ptr<VersionChain>> version_chains_;

    /**
     * Mutex protecting version_chains_ map
     *
     * CRITICAL SECTIONS:
     *   - write() - creating new chains
     *   - remove() - creating new chains
     *   - garbageCollect() - iterating over all chains
     *
     * GRANULARITY:
     *   - Coarse-grained (one lock for entire map)
     *   - Simpler implementation
     *   - Production: fine-grained (per-key latches)
     */
    std::mutex latch_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/*
 * KEY TAKEAWAYS:
 *
 * 1. MVCC enables high concurrency
 *    - Keep multiple versions of each row
 *    - Readers see consistent snapshots
 *    - Readers don't block writers
 *    - Writers don't block readers
 *
 * 2. Version chains store history
 *    - Linked list: newest → oldest
 *    - Each version has timestamp
 *    - Walk chain to find visible version
 *
 * 3. Visibility rules define snapshot isolation
 *    - See versions created before txn started
 *    - See only committed versions (or own writes)
 *    - Consistent snapshot guaranteed
 *
 * 4. Tombstones defer deletion
 *    - Can't delete immediately (old snapshots need data)
 *    - Create deleted=true version
 *    - Physical deletion via garbage collection
 *
 * 5. Garbage collection prevents unbounded growth
 *    - Remove versions no active txn can see
 *    - Based on minimum active transaction timestamp
 *    - Trade CPU for memory
 *
 * INTERVIEW QUESTIONS (Try to answer before looking up!):
 *
 * 1. Why does MVCC provide higher concurrency than locking?
 *    Hint: Do readers need to acquire locks?
 *
 * 2. How does a transaction see its own uncommitted writes?
 *    Hint: Check creator_txn_id in visibility rule
 *
 * 3. Why store versions newest-first instead of oldest-first?
 *    Hint: Which versions are most commonly accessed?
 *
 * 4. What happens if we never run garbage collection?
 *    Hint: Memory usage over time
 *
 * 5. Can MVCC prevent write skew anomaly?
 *    Hint: Two txns both read, then write based on reads
 *
 * 6. Why use tombstones instead of deleting versions immediately?
 *    Hint: What if old transaction tries to read deleted key?
 *
 * 7. How to calculate min_active_ts for garbage collection?
 *    Hint: What's the oldest snapshot that exists?
 *
 * 8. What's the memory overhead of MVCC?
 *    Hint: How many versions per row?
 *
 * 9. How does MVCC interact with write-write conflicts?
 *    Hint: Two txns update same key - both create versions?
 *
 * 10. Why does PostgreSQL need VACUUM?
 *     Hint: What does VACUUM do? (It's garbage collection!)
 *
 * FURTHER READING:
 *
 * 1. Research Papers:
 *    - "Concurrency Control in Distributed Database Systems" (Bernstein & Goodman, 1981)
 *      → Survey of MVCC techniques
 *    - "Serializable Snapshot Isolation in PostgreSQL" (Ports & Grittner, 2012)
 *      → How to add serializability to MVCC
 *    - "An Empirical Evaluation of In-Memory MVCC" (Wu et al., 2017)
 *      → Performance comparison of MVCC designs
 *
 * 2. Textbooks:
 *    - Database Systems: The Complete Book (Garcia-Molina et al.)
 *      → Chapter 18.8 (Timestamps and Multiversion)
 *    - Transaction Processing (Gray & Reuter)
 *      → Chapter 7.7 (Multiversion Concurrency Control)
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/access/heap/heapam.c
 *      → MVCC implementation, visibility checks
 *    - PostgreSQL: src/backend/commands/vacuum.c
 *      → Garbage collection (VACUUM)
 *    - MySQL InnoDB: storage/innobase/read/read0read.cc
 *      → Read view implementation for MVCC
 *
 * 4. Blog Posts:
 *    - "How Postgres Makes Transactions Atomic" (brandur.org)
 *      → Illustrated MVCC explanation
 *    - "Understanding MVCC in PostgreSQL" (cybertec-postgresql.com)
 *      → Visibility rules, bloat, VACUUM
 *    - "InnoDB MVCC Internals" (jeremycole.com)
 *      → MySQL's MVCC design
 *
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 *
 * 1. Compressed Version Chains:
 *    - Store deltas instead of full values
 *    - Huge space savings for small updates
 *    - Trade space for CPU (reconstruct full version)
 *
 * 2. Version Visibility Cache:
 *    - Cache which versions are visible to which txns
 *    - Avoid repeated visibility checks
 *    - Clear cache when new txn commits
 *
 * 3. Index-Organized Version Chains:
 *    - Store versions in separate structure (undo log)
 *    - Main table only has latest version
 *    - Faster reads (most common case)
 *
 * 4. Parallel Garbage Collection:
 *    - GC multiple chains concurrently
 *    - Crucial for large databases
 *    - Coordination challenges
 *
 * 5. Adaptive GC Frequency:
 *    - Run more often when memory pressure high
 *    - Run less often when idle
 *    - Monitor version chain lengths
 *
 * 6. Read-Only Transaction Optimization:
 *    - Don't allocate txn_id for read-only
 *    - Skip visibility checks (read latest committed)
 *    - Lower overhead
 *
 * 7. Version Pruning Hints:
 *    - Mark versions as "known committed"
 *    - Skip commit status check
 *    - Amortize commit checks across reads
 */

} // namespace minidb
