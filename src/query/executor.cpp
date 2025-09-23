/**
 * ============================================================================
 * FILE: executor.cpp
 * ============================================================================
 * PURPOSE:
 *   Query Executor implementation - the engine that runs database queries.
 *   Takes a plan tree from the optimizer and executes it to produce results.
 *
 * ARCHITECTURE:
 *   The executor recursively walks the plan tree, executing operators
 *   from leaves (scans) to root (final result). Each operator materializes
 *   its output as a vector of KeyValuePair rows.
 *
 *   Plan Tree:
 *     LimitPlan(5)                    <- root: execute last
 *        |
 *     SortPlan("key", DESC)           <- intermediate
 *        |
 *     FilterPlan(key > 10)            <- intermediate
 *        |
 *     SeqScanPlan("users")            <- leaf: execute first
 *
 *   Execution Order:
 *     1. SeqScan -> all rows
 *     2. Filter  -> rows matching key > 10
 *     3. Sort    -> sorted by key DESC
 *     4. Limit   -> first 5 rows
 *
 * OPERATORS IMPLEMENTED:
 *
 *   Data Access:
 *     - SeqScan:         Full table scan O(n)
 *     - IndexScan:       B+ Tree point lookup O(log n)
 *
 *   Data Modification:
 *     - Insert:          B+ Tree insertion O(log n)
 *     - Update:          Single-key or predicate-based update
 *     - Delete:          Single-key or predicate-based delete
 *
 *   Query Processing:
 *     - Filter:          WHERE clause evaluation O(n)
 *     - NestedLoopJoin:  Nested loop join O(n*m)
 *     - HashJoin:        Hash-based join O(n+m)
 *     - Aggregate:       GROUP BY + COUNT/SUM/AVG/MIN/MAX O(n)
 *     - Sort:            ORDER BY using std::sort O(n log n)
 *     - Projection:      Column selection O(n)
 *     - Limit:           Row count cap O(1)
 *
 * ============================================================================
 */

#include "query/executor.h"
#include "common/logger.h"
#include <limits>
#include <algorithm>
#include <unordered_map>
#include <cmath>
#include <sstream>

namespace minidb {

// ============================================================================
// MAIN EXECUTE DISPATCHER
// ============================================================================

/**
 * Execute a query plan tree
 *
 * ALGORITHM:
 *   Dispatch based on plan type. Each execution function handles its
 *   own children recursively (calling execute() on child plans).
 *
 * WHY SWITCH/DYNAMIC_CAST:
 *   We use getType() to dispatch and dynamic_cast to access type-specific
 *   fields. An alternative is the Visitor pattern, but switch+cast is
 *   simpler and sufficient for our operator count.
 */
ResultSet Executor::execute(const std::shared_ptr<PlanNode>& plan) {
    if (!plan) {
        ResultSet result;
        result.success = false;
        result.error_message = "Null plan";
        return result;
    }

    switch (plan->getType()) {
        // Data access operators
        case PlanType::SEQ_SCAN:
            return executeSeqScan(
                dynamic_cast<const SeqScanPlan*>(plan.get()));

        case PlanType::INDEX_SCAN:
            return executeIndexScan(
                dynamic_cast<const IndexScanPlan*>(plan.get()));

        // Data modification operators
        case PlanType::INSERT:
            return executeInsert(
                dynamic_cast<const InsertPlan*>(plan.get()));

        case PlanType::UPDATE:
            return executeUpdate(
                dynamic_cast<const UpdatePlan*>(plan.get()));

        case PlanType::DELETE_OP:
            return executeDelete(
                dynamic_cast<const DeletePlan*>(plan.get()));

        // Query processing operators
        case PlanType::FILTER:
            return executeFilter(
                dynamic_cast<const FilterPlan*>(plan.get()));

        case PlanType::PROJECT:
            return executeProjection(
                dynamic_cast<const ProjectionPlan*>(plan.get()));

        case PlanType::NESTED_LOOP_JOIN:
            return executeNestedLoopJoin(
                dynamic_cast<const NestedLoopJoinPlan*>(plan.get()));

        case PlanType::HASH_JOIN:
            return executeHashJoin(
                dynamic_cast<const HashJoinPlan*>(plan.get()));

        case PlanType::AGGREGATE:
            return executeAggregate(
                dynamic_cast<const AggregatePlan*>(plan.get()));

        case PlanType::SORT:
            return executeSort(
                dynamic_cast<const SortPlan*>(plan.get()));

        case PlanType::LIMIT:
            return executeLimit(
                dynamic_cast<const LimitPlan*>(plan.get()));

        default: {
            ResultSet result;
            result.success = false;
            result.error_message = "Unsupported plan type";
            return result;
        }
    }
}

// ============================================================================
// HELPER FUNCTIONS
// ============================================================================

/**
 * Look up a table by name
 *
 * Searches the tables_ map first, then falls back to the default table_.
 * This enables multi-table queries (JOINs) while maintaining backward
 * compatibility with single-table executor construction.
 */
Table* Executor::getTable(const std::string& name) const {
    auto it = tables_.find(name);
    if (it != tables_.end()) {
        return it->second;
    }
    // Fallback to default table for backward compatibility
    return table_;
}

/**
 * Extract join column value from a row
 *
 * For our simplified key-value model:
 *   "key" column → return the row's key (int64_t)
 *   "value" column → attempt to parse value as int, or hash it
 *
 * WHY INT64 FOR JOIN:
 *   Hash join and nested loop join compare values for equality.
 *   Using int64_t allows direct numeric comparison for the key column.
 *   For string values, we fall back to hashing for the hash join.
 */
int64_t Executor::getJoinColumnValue(const KeyValuePair& row,
                                      const std::string& column) const {
    if (column == "key") {
        return row.key;
    }
    // For "value" column: try to parse as integer, fallback to hash
    try {
        return std::stoll(row.value);
    } catch (...) {
        // Use a simple string hash for non-numeric values
        return static_cast<int64_t>(std::hash<std::string>{}(row.value));
    }
}

// ============================================================================
// SCAN OPERATORS
// ============================================================================

/**
 * Execute sequential scan - read all rows from table
 *
 * ALGORITHM:
 *   1. Look up table by name
 *   2. Scan from MIN_KEY to MAX_KEY (all rows)
 *   3. Return all rows in ResultSet
 *
 * WHY MIN/MAX:
 *   The B+ Tree's rangeScan method uses inclusive bounds.
 *   INT64_MIN to INT64_MAX covers the entire key space.
 */
ResultSet Executor::executeSeqScan(const SeqScanPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid scan plan";
        return result;
    }

