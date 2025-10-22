/**
 * ============================================================================
 * FILE: rebalancer.h
 * ============================================================================
 * PURPOSE:
 *   Handles data migration between shards when the cluster topology changes.
 *   When a new shard is added or an existing shard is removed, data must move
 *   to maintain the consistent hashing invariant: each key lives on the shard
 *   that the hash ring maps it to.
 *
 * WHAT YOU'LL LEARN:
 *   - Why rebalancing is needed after shard topology changes
 *   - How consistent hashing minimizes data movement
 *   - Safe data migration strategies (copy-then-delete)
 *   - Progress tracking for long-running background operations
 *
 * KEY CONCEPTS:
 *
 * 1. WHY REBALANCE?
 *    When a shard is added to the hash ring, some keys that were on existing
 *    shards now "belong" to the new shard. Without migration, those keys
 *    would be unreachable via the router (it would look on the new shard
 *    and find nothing).
 *
 *    BEFORE adding shard_2:
 *      shard_0: keys {10, 30, 50}   (ring maps these to shard_0)
 *      shard_1: keys {20, 40, 60}   (ring maps these to shard_1)
 *
 *    AFTER adding shard_2 (without rebalancing):
 *      shard_0: keys {10, 30, 50}   (but ring now says 30 -> shard_2!)
 *      shard_1: keys {20, 40, 60}   (but ring now says 40 -> shard_2!)
 *      shard_2: (empty)
 *
 *    AFTER rebalancing:
 *      shard_0: keys {10, 50}
 *      shard_1: keys {20, 60}
 *      shard_2: keys {30, 40}       (migrated from shard_0 and shard_1)
 *
 * 2. CONSISTENT HASHING ADVANTAGE:
 *    With N shards and a new shard added, only ~1/N of all keys need to
 *    move. Compare this to naive hash partitioning (hash % N) where adding
 *    a shard changes N and nearly ALL keys must move.
 *
 * 3. SAFE MIGRATION STRATEGY (copy-then-delete):
 *    1. Copy key from source shard to destination shard
 *    2. Verify the copy succeeded
 *    3. Delete the key from the source shard
 *    This ensures no data is lost even if migration is interrupted.
 *
 * 4. PROGRESS TRACKING:
 *    Rebalancing can take significant time for large datasets. The
 *    RebalanceProgress struct provides visibility into the operation.
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - MongoDB: balancer moves chunks between shards, one at a time
 *   - Cassandra: streams data to new nodes during topology changes
 *   - CockroachDB: range splits/merges with Raft-based migration
 *   - Kafka: partition reassignment with throttled replica transfer
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "sharding/shard_manager.h"
#include <string>
#include <vector>
#include <atomic>
#include <functional>
#include <mutex>

namespace minidb {

// ============================================================================
// REBALANCE PROGRESS TRACKING
// ============================================================================

/**
 * Tracks the progress of an ongoing rebalance operation.
 *
 * PURPOSE:
 *   Long-running data migrations need progress visibility so operators
 *   can monitor the operation and estimate completion time.
 *
 * THREAD SAFETY:
 *   Uses std::atomic for counters that are updated by the migration
 *   thread and read by the monitoring thread.
 *
 * EXAMPLE:
 *   RebalanceProgress {
 *       total_keys: 10000,
 *       keys_migrated: 7500,
 *       keys_failed: 2,
 *       is_complete: false,
 *       source_shard: "shard_0",
 *       target_shard: "shard_2"
 *   }
 */
struct RebalanceProgress {
    std::atomic<uint64_t> total_keys{0};       // Total keys that need migration
    std::atomic<uint64_t> keys_migrated{0};    // Keys successfully moved so far
    std::atomic<uint64_t> keys_failed{0};      // Keys that failed to migrate
    std::atomic<bool> is_complete{false};       // True when migration finished
    std::string source_shard;                   // Where data is coming from
    std::string target_shard;                   // Where data is going to

    /**
     * Get the percentage of completion (0.0 to 100.0).
     */
    double getProgressPercent() const {
        uint64_t total = total_keys.load();
        if (total == 0) return 100.0;
        return (static_cast<double>(keys_migrated.load()) / total) * 100.0;
    }
};

// ============================================================================
// REBALANCER CLASS
// ============================================================================

/**
 * Rebalancer migrates data between shards to maintain the consistent hashing
 * invariant after topology changes.
 *
 * ARCHITECTURE:
 *
 *   ShardManager (topology)
 *        |
 *        v
 *   Rebalancer
 *     |-- For each key on source shard:
 *     |     1. Check if key now belongs to a different shard
 *     |     2. Copy key to target shard
 *     |     3. Delete key from source shard
 *     +-- Track progress in RebalanceProgress
 *
 * USAGE:
 *   1. Add/remove shard via ShardManager
 *   2. Call rebalancer.rebalance() to migrate affected keys
 *   3. Monitor progress via getProgress()
 *
 * EXAMPLE:
 *   ShardManager mgr;
 *   mgr.addShard("shard_0", bpm0);
 *   mgr.addShard("shard_1", bpm1);
 *   // ... insert data ...
 *
 *   mgr.addShard("shard_2", bpm2);   // New shard added
 *
 *   Rebalancer rebalancer(mgr);
 *   rebalancer.rebalance();           // Migrate affected keys
 *
 *   auto progress = rebalancer.getProgress();
 *   std::cout << progress.getProgressPercent() << "% done\n";
 *
 * THREAD SAFETY:
 *   - Progress tracking uses atomic counters
 *   - ShardManager operations are internally synchronized
 *   - Only one rebalance should run at a time (enforced via is_running_ flag)
 */
