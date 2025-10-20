/**
 * ============================================================================
 * FILE: query_router.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the QueryRouter class, routing point queries to single shards
 *   and scatter-gathering range scans across all shards.
 *
 * IMPLEMENTATION NOTES:
 *   - Point queries (get, insert, remove) contact exactly one shard
 *   - Range scans fan out to every active shard and merge results
 *   - Shard unavailability is handled gracefully with partial results
 *   - Results are merged in key order for deterministic output
 *
 * ============================================================================
 */

#include "sharding/query_router.h"
#include "common/logger.h"
#include <algorithm>
#include <limits>

namespace minidb {

// ============================================================================
// CONSTRUCTOR
// ============================================================================

QueryRouter::QueryRouter(ShardManager& shard_manager)
    : shard_manager_(shard_manager) {

    LOG_INFO("QueryRouter initialized");
}

// ============================================================================
// POINT QUERY OPERATIONS
// ============================================================================

std::optional<std::string> QueryRouter::get(int64_t key) {
    // Step 1: Route the key to the correct shard via consistent hashing.
    // This is the core benefit of a sharded system: only one shard needs
    // to be consulted for a point query.
    Table* shard = shard_manager_.getShardForKey(key);
    if (!shard) {
        LOG_WARN("No shard available for key " + std::to_string(key));
        return std::nullopt;
    }

    // Step 2: Perform the lookup on the target shard.
    // The Table delegates to its B+ Tree, which does O(log N) search.
    return shard->get(key);
}

Status QueryRouter::insert(int64_t key, const std::string& value) {
    // Route to the owning shard.
    Table* shard = shard_manager_.getShardForKey(key);
    if (!shard) {
        LOG_ERROR("No shard available for insert of key " + std::to_string(key));
        return Status::IO_ERROR;
    }

    // Determine the shard ID so we can update record count on success.
    std::string shard_id = shard_manager_.getShardIdForKey(key);

    // Perform the insert on the target shard's B+ Tree.
    Status status = shard->insert(key, value);
    if (status == Status::OK) {
        // Increment the shard's record count in metadata.
        // This allows the monitoring system to track per-shard load.
        shard_manager_.updateRecordCount(shard_id, 1);
    }

    return status;
}

Status QueryRouter::remove(int64_t key) {
    Table* shard = shard_manager_.getShardForKey(key);
    if (!shard) {
        LOG_ERROR("No shard available for remove of key " + std::to_string(key));
        return Status::IO_ERROR;
    }

    std::string shard_id = shard_manager_.getShardIdForKey(key);

    Status status = shard->remove(key);
    if (status == Status::OK) {
        // Decrement the shard's record count.
        shard_manager_.updateRecordCount(shard_id, -1);
    }

    return status;
}

// ============================================================================
// SCATTER-GATHER OPERATIONS
// ============================================================================

QueryResult QueryRouter::scan(int64_t start_key, int64_t end_key) {
    QueryResult result;

    // Step 1: Get all shard IDs to fan out to.
    // In a range scan, we must contact EVERY shard because consistent hashing
    // does not preserve key ordering -- keys in [start, end] could be on any shard.
    std::vector<std::string> shard_ids = shard_manager_.getAllShardIds();
    result.shards_queried = shard_ids.size();

    if (shard_ids.empty()) {
        LOG_WARN("No shards available for range scan");
        result.success = false;
        result.error_message = "No shards available";
        return result;
    }

    // Step 2: Scatter -- query each shard independently.
    // In a production system, these queries would execute in parallel using
    // a thread pool. For educational clarity, we do them sequentially here.
    for (const auto& shard_id : shard_ids) {
        Table* shard = shard_manager_.getShardTable(shard_id);
        if (!shard) {
            // Shard became unavailable between getting the ID list and now.
            // This can happen during shard removal or failure.
            LOG_WARN("Shard " + shard_id + " unavailable during scatter-gather");
            result.shards_failed++;
            continue;
        }

        // Execute range scan on this shard.
        // Each shard returns its local results sorted by key.
        try {
            auto shard_results = shard->scan(start_key, end_key);

            // Append this shard's results to the combined result set.
            result.results.insert(result.results.end(),
                                  shard_results.begin(),
                                  shard_results.end());
        } catch (const std::exception& e) {
            // Catch any unexpected errors from the shard to prevent one
            // failing shard from aborting the entire scan.
            LOG_ERROR("Error scanning shard " + shard_id + ": " + e.what());
            result.shards_failed++;
        }
    }

    // Step 3: Gather -- merge results from all shards into global sorted order.
    // Each shard's results are locally sorted, but the global result is not
    // because keys are distributed across shards by hash, not by value.
    mergeResults(result.results);

    // Mark success if at least one shard responded.
    result.success = (result.shards_failed < result.shards_queried);
    if (result.shards_failed > 0) {
        result.error_message = std::to_string(result.shards_failed) +
                               " of " + std::to_string(result.shards_queried) +
                               " shards failed";
        LOG_WARN("Scatter-gather completed with partial results: " +
                 result.error_message);
    }

    return result;
}

QueryResult QueryRouter::scanAll() {
    // Scan the entire key space.
    // INT64_MIN and INT64_MAX ensure every possible key is included.
    return scan(std::numeric_limits<int64_t>::min(),
                std::numeric_limits<int64_t>::max());
}

// ============================================================================
// UTILITY
// ============================================================================

std::string QueryRouter::getTargetShard(int64_t key) {
    return shard_manager_.getShardIdForKey(key);
}

// ============================================================================
// INTERNAL HELPERS
// ============================================================================

void QueryRouter::mergeResults(std::vector<KeyValuePair>& results) {
    // Sort by key to produce a globally ordered result set.
    //
    // PRODUCTION OPTIMIZATION:
    //   Since each shard's results are already sorted, a k-way merge using
    //   a min-heap (priority queue) would be more efficient:
    //     O(N log S) vs O(N log N) where S = number of shards, N = total results
    //
    //   For our educational implementation, std::sort is simple and correct.
    std::sort(results.begin(), results.end(),
              [](const KeyValuePair& a, const KeyValuePair& b) {
                  return a.key < b.key;
              });
}

} // namespace minidb