    // Look up table by name (supports multi-table queries)
    Table* table = getTable(plan->getTableName());
    if (!table) {
        result.success = false;
        result.error_message = "Table not found: " + plan->getTableName();
        return result;
    }

    // Scan all rows using B+ Tree range scan
    const int64_t MIN_KEY = std::numeric_limits<int64_t>::min();
    const int64_t MAX_KEY = std::numeric_limits<int64_t>::max();
    result.rows = table->scan(MIN_KEY, MAX_KEY);
    result.success = true;

    LOG_INFO("SeqScan on " + plan->getTableName() +
             ": " + std::to_string(result.rows.size()) + " rows");

    return result;
}

/**
 * Execute index scan - B+ Tree point lookup
 *
 * Uses table->get(key) for O(log n) lookup.
 * Returns one row or empty result (not found is not an error).
 */
ResultSet Executor::executeIndexScan(const IndexScanPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid index scan plan";
        return result;
    }

    Table* table = getTable(plan->getTableName());
    if (!table) {
        result.success = false;
        result.error_message = "Table not found: " + plan->getTableName();
        return result;
    }

    int64_t key = plan->getKey();
    auto value = table->get(key);

    if (value.has_value()) {
        result.rows.push_back(KeyValuePair(key, value.value()));
    }
    result.success = true;

    LOG_INFO("IndexScan for key " + std::to_string(key) +
             ": " + (value.has_value() ? "found" : "not found"));

    return result;
}

// ============================================================================
// MODIFICATION OPERATORS
// ============================================================================

/**
 * Execute insert - add new row via B+ Tree
 */
ResultSet Executor::executeInsert(const InsertPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid insert plan";
        return result;
    }

    Table* table = getTable(plan->getTableName());
    if (!table) {
        result.success = false;
        result.error_message = "Table not found: " + plan->getTableName();
        return result;
    }

    Status status = table->insert(plan->getKey(), plan->getValue());

    if (status == Status::OK) {
        result.rows_affected = 1;
        result.success = true;
    } else {
        result.success = false;
        result.error_message = statusToString(status);
    }

    LOG_INFO("Insert key " + std::to_string(plan->getKey()) +
             ": " + statusToString(status));

    return result;
}

