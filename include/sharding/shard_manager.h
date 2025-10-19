/**
 * ============================================================================
 * FILE: shard_manager.h
 * ============================================================================
 * PURPOSE:
 *   Manages multiple shard instances in a distributed database system.
 *   Each shard is an independent Table/BPlusTree that stores a subset of the
 *   total data. The ShardManager uses consistent hashing to route keys to the
 *   appropriate shard, enabling horizontal scaling.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases distribute data across multiple storage instances
 *   - Shard lifecycle management (create, activate, deactivate, remove)
 *   - Metadata tracking for shard health and load balancing
 *   - How consistent hashing integrates with shard management
 *
 * KEY CONCEPTS:
 *
 * 1. HORIZONTAL SHARDING:
 *    A single large table is split into smaller "shards", each holding a
 *    range of keys. This distributes load and storage across multiple
 *    machines (or in our case, multiple Table instances).
 *
 *    EXAMPLE:
 *      Table "users" with 1M rows
 *        -> Shard 0: keys hashing to range [0, 0.33)
 *        -> Shard 1: keys hashing to range [0.33, 0.66)
 *        -> Shard 2: keys hashing to range [0.66, 1.0)
 *
 * 2. SHARD METADATA:
 *    Each shard tracks operational state: whether it's active, how many
 *    records it holds, and when it was created/last accessed. This metadata
 *    helps the system make rebalancing decisions.
 *
 * 3. DYNAMIC SHARD MANAGEMENT:
 *    Shards can be added or removed at runtime. When a shard is added,
 *    the consistent hash ring is updated and data may need to migrate.
 *    When a shard is removed, its data must be redistributed.
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - MongoDB: Uses "chunks" distributed across shard servers
 *   - MySQL Vitess: Keyspace with vindex-based routing
 *   - CockroachDB: Range-based sharding with automatic rebalancing
 *   - Our approach: Simplified consistent-hash-based sharding for learning
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "common/logger.h"
#include "sharding/consistent_hash.h"
#include "storage/table.h"
#include "storage/buffer_pool.h"
#include "storage/disk_manager.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <chrono>

namespace minidb {

// ============================================================================
// SHARD STATUS ENUMERATION
// ============================================================================

/**
 * Represents the lifecycle state of a shard.
 *
 * LIFECYCLE:
 *   CREATING -> ACTIVE -> DRAINING -> INACTIVE
 *                 ^                       |
 *                 +--------(re-add)-------+
 *
 * CREATING:  Shard is being set up (allocating storage, building indexes)
 * ACTIVE:    Shard is accepting reads and writes normally
 * DRAINING:  Shard is being removed; data is migrating to other shards
 * INACTIVE:  Shard is shut down and not serving traffic
 */
enum class ShardStatus {
    CREATING,    // Shard is being initialized
    ACTIVE,      // Shard is healthy and serving requests
    DRAINING,    // Shard is being decommissioned, data migrating out
    INACTIVE     // Shard is offline
};

/**
 * Convert ShardStatus to a human-readable string for logging/debugging.
 */
inline std::string shardStatusToString(ShardStatus status) {
    switch (status) {
        case ShardStatus::CREATING:  return "CREATING";
        case ShardStatus::ACTIVE:    return "ACTIVE";
        case ShardStatus::DRAINING:  return "DRAINING";
        case ShardStatus::INACTIVE:  return "INACTIVE";
        default:                     return "UNKNOWN";
    }
}

// ============================================================================
// SHARD METADATA STRUCTURE
// ============================================================================

/**
 * Metadata describing a single shard instance.
 *
 * PURPOSE:
 *   Tracks operational information about each shard so the ShardManager can
 *   make informed decisions about routing, rebalancing, and health monitoring.
 *
 * DESIGN:
 *   - shard_id: Unique identifier used as the key in the consistent hash ring
 *   - status: Current lifecycle state of this shard
 *   - record_count: Approximate number of records (updated on insert/remove)
 *   - created_at / last_accessed: Timestamps for monitoring and diagnostics
 *
 * EXAMPLE:
 *   ShardMetadata {
 *       shard_id: "shard_0",
 *       status: ACTIVE,
 *       record_count: 15000,
 *       created_at: 2025-01-01T00:00:00,
 *       last_accessed: 2025-05-03T10:30:00
 *   }
 */
