/**
 * ============================================================================
 * FILE: rebalancer.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the Rebalancer class, which migrates data between shards
 *   after topology changes to maintain the consistent hashing invariant.
 *
 * IMPLEMENTATION NOTES:
 *   - Uses copy-then-delete for safe data migration (no data loss)
 *   - Scans each shard for keys that now belong elsewhere
 *   - Progress is tracked with atomic counters for thread-safe monitoring
 *   - Only one rebalance operation can run at a time
 *
 * ============================================================================
 */

#include "sharding/rebalancer.h"
#include "common/logger.h"
#include <limits>

namespace minidb {

// ============================================================================
// CONSTRUCTOR
// ============================================================================

Rebalancer::Rebalancer(ShardManager& shard_manager)
    : shard_manager_(shard_manager) {

    LOG_INFO("Rebalancer initialized");
}

// ============================================================================
// REBALANCING OPERATIONS
// ============================================================================

bool Rebalancer::rebalance() {
    // Prevent concurrent rebalance operations.
    // compare_exchange_strong: atomically check if is_running_ is false and set
    // it to true. If it was already true, another rebalance is in progress.
    bool expected = false;
    if (!is_running_.compare_exchange_strong(expected, true)) {
        LOG_WARN("Rebalance already in progress, skipping");
        return false;
    }

    LOG_INFO("Starting full cluster rebalance");

    // Reset progress counters for this run.
    progress_.total_keys.store(0);
    progress_.keys_migrated.store(0);
    progress_.keys_failed.store(0);
    progress_.is_complete.store(false);

    // Get all shard IDs in the cluster.
    std::vector<std::string> shard_ids = shard_manager_.getAllShardIds();

    if (shard_ids.size() < 2) {
        // Nothing to rebalance with fewer than 2 shards.
        LOG_INFO("Fewer than 2 shards, nothing to rebalance");
        progress_.is_complete.store(true);
        is_running_.store(false);
        return true;
    }

    // Phase 1: Count total keys across all shards to set progress.total_keys.
    // This gives us an accurate progress percentage during migration.
    uint64_t total_key_count = 0;
    for (const auto& shard_id : shard_ids) {
        Table* shard = shard_manager_.getShardTable(shard_id);
        if (!shard) continue;

        // Scan all keys in this shard.
        // Using full range: INT64_MIN to INT64_MAX.
        auto all_records = shard->scan(std::numeric_limits<int64_t>::min(),
                                       std::numeric_limits<int64_t>::max());
        total_key_count += all_records.size();
    }
    progress_.total_keys.store(total_key_count);

    LOG_INFO("Rebalance: " + std::to_string(total_key_count) +
             " total keys across " + std::to_string(shard_ids.size()) + " shards");

    // Phase 2: For each shard, check every key and migrate if needed.
    // A key needs migration if the consistent hash ring now maps it to a
    // different shard than the one it's currently stored on.
    for (const auto& source_id : shard_ids) {
        Table* source_shard = shard_manager_.getShardTable(source_id);
        if (!source_shard) continue;

        // Get all keys from this shard.
        auto records = source_shard->scan(std::numeric_limits<int64_t>::min(),
                                          std::numeric_limits<int64_t>::max());

        for (const auto& record : records) {
            // Where does the hash ring say this key should live?
            std::string target_id = shard_manager_.getShardIdForKey(record.key);

            if (target_id != source_id && !target_id.empty()) {
                // This key belongs to a different shard -- migrate it!
                Table* target_shard = shard_manager_.getShardTable(target_id);
                if (!target_shard) {
                    LOG_WARN("Target shard " + target_id +
                             " not available for key " + std::to_string(record.key));
                    progress_.keys_failed++;
                    continue;
                }

                progress_.source_shard = source_id;
                progress_.target_shard = target_id;

                bool ok = migrateKey(record.key, record.value,
                                     source_shard, target_shard,
                                     source_id, target_id);
                if (ok) {
                    progress_.keys_migrated++;
                } else {
                    progress_.keys_failed++;
                }
            }
        }
    }

    // Rebalance complete.
    progress_.is_complete.store(true);
    is_running_.store(false);

    LOG_INFO("Rebalance complete: " +
             std::to_string(progress_.keys_migrated.load()) + " keys migrated, " +
             std::to_string(progress_.keys_failed.load()) + " failed");

    return true;
}

uint64_t Rebalancer::migrateData(const std::string& source_shard_id,
                                  const std::string& target_shard_id) {
    Table* source = shard_manager_.getShardTable(source_shard_id);
    Table* target = shard_manager_.getShardTable(target_shard_id);

    if (!source || !target) {
        LOG_ERROR("Cannot migrate: source or target shard not found");
        return 0;
    }

    // Scan all records from the source shard.
    auto records = source->scan(std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::max());

    uint64_t migrated = 0;
    for (const auto& record : records) {
        // Check if this key should now live on the target shard.
        std::string correct_shard = shard_manager_.getShardIdForKey(record.key);
        if (correct_shard == target_shard_id) {
            if (migrateKey(record.key, record.value, source, target,
                           source_shard_id, target_shard_id)) {
                migrated++;
            }
        }
    }

    LOG_INFO("Migrated " + std::to_string(migrated) + " keys from " +
             source_shard_id + " to " + target_shard_id);

    return migrated;
}

// ============================================================================
// PROGRESS MONITORING
// ============================================================================

RebalanceProgress Rebalancer::getProgress() const {
    // Return a snapshot of atomic counters.
    // Each load is individually atomic; the caller sees a consistent-enough
    // view for progress display purposes.
    RebalanceProgress snapshot;
    snapshot.total_keys.store(progress_.total_keys.load());
    snapshot.keys_migrated.store(progress_.keys_migrated.load());
    snapshot.keys_failed.store(progress_.keys_failed.load());
    snapshot.is_complete.store(progress_.is_complete.load());
    snapshot.source_shard = progress_.source_shard;
    snapshot.target_shard = progress_.target_shard;
    return snapshot;
}

bool Rebalancer::isRunning() const {
    return is_running_.load();
}

// ============================================================================
// CALLBACKS
// ============================================================================

void Rebalancer::setMigrationCallback(MigrationCallback callback) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    migration_callback_ = std::move(callback);
}