/**
 * Execute update - modify rows matching criteria
 *
 * TWO MODES:
 *
 * Mode 1: Simple key update (legacy)
 *   Directly look up the key, remove old row, insert updated row.
 *   Fast: O(log n) for single-key operations.
 *
 * Mode 2: WHERE clause update (enhanced)
 *   Scan all rows, evaluate WHERE clause, update matching rows.
 *   Handles complex predicates: key > 10 AND key < 20
 *   Slower: O(n) scan + O(k log n) modifications.
 *
 * TRANSACTION NOTE:
 *   In a production database, the scan + modify pattern would be
 *   wrapped in a transaction to ensure atomicity. If any modification
 *   fails, all changes would be rolled back. Our simplified version
 *   does not roll back partial updates.
 */
ResultSet Executor::executeUpdate(const UpdatePlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid update plan";
        return result;
    }

    Table* table = getTable(plan->getTableName());
    if (!table) {
        result.success = false;
        result.error_message = "Table not found: " + plan->getTableName();
        return result;
    }

    if (plan->usesWhereClause()) {
        // ================================================================
        // Mode 2: WHERE clause update
        // ================================================================
        // Scan all rows, find those matching the WHERE clause,
        // and update their values.
        //
        // IMPORTANT: We collect matching keys first, then modify.
        // Modifying during iteration would invalidate the scan.

        const WhereClause& where = plan->getWhereClause();
        std::string new_value = plan->getValue();

        // Step 1: Scan all rows and collect keys that match
        const int64_t MIN_KEY = std::numeric_limits<int64_t>::min();
        const int64_t MAX_KEY = std::numeric_limits<int64_t>::max();
        auto all_rows = table->scan(MIN_KEY, MAX_KEY);

        std::vector<int64_t> matching_keys;
        for (const auto& row : all_rows) {
            if (where.evaluate(row)) {
                matching_keys.push_back(row.key);
            }
        }

        // Step 2: Update each matching row (remove + insert with new value)
        size_t updated = 0;
        for (int64_t key : matching_keys) {
            Status remove_status = table->remove(key);
            if (remove_status == Status::OK) {
                Status insert_status = table->insert(key, new_value);
                if (insert_status == Status::OK) {
                    ++updated;
                } else {
                    // Insertion failed — try to restore old value
                    // This is a simplified error handling; production would
                    // use transaction rollback.
                    LOG_WARN("Update insert failed for key " +
                             std::to_string(key));
                }
            }
        }

        result.rows_affected = updated;
        result.success = true;

        LOG_INFO("Update with WHERE clause: " + std::to_string(updated) +
                 " rows affected");
    } else {
        // ================================================================
        // Mode 1: Simple key update (legacy path)
        // ================================================================
        int64_t key = plan->getKey();
        std::string new_value = plan->getValue();

        auto existing = table->get(key);
        if (!existing.has_value()) {
            result.success = false;
            result.error_message = "Key not found: " + std::to_string(key);
            return result;
        }

        Status status = table->remove(key);
        if (status != Status::OK) {
            result.success = false;
            result.error_message = statusToString(status);
            return result;
        }

        status = table->insert(key, new_value);
        if (status != Status::OK) {
            result.success = false;
            result.error_message = statusToString(status);
            return result;
        }

        result.rows_affected = 1;
        result.success = true;

        LOG_INFO("Update key " + std::to_string(key));
    }

    return result;
}

/**
 * Execute delete - remove rows matching criteria
 *
 * TWO MODES (same pattern as UPDATE):
 *
 * Mode 1: Simple key delete — direct B+ Tree removal
 * Mode 2: WHERE clause delete — scan, match, then remove
 *
 * COLLECT-THEN-DELETE PATTERN:
 *   We must NOT delete during iteration. The scan returns a snapshot
 *   of all rows; we collect keys of matching rows, then delete them
 *   in a separate pass. This is the standard pattern in databases
 *   to avoid iterator invalidation.
 */