struct ShardMetadata {
    std::string shard_id;                                         // Unique shard name
    ShardStatus status = ShardStatus::CREATING;                   // Lifecycle state
    uint64_t record_count = 0;                                    // Approximate row count
    std::chrono::steady_clock::time_point created_at;             // When shard was created
    std::chrono::steady_clock::time_point last_accessed;          // Last read/write time

    ShardMetadata() = default;

    explicit ShardMetadata(const std::string& id)
        : shard_id(id),
          status(ShardStatus::CREATING),
          record_count(0),
          created_at(std::chrono::steady_clock::now()),
          last_accessed(std::chrono::steady_clock::now()) {}
};

// ============================================================================
// SHARD MANAGER CLASS
// ============================================================================

/**
 * ShardManager manages multiple shard instances and routes keys to the
 * correct shard using consistent hashing.
 *
 * ARCHITECTURE:
 *
 *   Client Request (key=42)
 *          |
 *          v
 *   ShardManager
 *     |-- ConsistentHash ring -> "shard_1"
 *     |-- shard_1.table -> BPlusTree -> BufferPool -> Disk
 *     |-- shard_2.table -> BPlusTree -> BufferPool -> Disk
 *     +-- shard_3.table -> BPlusTree -> BufferPool -> Disk
 *
 * THREAD SAFETY:
 *   - A shared mutex protects shard metadata and the shard map.
 *   - Individual Table/BPlusTree instances have their own internal locking.
 *   - Concurrent reads to different shards proceed without contention.
 *
 * EXAMPLE USAGE:
 *   ShardManager mgr(150);           // 150 virtual nodes per shard
 *   mgr.addShard("shard_0", bpm0);   // Add first shard
 *   mgr.addShard("shard_1", bpm1);   // Add second shard
 *
 *   auto* table = mgr.getShardForKey(42);   // Route key 42
 *   table->insert(42, "answer");            // Write to correct shard
 */
class ShardManager {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct a ShardManager.
     *
     * @param virtual_nodes_per_shard Number of virtual nodes each physical shard
     *        gets on the consistent hash ring. Higher values give better load
     *        distribution at the cost of slightly more memory.
     *        Default: 150 (good balance for up to ~50 shards).
     */
    explicit ShardManager(uint32_t virtual_nodes_per_shard = 150);

    /**
     * Destructor. Shuts down all shard tables gracefully.
     * Buffer pool managers and disk managers are NOT owned by ShardManager;
     * the caller is responsible for their lifetimes.
     */
    ~ShardManager() = default;

    // ========================================================================
    // SHARD LIFECYCLE OPERATIONS
    // ========================================================================

    /**
     * Add a new shard to the cluster.
     *
     * ALGORITHM:
     *   1. Validate shard_id is not already in use
     *   2. Create a new Table backed by the given BufferPoolManager
     *   3. Register the shard in the consistent hash ring
     *   4. Initialize ShardMetadata with ACTIVE status
     *
     * @param shard_id Unique identifier for the shard (e.g., "shard_0")
     * @param buffer_pool BufferPoolManager that backs this shard's storage
     * @return true if shard was added successfully, false if shard_id exists
     *
     * THREAD SAFETY: Acquires exclusive lock on shard map.
     *
     * NOTE: After adding a shard, some keys that previously routed to other
     *       shards may now route here. Use the Rebalancer to migrate data.
     */
    bool addShard(const std::string& shard_id, BufferPoolManager* buffer_pool);