class Rebalancer {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct a Rebalancer for the given ShardManager.
     *
     * @param shard_manager Reference to the ShardManager whose shards will
     *        be rebalanced. Must outlive this Rebalancer.
     */
    explicit Rebalancer(ShardManager& shard_manager);

    ~Rebalancer() = default;

    // ========================================================================
    // REBALANCING OPERATIONS
    // ========================================================================

    /**
     * Perform a full rebalance across all shards.
     *
     * ALGORITHM:
     *   For each shard S in the cluster:
     *     1. Scan all keys in shard S
     *     2. For each key K:
     *        a. Compute the "correct" shard for K using the current hash ring
     *        b. If correct shard != S, migrate K from S to correct shard
     *     3. Track progress in progress_
     *
     * MIGRATION STRATEGY (copy-then-delete):
     *   For each key to migrate:
     *     1. INSERT key into target shard
     *     2. If insert succeeds, DELETE from source shard
     *     3. If insert fails (duplicate), just DELETE from source
     *     4. If anything fails, increment keys_failed counter
     *
     * @return true if rebalance completed (possibly with some failures),
     *         false if another rebalance is already running
     *
     * TIME COMPLEXITY:
     *   O(N * log M) where N = total keys across all shards,
     *   M = records per shard (for B+ Tree insert/delete operations)
     *
     * DATA SAFETY:
     *   - Uses copy-then-delete: data exists on both shards briefly
     *   - If interrupted, data is on at least one shard (no loss)
     *   - Re-running rebalance is idempotent (migrates any stragglers)
     */
    bool rebalance();

    /**
     * Migrate data from a specific source shard to a specific target shard.
     *
     * Useful when you know exactly which shard pair needs migration, e.g.,
     * after removing a shard and wanting to move its data to a specific
     * replacement.
     *
     * ALGORITHM:
     *   1. Scan all keys in source shard
     *   2. For each key, check if it should now live on target shard
     *   3. If yes, copy to target and delete from source
     *
     * @param source_shard_id Shard to migrate data FROM
     * @param target_shard_id Shard to migrate data TO
     * @return Number of keys migrated
     */
    uint64_t migrateData(const std::string& source_shard_id,
                         const std::string& target_shard_id);

    // ========================================================================
    // PROGRESS MONITORING
    // ========================================================================

    /**
     * Get a snapshot of the current rebalance progress.
     *
     * @return Copy of the progress struct with current counters.
     *         Counters are atomic, so this is always a consistent read.
     */
    RebalanceProgress getProgress() const;

    /**
     * Check if a rebalance is currently in progress.
     *
     * @return true if rebalance() is currently executing
     */
    bool isRunning() const;

    // ========================================================================
    // CALLBACKS
    // ========================================================================

    /**
     * Set a callback that fires after each key is migrated.
     *
     * Useful for logging, progress bars, or testing.
     *
     * @param callback Function called with (key, source_shard, target_shard)
     *        after each successful migration
     */
    using MigrationCallback = std::function<void(int64_t key,
                                                  const std::string& from,
                                                  const std::string& to)>;
    void setMigrationCallback(MigrationCallback callback);

private:
    // ========================================================================
    // INTERNAL HELPERS
    // ========================================================================

    /**
     * Migrate a single key from source to target shard.
     *
     * COPY-THEN-DELETE STRATEGY:
     *   1. Read value from source
     *   2. Insert into target
     *   3. If successful, delete from source
     *   4. If insert fails (duplicate key), key already on target -> delete from source
     *
     * @param key Key to migrate
     * @param value Value associated with the key
     * @param source Source shard Table
     * @param target Target shard Table
     * @param source_id Source shard ID (for metadata updates)
     * @param target_id Target shard ID (for metadata updates)
     * @return true if migration succeeded, false otherwise
     */
    bool migrateKey(int64_t key, const std::string& value,
                    Table* source, Table* target,
                    const std::string& source_id,
                    const std::string& target_id);

    // ========================================================================
    // INTERNAL STATE
    // ========================================================================

    /** Reference to the ShardManager for routing and shard access. */
    ShardManager& shard_manager_;

    /** Current rebalance progress (atomic counters for thread safety). */
    RebalanceProgress progress_;

    /** Flag to prevent concurrent rebalance operations. */
    std::atomic<bool> is_running_{false};

    /** Optional callback fired after each key migration. */
    MigrationCallback migration_callback_;

    /** Mutex for protecting the callback. */
    std::mutex callback_mutex_;
};

} // namespace minidb