ResultSet Executor::executeDelete(const DeletePlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid delete plan";
        return result;
    }

    Table* table = getTable(plan->getTableName());
    if (!table) {
        result.success = false;
        result.error_message = "Table not found: " + plan->getTableName();
        return result;
    }

    if (plan->usesWhereClause()) {
        // ================================================================
        // Mode 2: WHERE clause delete
        // ================================================================
        const WhereClause& where = plan->getWhereClause();

        // Step 1: Scan and collect matching keys
        const int64_t MIN_KEY = std::numeric_limits<int64_t>::min();
        const int64_t MAX_KEY = std::numeric_limits<int64_t>::max();
        auto all_rows = table->scan(MIN_KEY, MAX_KEY);

        std::vector<int64_t> matching_keys;
        for (const auto& row : all_rows) {
            if (where.evaluate(row)) {
                matching_keys.push_back(row.key);
            }
        }

        // Step 2: Delete each matching row
        size_t deleted = 0;
        for (int64_t key : matching_keys) {
            Status status = table->remove(key);
            if (status == Status::OK) {
                ++deleted;
            }
        }

        result.rows_affected = deleted;
        result.success = true;

        LOG_INFO("Delete with WHERE clause: " + std::to_string(deleted) +
                 " rows affected");
    } else {
        // ================================================================
        // Mode 1: Simple key delete
        // ================================================================
        int64_t key = plan->getKey();
        Status status = table->remove(key);

        if (status == Status::OK) {
            result.rows_affected = 1;
            result.success = true;
        } else {
            result.success = false;
            result.error_message = statusToString(status);
        }

        LOG_INFO("Delete key " + std::to_string(key) +
                 ": " + statusToString(status));
    }

    return result;
}

// ============================================================================
// FILTER OPERATOR
// ============================================================================

/**
 * Execute filter - apply WHERE clause predicates
 *
 * ALGORITHM:
 *   1. Execute child operator to get all input rows
 *   2. For each row, evaluate the WHERE clause (predicates + AND/OR)
 *   3. Keep rows that evaluate to true
 *   4. Return filtered rows
 *
 * WHY SEPARATE FROM SCAN:
 *   In production databases, filter pushdown merges the filter into
 *   the scan operator. Our architecture keeps them separate for clarity:
 *   SeqScan reads data, Filter evaluates predicates. This separation
 *   makes each operator's responsibility clear.
 *
 * SELECTIVITY:
 *   The fraction of rows that pass the filter is called "selectivity".
 *   High selectivity (few rows pass) = filter is very effective.
 *   Low selectivity (most rows pass) = filter has little benefit.
 *   Production optimizers estimate selectivity to choose between
 *   IndexScan and SeqScan+Filter.
 */
ResultSet Executor::executeFilter(const FilterPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid filter plan";
        return result;
    }

    // Must have exactly one child (the data source)
    const auto& children = plan->getChildren();
    if (children.empty()) {
        result.success = false;
        result.error_message = "Filter has no child operator";
        return result;
    }

    // Step 1: Execute child to get input rows
    ResultSet child_result = execute(children[0]);
    if (!child_result.success) {
        return child_result;
    }

    // Step 2: Apply WHERE clause to each row
    const WhereClause& where = plan->getWhereClause();
    for (const auto& row : child_result.rows) {
        if (where.evaluate(row)) {
            result.rows.push_back(row);
        }
    }

    result.success = true;

    LOG_INFO("Filter: " + std::to_string(child_result.rows.size()) +
             " -> " + std::to_string(result.rows.size()) + " rows");

    return result;
}

// ============================================================================
// JOIN OPERATORS
// ============================================================================

/**
 * Execute nested loop join
 *
 * ALGORITHM:
 *   for each row in left_child:        // O(n)
 *     for each row in right_child:     // O(m) for each left row
 *       if join_condition(left, right):
 *         emit combined_row
 *
 * COMBINED ROW FORMAT:
 *   key = left.key
 *   value = "left.value|right.key:right.value"
 *
 * This format preserves all data from both tables in a single KeyValuePair.
 * Production databases would use a proper row format with named columns.
 *
 * TOTAL TIME: O(n * m) — quadratic in table sizes
 */
ResultSet Executor::executeNestedLoopJoin(const NestedLoopJoinPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid nested loop join plan";
        return result;
    }

    const auto& children = plan->getChildren();
    if (children.size() < 2) {
        result.success = false;
        result.error_message = "Nested loop join requires two children";
        return result;
    }

    // Execute both children to get their rows
    ResultSet left_result = execute(children[0]);
    ResultSet right_result = execute(children[1]);

    if (!left_result.success || !right_result.success) {
        result.success = false;
        result.error_message = "Child execution failed";
        return result;
    }

    // Nested loop: for each left row, scan all right rows
    const std::string& left_col = plan->getLeftColumn();
    const std::string& right_col = plan->getRightColumn();

    for (const auto& left_row : left_result.rows) {
        int64_t left_val = getJoinColumnValue(left_row, left_col);

        for (const auto& right_row : right_result.rows) {
            int64_t right_val = getJoinColumnValue(right_row, right_col);

            if (left_val == right_val) {
                // Match found — combine rows
                KeyValuePair combined;
                combined.key = left_row.key;
                combined.value = left_row.value + "|" +
                                 std::to_string(right_row.key) + ":" +
                                 right_row.value;
                result.rows.push_back(combined);
            }
        }
    }

    result.success = true;

    LOG_INFO("NestedLoopJoin: " + std::to_string(left_result.rows.size()) +
             " x " + std::to_string(right_result.rows.size()) +
             " -> " + std::to_string(result.rows.size()) + " rows");

    return result;
}

