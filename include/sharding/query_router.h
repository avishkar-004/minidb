/**
 * ============================================================================
 * FILE: query_router.h
 * ============================================================================
 * PURPOSE:
 *   Routes queries to the correct shard(s) in a sharded database system.
 *   Handles both point queries (single-key lookups) and scatter-gather
 *   operations (range scans across all shards).
 *
 * WHAT YOU'LL LEARN:
 *   - Query routing strategies in distributed databases
 *   - Point queries vs scatter-gather (fan-out) queries
 *   - Merging results from multiple shards
 *   - Graceful error handling when shards are unavailable
 *
 * KEY CONCEPTS:
 *
 * 1. POINT QUERY ROUTING:
 *    A point query targets a single key. The router uses consistent hashing
 *    to find exactly one shard, making this O(1) in terms of shard lookups.
 *
 *    Client: GET key=42
 *      -> Router: hash(42) -> "shard_1"
 *      -> shard_1: search(42) -> "Alice"
 *      -> Router: return "Alice"
 *
 * 2. SCATTER-GATHER (FAN-OUT) QUERIES:
 *    Range scans and full-table scans must touch ALL shards because any
 *    shard might contain keys in the requested range.
 *
 *    Client: SCAN keys [10, 100]
 *      -> Router: fan out to ALL shards
 *      -> shard_0: rangeScan(10, 100) -> [{20, "Bob"}]
 *      -> shard_1: rangeScan(10, 100) -> [{42, "Alice"}, {55, "Carol"}]
 *      -> shard_2: rangeScan(10, 100) -> [{99, "Dave"}]
 *      -> Router: merge and sort all results
 *      -> Return: [{20, "Bob"}, {42, "Alice"}, {55, "Carol"}, {99, "Dave"}]
 *
 * 3. SHARD UNAVAILABILITY:
 *    If a shard is unreachable (INACTIVE/DRAINING), the router can:
 *    - Return partial results for range scans (with a warning)
 *    - Return an error for point queries on the missing shard
 *    - This trade-off between availability and consistency is a core
 *      distributed systems design decision (see CAP theorem).
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - MongoDB mongos: Routes queries based on shard key
 *   - CockroachDB: SQL layer routes to range replicas
 *   - Vitess vtgate: Query routing with scatter-gather
 *   - Elasticsearch: Coordinating node fans out to all shards
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "sharding/shard_manager.h"
#include "storage/bplustree.h"
#include <string>
#include <vector>
#include <optional>

namespace minidb {

// ============================================================================
// QUERY RESULT STRUCTURE
// ============================================================================

/**
 * Result of a routed query, which may span multiple shards.
 *
 * WHY A DEDICATED STRUCTURE:
 *   - Tracks which shard produced each result (useful for debugging)
 *   - Includes success/failure status for partial-result scenarios
 *   - Counts how many shards were queried (fan-out metric)
 *
 * EXAMPLE:
 *   QueryResult {
 *       success: true,
 *       results: [{42, "Alice"}, {55, "Bob"}],
 *       shards_queried: 3,
 *       shards_failed: 0,
 *       error_message: ""
 *   }
 */
struct QueryResult {
    bool success = false;                       // Did the overall query succeed?
    std::vector<KeyValuePair> results;          // Collected key-value pairs
    size_t shards_queried = 0;                  // How many shards were contacted
    size_t shards_failed = 0;                   // How many shards were unreachable
    std::string error_message;                  // Human-readable error description
};

// ============================================================================
// QUERY ROUTER CLASS
// ============================================================================

/**
 * QueryRouter routes database queries to the appropriate shard(s) using
 * the ShardManager's consistent hash ring.
 *
 * ARCHITECTURE:
 *
 *   Client
 *     |
 *     v
 *   QueryRouter -----> ShardManager (key -> shard routing)
 *     |                   |
 *     |           +-------+-------+
 *     |           |       |       |
 *     v           v       v       v
 *   Results  Shard_0  Shard_1  Shard_2
 *
 * THREAD SAFETY:
 *   The QueryRouter itself is stateless; all mutable state lives in the
 *   ShardManager. Multiple QueryRouter calls can execute concurrently.
 *
 * EXAMPLE USAGE:
 *   ShardManager mgr;
 *   // ... add shards ...
 *   QueryRouter router(mgr);
 *
 *   // Point query
 *   auto val = router.get(42);       // Routes to one shard
 *
 *   // Range scan (scatter-gather)
 *   auto result = router.scan(10, 100);  // Fans out to all shards
 *   for (auto& kv : result.results) {
 *       std::cout << kv.key << ": " << kv.value << "\n";
 *   }
 */