// ============================================================================
// INTERNAL HELPERS
// ============================================================================

bool Rebalancer::migrateKey(int64_t key, const std::string& value,
                            Table* source, Table* target,
                            const std::string& source_id,
                            const std::string& target_id) {
    /**
     * COPY-THEN-DELETE MIGRATION STRATEGY:
     *
     *   Step 1: INSERT into target shard
     *     - If the key already exists on the target (perhaps from a previous
     *       partial migration), the insert returns DUPLICATE_KEY. This is fine;
     *       it means the copy already happened.
     *
     *   Step 2: DELETE from source shard
     *     - Only after confirming the key is on the target shard.
     *     - If the delete fails, the key exists on both shards (safe, just
     *       wastes space). A subsequent rebalance will clean it up.
     *
     *   DATA SAFETY GUARANTEE:
     *     At every point during migration, the key exists on at least one shard.
     *     If we crash between copy and delete, the key is on both shards (safe).
     *     If we crash before copy, the key is only on source (safe).
     */

    // Step 1: Copy to target.
    Status insert_status = target->insert(key, value);
    if (insert_status != Status::OK && insert_status != Status::DUPLICATE_KEY) {
        LOG_ERROR("Failed to migrate key " + std::to_string(key) +
                  " to " + target_id + ": " + statusToString(insert_status));
        return false;
    }

    // Step 2: Delete from source.
    Status remove_status = source->remove(key);
    if (remove_status != Status::OK) {
        // Key was copied but not removed. This is safe (data on both shards)
        // but should be logged so it can be cleaned up later.
        LOG_WARN("Key " + std::to_string(key) + " copied to " + target_id +
                 " but failed to remove from " + source_id);
    }

    // Update record counts in shard metadata.
    shard_manager_.updateRecordCount(source_id, -1);
    shard_manager_.updateRecordCount(target_id, 1);

    // Fire the migration callback if one is registered.
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        if (migration_callback_) {
            migration_callback_(key, source_id, target_id);
        }
    }

    return true;
}

} // namespace minidb
// fix: acquire rebalance mutex to prevent concurrent migrations