/**
 * Execute hash join
 *
 * TWO-PHASE ALGORITHM:
 *
 * Phase 1 - BUILD:
 *   Build a hash table from the left (build) side.
 *   Key: join column value
 *   Value: list of rows with that value (handles duplicates)
 *
 *   hash_table: { join_key -> [row1, row2, ...] }
 *
 * Phase 2 - PROBE:
 *   For each row in the right (probe) side:
 *     1. Compute join column value
 *     2. Look up in hash table: O(1) average
 *     3. For each matching row: emit combined row
 *
 * WHY HASH TABLE HANDLES DUPLICATES:
 *   Multiple rows can have the same join column value. For example,
 *   a user (key=1) may have multiple orders (all with user_key=1).
 *   The hash table stores a vector of rows per key to handle this.
 *
 * TIME: O(n + m) average case (n = build, m = probe)
 * MEMORY: O(n) for hash table of build side
 *
 * PRODUCTION CONSIDERATIONS:
 *   - Choose smaller table as build side (less memory)
 *   - Grace hash join: spill to disk if hash table too large
 *   - Bloom filter: skip probe rows that can't match
 */
ResultSet Executor::executeHashJoin(const HashJoinPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid hash join plan";
        return result;
    }

    const auto& children = plan->getChildren();
    if (children.size() < 2) {
        result.success = false;
        result.error_message = "Hash join requires two children";
        return result;
    }

    // Execute both children
    ResultSet left_result = execute(children[0]);
    ResultSet right_result = execute(children[1]);

    if (!left_result.success || !right_result.success) {
        result.success = false;
        result.error_message = "Child execution failed";
        return result;
    }

    const std::string& left_col = plan->getLeftColumn();
    const std::string& right_col = plan->getRightColumn();

    // ====================================================================
    // Phase 1: BUILD hash table from left (build) side
    // ====================================================================
    // We use an unordered_map with vector values to handle duplicate keys.
    // For example, if two users have key=1, both are stored under key 1.
    //
    // WHY MULTIMAP ALTERNATIVE:
    //   We could use std::unordered_multimap, but vector-of-vectors gives
    //   better locality when iterating matches for a single probe key.

    std::unordered_map<int64_t, std::vector<KeyValuePair>> hash_table;

    for (const auto& row : left_result.rows) {
        int64_t join_val = getJoinColumnValue(row, left_col);
        hash_table[join_val].push_back(row);
    }

    LOG_INFO("HashJoin build phase: " +
             std::to_string(left_result.rows.size()) + " rows hashed into " +
             std::to_string(hash_table.size()) + " buckets");

    // ====================================================================
    // Phase 2: PROBE with right (probe) side
    // ====================================================================
    // For each right row, look up its join value in the hash table.
    // If found, emit a combined row for each matching left row.

    for (const auto& right_row : right_result.rows) {
        int64_t probe_val = getJoinColumnValue(right_row, right_col);

        auto it = hash_table.find(probe_val);
        if (it != hash_table.end()) {
            // Found matches — emit combined row for each
            for (const auto& left_row : it->second) {
                KeyValuePair combined;
                combined.key = left_row.key;
                combined.value = left_row.value + "|" +
                                 std::to_string(right_row.key) + ":" +
                                 right_row.value;
                result.rows.push_back(combined);
            }
        }
    }

    result.success = true;

    LOG_INFO("HashJoin probe phase: " +
             std::to_string(right_result.rows.size()) + " probes -> " +
             std::to_string(result.rows.size()) + " matches");

    return result;
}

// ============================================================================
// AGGREGATE OPERATOR
// ============================================================================

