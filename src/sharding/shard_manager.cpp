/**
 * ============================================================================
 * FILE: shard_manager.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the ShardManager class, which manages the lifecycle and routing
 *   for multiple database shards using consistent hashing.
 *
 * IMPLEMENTATION NOTES:
 *   - Each shard is an independent Table (backed by its own B+ Tree)
 *   - The consistent hash ring determines which shard owns a given key
 *   - All public methods are thread-safe via a mutex
 *   - Shard metadata tracks status, record counts, and timestamps
 *
 * ============================================================================
 */

#include "sharding/shard_manager.h"
#include <algorithm>

namespace minidb {

// ============================================================================
// CONSTRUCTOR
// ============================================================================

ShardManager::ShardManager(uint32_t virtual_nodes_per_shard)
    : consistent_hash_(virtual_nodes_per_shard) {

    LOG_INFO("ShardManager created with " +
             std::to_string(virtual_nodes_per_shard) +
             " virtual nodes per shard");
}

// ============================================================================
// SHARD LIFECYCLE OPERATIONS
// ============================================================================

bool ShardManager::addShard(const std::string& shard_id,
                            BufferPoolManager* buffer_pool) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Check if shard already exists to prevent duplicates.
    // Duplicate shard IDs would cause routing ambiguity.
    if (shard_tables_.find(shard_id) != shard_tables_.end()) {
        LOG_WARN("Shard " + shard_id + " already exists, cannot add");
        return false;
    }

    // Step 1: Create a new Table for this shard.
    // Each shard gets its own Table with an independent B+ Tree index.
    // The table name matches the shard_id for easy identification.
    auto table = std::make_unique<Table>(shard_id, buffer_pool);
    shard_tables_[shard_id] = std::move(table);

    // Step 2: Register the shard in the consistent hash ring.
    // This creates virtual_nodes_per_shard entries on the ring, ensuring
    // even key distribution across shards.
    consistent_hash_.addNode(shard_id);

    // Step 3: Initialize metadata with ACTIVE status.
    // In a production system, the shard might start in CREATING state and
    // transition to ACTIVE after data migration completes.
    ShardMetadata metadata(shard_id);
    metadata.status = ShardStatus::ACTIVE;
    shard_metadata_[shard_id] = metadata;

    LOG_INFO("Added shard " + shard_id + " (status: ACTIVE)");
    return true;
}

bool ShardManager::removeShard(const std::string& shard_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Verify the shard exists before attempting removal.
    auto it = shard_tables_.find(shard_id);
    if (it == shard_tables_.end()) {
        LOG_WARN("Shard " + shard_id + " not found, cannot remove");
        return false;
    }

    // Step 1: Mark as DRAINING so monitoring can track the transition.
    // In a production system, this state would prevent new writes while
    // allowing the Rebalancer to migrate remaining data.
    if (shard_metadata_.count(shard_id)) {
        shard_metadata_[shard_id].status = ShardStatus::DRAINING;
    }

    // Step 2: Remove from the consistent hash ring.
    // After this, new key lookups will no longer route to this shard.
    // Existing data still needs to be migrated before the table is dropped.
    consistent_hash_.removeNode(shard_id);

    // Step 3: Remove the table and metadata.
    // WARNING: Any data still in this shard's table will be lost.
    // The caller should use the Rebalancer to migrate data first.
    shard_tables_.erase(it);
    shard_metadata_.erase(shard_id);

    LOG_INFO("Removed shard " + shard_id);
    return true;
}

// ============================================================================
// KEY ROUTING
// ============================================================================

Table* ShardManager::getShardForKey(int64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Use consistent hashing to find the responsible shard.
    // The hash ring maps the key to a shard_id based on the key's hash
    // position on the ring.
    std::string shard_id = consistent_hash_.getNode(key);
    if (shard_id.empty()) {
        // No shards registered -- cannot route the key.
        return nullptr;
    }

    auto it = shard_tables_.find(shard_id);
    if (it == shard_tables_.end()) {
        // Shard was in the ring but not in our table map -- should not happen.
        LOG_ERROR("Shard " + shard_id + " found in hash ring but missing from table map");
        return nullptr;
    }

    // Update last-accessed timestamp for monitoring.
    if (shard_metadata_.count(shard_id)) {
        shard_metadata_[shard_id].last_accessed = std::chrono::steady_clock::now();
    }

    return it->second.get();
}

std::string ShardManager::getShardIdForKey(int64_t key) {
    std::lock_guard<std::mutex> lock(mutex_);
    return consistent_hash_.getNode(key);
}

// ============================================================================
// METADATA & INTROSPECTION
// ============================================================================

std::optional<ShardMetadata> ShardManager::getShardMetadata(
        const std::string& shard_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = shard_metadata_.find(shard_id);
    if (it == shard_metadata_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<ShardMetadata> ShardManager::getAllShardMetadata() {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<ShardMetadata> result;
    result.reserve(shard_metadata_.size());
    for (const auto& [id, meta] : shard_metadata_) {
        result.push_back(meta);
    }
    return result;
}

size_t ShardManager::getActiveShardCount() const {
    std::lock_guard<std::mutex> lock(mutex_);

    size_t count = 0;
    for (const auto& [id, meta] : shard_metadata_) {
        if (meta.status == ShardStatus::ACTIVE) {
            ++count;
        }
    }
    return count;
}

size_t ShardManager::getTotalShardCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shard_tables_.size();
}

std::vector<std::string> ShardManager::getAllShardIds() const {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<std::string> ids;
    ids.reserve(shard_tables_.size());
    for (const auto& [id, table] : shard_tables_) {
        ids.push_back(id);
    }
    return ids;
}

Table* ShardManager::getShardTable(const std::string& shard_id) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = shard_tables_.find(shard_id);
    if (it == shard_tables_.end()) {
        return nullptr;
    }
    return it->second.get();
}

void ShardManager::updateRecordCount(const std::string& shard_id,
                                     int64_t delta) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = shard_metadata_.find(shard_id);
    if (it != shard_metadata_.end()) {
        // Safely handle underflow: don't let record_count go negative
        // (it's stored as uint64_t).
        if (delta < 0 && static_cast<uint64_t>(-delta) > it->second.record_count) {
            it->second.record_count = 0;
        } else {
            it->second.record_count = static_cast<uint64_t>(
                static_cast<int64_t>(it->second.record_count) + delta);
        }
    }
}

} // namespace minidb