class QueryRouter {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct a QueryRouter backed by a ShardManager.
     *
     * @param shard_manager Reference to the ShardManager that owns shard Tables.
     *        The ShardManager must outlive this QueryRouter.
     */
    explicit QueryRouter(ShardManager& shard_manager);

    ~QueryRouter() = default;

    // ========================================================================
    // POINT QUERY OPERATIONS
    // ========================================================================

    /**
     * Route a GET query to the correct shard and retrieve the value.
     *
     * ALGORITHM:
     *   1. Ask ShardManager for the Table that owns this key
     *   2. Call Table::get(key) on that shard
     *   3. Return the value if found
     *
     * @param key The key to look up
     * @return Optional containing the value, or nullopt if not found or
     *         if the owning shard is unavailable
     *
     * TIME COMPLEXITY: O(log N) where N is the number of records in the shard
     * NETWORK COST: 1 shard contacted (optimal for point queries)
     */
    std::optional<std::string> get(int64_t key);

    /**
     * Route an INSERT to the correct shard.
     *
     * ALGORITHM:
     *   1. Determine owning shard via consistent hash
     *   2. Call Table::insert(key, value) on that shard
     *   3. Update shard record count on success
     *
     * @param key The key to insert
     * @param value The value to associate with the key
     * @return Status::OK on success, appropriate error otherwise
     */
    Status insert(int64_t key, const std::string& value);

    /**
     * Route a DELETE to the correct shard.
     *
     * @param key The key to remove
     * @return Status::OK on success, Status::NOT_FOUND if key absent
     */
    Status remove(int64_t key);

    // ========================================================================
    // SCATTER-GATHER OPERATIONS
    // ========================================================================

    /**
     * Execute a range scan across ALL shards (scatter-gather).
     *
     * ALGORITHM:
     *   1. Get list of all active shards from ShardManager
     *   2. Execute rangeScan(start_key, end_key) on each shard
     *   3. Merge all results into a single sorted vector
     *   4. Track any shards that failed to respond
     *
     * SCATTER-GATHER PATTERN:
     *   - "Scatter": Send the query to every shard
     *   - "Gather": Collect and merge all partial results
     *   - Necessary because consistent hashing distributes keys
     *     across shards in a non-range-preserving way
     *
     * @param start_key Lower bound of range (inclusive)
     * @param end_key Upper bound of range (inclusive)
     * @return QueryResult with merged, sorted results from all shards
     *
     * TIME COMPLEXITY: O(S * (log N + K)) where
     *   S = number of shards
     *   N = records per shard
     *   K = matching results per shard
     *
     * PARTIAL RESULTS:
     *   If some shards fail, the result will contain data from the
     *   remaining shards. Check result.shards_failed > 0 to detect this.
     */
    QueryResult scan(int64_t start_key, int64_t end_key);

    /**
     * Execute a full scan across all shards (returns every record).
     *
     * WARNING: Expensive! Reads all data from all shards.
     * Equivalent to: scan(INT64_MIN, INT64_MAX)
     *
     * @return QueryResult with all records from all shards
     */
    QueryResult scanAll();

    // ========================================================================
    // UTILITY
    // ========================================================================

    /**
     * Get the shard ID that a key routes to (for debugging/logging).
     *
     * @param key The key to check
     * @return Shard ID string
     */
    std::string getTargetShard(int64_t key);

private:
    // ========================================================================
    // INTERNAL HELPERS
    // ========================================================================

    /**
     * Merge and sort results from multiple shards.
     *
     * ALGORITHM:
     *   Uses std::sort on the combined vector, ordering by key.
     *   This produces a globally sorted result set from independently
     *   sorted per-shard results.
     *
     * PRODUCTION OPTIMIZATION:
     *   A k-way merge (using a min-heap) would be O(N log S) instead of
     *   O(N log N), since each per-shard result is already sorted.
     *   For educational clarity, we use simple sort here.
     *
     * @param results Vector of key-value pairs to sort in place
     */
    void mergeResults(std::vector<KeyValuePair>& results);

    /**
     * shard_manager_: Reference to the ShardManager that owns all shards.
     * The QueryRouter does not own or modify shard state directly.
     */
    ShardManager& shard_manager_;
};

} // namespace minidb