/**
 * Execute aggregation with optional GROUP BY
 *
 * IMPLEMENTATION OVERVIEW:
 *
 * Without GROUP BY:
 *   Single set of accumulators for all rows.
 *   Result: one output row.
 *
 * With GROUP BY:
 *   Hash map from group key to set of accumulators.
 *   Result: one output row per group.
 *
 * ACCUMULATOR STATE:
 *   For each aggregate function, we track:
 *     COUNT: count (number of rows)
 *     SUM: sum (running total)
 *     AVG: sum + count (divide at end)
 *     MIN: min_val (smallest value seen)
 *     MAX: max_val (largest value seen)
 *
 * RESULT ENCODING:
 *   Since our data model is key-value pairs (not full rows), we encode
 *   aggregate results as:
 *     key = first numeric aggregate result (or 0)
 *     value = comma-separated string of all aggregate values
 *
 *   For GROUP BY:
 *     key = group key (if grouping by "key" column)
 *     value = group_identifier + ":" + aggregate values
 *
 * PRODUCTION COMPARISON:
 *   Production databases return proper typed result sets with column names.
 *   Our encoding is simplified but preserves all aggregate values.
 */
ResultSet Executor::executeAggregate(const AggregatePlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid aggregate plan";
        return result;
    }

    // Execute child to get input rows
    const auto& children = plan->getChildren();
    if (children.empty()) {
        result.success = false;
        result.error_message = "Aggregate has no child operator";
        return result;
    }

    ResultSet child_result = execute(children[0]);
    if (!child_result.success) {
        return child_result;
    }

    const auto& functions = plan->getFunctions();

    if (!plan->hasGroupBy()) {
        // ================================================================
        // NO GROUP BY: Single set of accumulators
        // ================================================================
        // Process all rows into one accumulator set.

        // Initialize accumulators for each aggregate function
        struct Accumulator {
            int64_t count = 0;
            double sum = 0.0;
            double min_val = std::numeric_limits<double>::max();
            double max_val = std::numeric_limits<double>::lowest();
        };

        std::vector<Accumulator> accumulators(functions.size());

        // Process each row
        for (const auto& row : child_result.rows) {
            for (size_t i = 0; i < functions.size(); ++i) {
                const auto& func = functions[i];
                auto& acc = accumulators[i];

                // Get the value to aggregate
                double val = 0.0;
                if (func.column == "*") {
                    val = 1.0;  // COUNT(*) just counts rows
                } else if (func.column == "key") {
                    val = static_cast<double>(row.key);
                } else {
                    // Try to parse value column as number
                    try {
                        val = std::stod(row.value);
                    } catch (...) {
                        val = 0.0;
                    }
                }

                // Update accumulator based on function type
                acc.count++;
                acc.sum += val;
                if (val < acc.min_val) acc.min_val = val;
                if (val > acc.max_val) acc.max_val = val;
            }
        }

        // Build result row
        // Encode aggregate results as: key = first_result, value = "v1,v2,..."
        KeyValuePair result_row;
        std::ostringstream oss;

        for (size_t i = 0; i < functions.size(); ++i) {
            if (i > 0) oss << ",";

            const auto& func = functions[i];
            const auto& acc = accumulators[i];

            double final_val = 0.0;
            switch (func.type) {
                case AggregateType::COUNT:
                    final_val = static_cast<double>(acc.count);
                    break;
                case AggregateType::SUM:
                    final_val = acc.sum;
                    break;
                case AggregateType::AVG:
                    final_val = (acc.count > 0) ? acc.sum / acc.count : 0.0;
                    break;
                case AggregateType::MIN:
                    final_val = (acc.count > 0) ? acc.min_val : 0.0;
                    break;
                case AggregateType::MAX:
                    final_val = (acc.count > 0) ? acc.max_val : 0.0;
                    break;
            }

            // Format as integer if whole number, otherwise as double
            if (final_val == std::floor(final_val) &&
                std::abs(final_val) < 1e15) {
                oss << static_cast<int64_t>(final_val);
            } else {
                oss << final_val;
            }

            // Set key to first result if numeric
            if (i == 0) {
                result_row.key = static_cast<int64_t>(final_val);
            }
        }

        result_row.value = oss.str();
        result.rows.push_back(result_row);

    } else {
        // ================================================================
        // WITH GROUP BY: Hash map of accumulators per group
        // ================================================================
        // Group rows by the specified column, then compute aggregates
        // within each group.

        const std::string& group_col = plan->getGroupByColumn();

        // Per-group accumulator: one set of counters per aggregate function
        struct GroupAccumulator {
            int64_t count = 0;
            double sum = 0.0;
            double min_val = std::numeric_limits<double>::max();
            double max_val = std::numeric_limits<double>::lowest();
        };

        // Map: group_key_string -> {group_key_int, group_accumulators}
        struct GroupData {
            int64_t group_key_int = 0;      // For key column grouping
            std::string group_key_str;       // Group identifier
            std::vector<GroupAccumulator> accumulators;
        };

        // Use string key for the map (handles both key and value grouping)
        std::unordered_map<std::string, GroupData> groups;

        for (const auto& row : child_result.rows) {
            // Determine group key
            std::string group_key;
            int64_t group_key_int = 0;
            if (group_col == "key") {
                group_key = std::to_string(row.key);
                group_key_int = row.key;
            } else {
                group_key = row.value;
                group_key_int = 0;
            }

            // Initialize group if new
            auto& group = groups[group_key];
            if (group.accumulators.empty()) {
                group.group_key_str = group_key;
                group.group_key_int = group_key_int;
                group.accumulators.resize(functions.size());
            }

            // Update accumulators for each aggregate function
            for (size_t i = 0; i < functions.size(); ++i) {
                const auto& func = functions[i];
                auto& acc = group.accumulators[i];

                double val = 0.0;
                if (func.column == "*") {
                    val = 1.0;
                } else if (func.column == "key") {
                    val = static_cast<double>(row.key);
                } else {
                    try {
                        val = std::stod(row.value);
                    } catch (...) {
                        val = 0.0;
                    }
                }

                acc.count++;
                acc.sum += val;
                if (val < acc.min_val) acc.min_val = val;
                if (val > acc.max_val) acc.max_val = val;
            }
        }

        // Emit one result row per group
        for (const auto& group_entry : groups) {
            const auto& group = group_entry.second;
            KeyValuePair result_row;
            result_row.key = group.group_key_int;

            std::ostringstream oss;
            oss << group.group_key_str << ":";

            for (size_t i = 0; i < functions.size(); ++i) {
                if (i > 0) oss << ",";

                const auto& func = functions[i];
                const auto& acc = group.accumulators[i];

                double final_val = 0.0;
                switch (func.type) {
                    case AggregateType::COUNT:
                        final_val = static_cast<double>(acc.count);
                        break;
                    case AggregateType::SUM:
                        final_val = acc.sum;
                        break;
                    case AggregateType::AVG:
                        final_val = (acc.count > 0) ? acc.sum / acc.count : 0.0;
                        break;
                    case AggregateType::MIN:
                        final_val = (acc.count > 0) ? acc.min_val : 0.0;
                        break;
                    case AggregateType::MAX:
                        final_val = (acc.count > 0) ? acc.max_val : 0.0;
                        break;
                }

                if (final_val == std::floor(final_val) &&
                    std::abs(final_val) < 1e15) {
                    oss << static_cast<int64_t>(final_val);
                } else {
                    oss << final_val;
                }
            }

            result_row.value = oss.str();
            result.rows.push_back(result_row);
        }
    }

    result.success = true;

    LOG_INFO("Aggregate: " + std::to_string(child_result.rows.size()) +
             " input rows -> " + std::to_string(result.rows.size()) +
             " output rows");

    return result;
}