    /**
     * Remove a shard from the cluster.
     *
     * ALGORITHM:
     *   1. Mark shard as DRAINING
     *   2. Remove from consistent hash ring (new writes go elsewhere)
     *   3. Caller should use Rebalancer to migrate remaining data first
     *   4. Remove shard metadata and table
     *
     * @param shard_id Shard to remove
     * @return true if removed, false if shard_id not found
     *
     * WARNING: Removing a shard without first migrating its data will cause
     *          data loss. Always use the Rebalancer before calling this.
     */
    bool removeShard(const std::string& shard_id);

    // ========================================================================
    // KEY ROUTING
    // ========================================================================

    /**
     * Get the Table instance responsible for a given key.
     *
     * Uses the consistent hash ring to determine which shard owns the key,
     * then returns a pointer to that shard's Table.
     *
     * @param key The key to route
     * @return Pointer to the owning Table, or nullptr if no shards exist
     *
     * EXAMPLE:
     *   Table* t = mgr.getShardForKey(42);
     *   if (t) { auto val = t->get(42); }
     *
     * THREAD SAFETY: Acquires shared lock (multiple readers allowed).
     */
    Table* getShardForKey(int64_t key);

    /**
     * Get the shard ID that a given key routes to.
     *
     * Useful for debugging and logging which shard owns a particular key.
     *
     * @param key The key to look up
     * @return Shard ID string, or empty string if no shards exist
     */
    std::string getShardIdForKey(int64_t key);

    // ========================================================================
    // METADATA & INTROSPECTION
    // ========================================================================

    /**
     * Get metadata for a specific shard.
     *
     * @param shard_id Shard to query
     * @return Optional containing metadata if shard exists, nullopt otherwise
     */
    std::optional<ShardMetadata> getShardMetadata(const std::string& shard_id);

    /**
     * Get metadata for all shards.
     *
     * @return Vector of all shard metadata entries
     */
    std::vector<ShardMetadata> getAllShardMetadata();

    /**
     * Get the number of active shards.
     *
     * @return Count of shards with ACTIVE status
     */
    size_t getActiveShardCount() const;

    /**
     * Get the total number of shards (all states).
     *
     * @return Total shard count
     */
    size_t getTotalShardCount() const;

    /**
     * Get all shard IDs currently registered.
     *
     * @return Vector of shard ID strings
     */
    std::vector<std::string> getAllShardIds() const;

    /**
     * Get direct access to a shard's Table by shard ID.
     *
     * @param shard_id Shard to look up
     * @return Pointer to Table, or nullptr if shard not found
     *
     * USED BY: Rebalancer for bulk data migration, QueryRouter for scatter-gather.
     */
    Table* getShardTable(const std::string& shard_id);

    /**
     * Update the record count for a shard (called after insert/remove).
     *
     * @param shard_id Which shard to update
     * @param delta Change in record count (+1 for insert, -1 for delete)
     */
    void updateRecordCount(const std::string& shard_id, int64_t delta);

private:
    // ========================================================================
    // INTERNAL STATE
    // ========================================================================

    /**
     * consistent_hash_: The hash ring that maps keys to shard IDs.
     * Adding/removing shards modifies this ring, which changes key routing.
     */
    ConsistentHash consistent_hash_;

    /**
     * shard_tables_: Maps shard_id -> Table instance.
     * Each Table is backed by its own BufferPoolManager/DiskManager.
     * Unique ownership: ShardManager owns the Table objects.
     */
    std::unordered_map<std::string, std::unique_ptr<Table>> shard_tables_;

    /**
     * shard_metadata_: Maps shard_id -> ShardMetadata.
     * Tracks operational state and statistics for each shard.
     */
    std::unordered_map<std::string, ShardMetadata> shard_metadata_;

    /**
     * mutex_: Protects shard_tables_, shard_metadata_, and consistent_hash_.
     * Uses a simple mutex for thread safety.
     *
     * PRODUCTION OPTIMIZATION:
     *   Use std::shared_mutex for reader-writer locking so that concurrent
     *   getShardForKey() calls don't block each other.
     */
    mutable std::mutex mutex_;
};

} // namespace minidb