// ============================================================================
// SORT OPERATOR
// ============================================================================

/**
 * Execute sort (ORDER BY)
 *
 * ALGORITHM:
 *   1. Get all rows from child
 *   2. Sort using std::sort with custom comparator
 *   3. Comparator compares on sort column (key or value)
 *   4. Direction: ascending or descending
 *
 * COMPARATOR:
 *   For "key" column: numeric comparison (int64_t)
 *   For "value" column: lexicographic comparison (std::string)
 *
 * WHY std::sort:
 *   - O(n log n) average and worst case (introsort)
 *   - In-place (no extra allocation)
 *   - Well-tested and optimized
 *   - Sufficient for in-memory sorting
 *
 * PRODUCTION ALTERNATIVE:
 *   External merge sort for data larger than memory:
 *   1. Sort chunks that fit in memory
 *   2. Write sorted runs to disk
 *   3. Merge sorted runs
 *   PostgreSQL uses this (src/backend/utils/sort/tuplesort.c)
 */
ResultSet Executor::executeSort(const SortPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid sort plan";
        return result;
    }

    const auto& children = plan->getChildren();
    if (children.empty()) {
        result.success = false;
        result.error_message = "Sort has no child operator";
        return result;
    }

    // Step 1: Get all input rows
    ResultSet child_result = execute(children[0]);
    if (!child_result.success) {
        return child_result;
    }

    // Step 2: Copy rows (we need to sort them)
    result.rows = child_result.rows;

    // Step 3: Sort using appropriate comparator
    const std::string& sort_col = plan->getSortColumn();
    bool ascending = plan->isAscending();

    if (sort_col == "key") {
        // Numeric sort on key column
        std::sort(result.rows.begin(), result.rows.end(),
            [ascending](const KeyValuePair& a, const KeyValuePair& b) {
                return ascending ? (a.key < b.key) : (a.key > b.key);
            });
    } else {
        // Lexicographic sort on value column
        std::sort(result.rows.begin(), result.rows.end(),
            [ascending](const KeyValuePair& a, const KeyValuePair& b) {
                return ascending ? (a.value < b.value) : (a.value > b.value);
            });
    }

    result.success = true;

    LOG_INFO("Sort by " + sort_col +
             (ascending ? " ASC" : " DESC") +
             ": " + std::to_string(result.rows.size()) + " rows");

    return result;
}

// ============================================================================
// PROJECTION OPERATOR
// ============================================================================

/**
 * Execute projection (column selection)
 *
 * ALGORITHM:
 *   For each row from child:
 *     Keep only the requested columns
 *
 * IN OUR KEY-VALUE MODEL:
 *   "key"   → keep key, set value to ""
 *   "value" → set key to 0, keep value
 *   "*"     → keep both (pass-through)
 *
 * WHY PROJECTION MATTERS:
 *   In production databases with many columns (10-100+), projection
 *   significantly reduces memory and network transfer. In our simplified
 *   model with only key+value, it's mainly for completeness and to
 *   demonstrate the concept.
 */
ResultSet Executor::executeProjection(const ProjectionPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid projection plan";
        return result;
    }

    const auto& children = plan->getChildren();
    if (children.empty()) {
        result.success = false;
        result.error_message = "Projection has no child operator";
        return result;
    }

    ResultSet child_result = execute(children[0]);
    if (!child_result.success) {
        return child_result;
    }

    const auto& columns = plan->getColumns();

    // Check if "*" is in columns (keep everything)
    bool select_all = false;
    bool select_key = false;
    bool select_value = false;
    for (const auto& col : columns) {
        if (col == "*") { select_all = true; break; }
        if (col == "key") select_key = true;
        if (col == "value") select_value = true;
    }

    if (select_all) {
        // "*" → pass through all data unchanged
        result.rows = child_result.rows;
    } else {
        // Project specific columns
        for (const auto& row : child_result.rows) {
            KeyValuePair projected;
            if (select_key) {
                projected.key = row.key;
            }
            if (select_value) {
                projected.value = row.value;
            }
            result.rows.push_back(projected);
        }
    }

    result.success = true;

    LOG_INFO("Projection: " + std::to_string(result.rows.size()) + " rows");

    return result;
}

// ============================================================================
// LIMIT OPERATOR
// ============================================================================

/**
 * Execute limit (LIMIT clause)
 *
 * ALGORITHM:
 *   1. Execute child to get all rows
 *   2. Truncate to at most N rows
 *
 * PRODUCTION OPTIMIZATION:
 *   In an iterator model, LIMIT would simply stop calling child.next()
 *   after N rows. This is more efficient because the child operator
 *   doesn't produce rows that will be discarded. Our materialized
 *   approach fetches all rows first, then truncates.
 *
 * COMBINING WITH SORT:
 *   "SELECT * FROM users ORDER BY key LIMIT 10" first sorts all rows,
 *   then takes the first 10. A production optimizer would combine these
 *   into a "top-N sort" that only maintains 10 rows during sorting,
 *   reducing memory from O(n) to O(10).
 */
ResultSet Executor::executeLimit(const LimitPlan* plan) {
    ResultSet result;

    if (!plan) {
        result.success = false;
        result.error_message = "Invalid limit plan";
        return result;
    }

    const auto& children = plan->getChildren();
    if (children.empty()) {
        result.success = false;
        result.error_message = "Limit has no child operator";
        return result;
    }

    ResultSet child_result = execute(children[0]);
    if (!child_result.success) {
        return child_result;
    }

    size_t limit = plan->getLimit();
    size_t actual = std::min(limit, child_result.rows.size());

    // Copy only the first 'limit' rows
    result.rows.assign(child_result.rows.begin(),
                       child_result.rows.begin() + actual);
    result.success = true;

    LOG_INFO("Limit " + std::to_string(limit) + ": " +
             std::to_string(child_result.rows.size()) + " -> " +
             std::to_string(result.rows.size()) + " rows");

    return result;
}

} // namespace minidb
// executor: hash aggregate and sort-merge operators
