/**
 * ============================================================================
 * FILE: optimizer.cpp
 * ============================================================================
 * PURPOSE:
 *   Query Optimizer implementation - converts parsed SQL statements into
 *   optimized physical execution plans (plan trees).
 *
 * ARCHITECTURE:
 *   The optimizer builds plan trees from bottom (data access) to top (output):
 *
 *     1. Data Access Layer:  SeqScan or IndexScan
 *     2. Join Layer:         HashJoin or NestedLoopJoin (if JOIN present)
 *     3. Filter Layer:       FilterPlan (if WHERE clause, not absorbed by index)
 *     4. Aggregate Layer:    AggregatePlan (if GROUP BY / aggregate functions)
 *     5. Sort Layer:         SortPlan (if ORDER BY)
 *     6. Projection Layer:   ProjectionPlan (if specific columns selected)
 *     7. Limit Layer:        LimitPlan (if LIMIT clause)
 *
 * OPTIMIZATION STRATEGIES:
 *
 *   1. Index Selection:
 *      When a query has a simple "WHERE key = value" predicate, the optimizer
 *      uses IndexScan instead of SeqScan. This reduces lookup from O(n) to
 *      O(log n). The WHERE clause is "absorbed" into the scan — no separate
 *      Filter operator needed.
 *
 *   2. Predicate Pushdown:
 *      Filters are placed as close to the data source as possible. For joins,
 *      the filter sits just above the scan, before the join, reducing the
 *      number of rows flowing into the join. In our simplified version, we
 *      place the filter above the join (since our filter evaluates on single-
 *      table rows), but the principle is the same.
 *
 *   3. Join Algorithm Selection:
 *      HashJoin is preferred for equi-joins because it has O(n+m) time
 *      complexity vs O(n*m) for NestedLoopJoin. HashJoin requires an
 *      equality condition and O(min(n,m)) memory for the hash table.
 *
 *   4. Cost Estimation:
 *      Simplified cost model using heuristic values. Production databases
 *      (PostgreSQL, MySQL) use table statistics gathered by ANALYZE to
 *      estimate selectivity, cardinality, and I/O costs accurately.
 *
 * PRODUCTION COMPARISON:
 *
 *   PostgreSQL optimizer (src/backend/optimizer/):
 *     - Cost-based with genetic algorithm for join ordering
 *     - Uses pg_statistic for column histograms
 *     - Considers parallel query plans
 *     - ~50,000 lines of optimizer code
 *
 *   Our optimizer:
 *     - Rule-based with simple heuristics
 *     - No statistics needed
 *     - ~200 lines (educational, covers core concepts)
 *
 * ============================================================================
 */

#include "query/optimizer.h"
#include "common/logger.h"

namespace minidb {

// ============================================================================
// MAIN OPTIMIZE ENTRY POINT
// ============================================================================

/**
 * Optimize parsed SQL statement into execution plan
 *
 * This is the main entry point. It dispatches to specialized plan builders
 * based on statement type. SELECT gets the full optimization treatment;
 * INSERT/UPDATE/DELETE are simpler (fewer plan alternatives).
 */
std::shared_ptr<PlanNode> Optimizer::optimize(const ParsedStatement& statement) {
    LOG_INFO("Optimizing query for table: " + statement.table_name);

    switch (statement.type) {
        case StatementType::SELECT:
            // SELECT: Build full plan tree with scan, filter, join, etc.
            // This is where most optimization decisions happen.
            return buildSelectPlan(statement);

        case StatementType::INSERT:
            // INSERT: Direct insert plan (no optimization needed)
            // There is only one way to insert a row: use B+ tree insert.
            return std::make_shared<InsertPlan>(
                statement.table_name,
                statement.insert_key,
                statement.insert_value);

        case StatementType::UPDATE: {
            // UPDATE: Now supports complex WHERE clauses.
            //
            // STRATEGY:
            //   If the WHERE clause is a simple "key = value", we use the
            //   legacy single-key path (direct B+ tree lookup + update).
            //   For complex predicates (key > 10 AND key < 20), we use the
            //   enhanced WHERE-clause-based path that scans and filters.
            //
            // WHY TWO PATHS:
            //   The single-key path is O(log n) — much faster for point updates.
            //   The predicate path is O(n) but handles arbitrary WHERE clauses.
            if (!statement.where_clause.empty()) {
                // Check if this is a simple key = value (can use fast path)
                if (statement.where_clause.predicates.size() == 1 &&
                    statement.where_clause.predicates[0].column == "key" &&
                    statement.where_clause.predicates[0].op == ComparisonOp::EQ &&
                    statement.where_clause.logical_ops.empty()) {
                    // Fast path: single key equality → direct update
                    try {
                        int64_t key = std::stoll(statement.where_clause.predicates[0].value);
                        return std::make_shared<UpdatePlan>(
                            statement.table_name, key, statement.update_value);
                    } catch (...) {
                        // Fall through to WHERE-clause-based path
                    }
                }
                // Complex WHERE clause → predicate-based update
                return std::make_shared<UpdatePlan>(
                    statement.table_name,
                    statement.where_clause,
                    statement.update_value);
            }
            // Legacy fallback: use where_key
            return std::make_shared<UpdatePlan>(
                statement.table_name,
                statement.where_key,
                statement.update_value);
        }

        case StatementType::DELETE: {
            // DELETE: Same strategy as UPDATE — simple key equality uses fast path,
            // complex predicates use the WHERE-clause-based path.
            if (!statement.where_clause.empty()) {
                // Check for simple key = value
                if (statement.where_clause.predicates.size() == 1 &&
                    statement.where_clause.predicates[0].column == "key" &&
                    statement.where_clause.predicates[0].op == ComparisonOp::EQ &&
                    statement.where_clause.logical_ops.empty()) {
                    try {
                        int64_t key = std::stoll(statement.where_clause.predicates[0].value);
                        return std::make_shared<DeletePlan>(
                            statement.table_name, key);
                    } catch (...) {
                        // Fall through
                    }
                }
                // Complex WHERE clause
                return std::make_shared<DeletePlan>(
                    statement.table_name,
                    statement.where_clause);
            }
            // Legacy fallback
            return std::make_shared<DeletePlan>(
                statement.table_name,
                statement.where_key);
        }

        case StatementType::INVALID:
        default:
            LOG_WARN("Cannot optimize invalid statement type");
            return nullptr;
    }
}

// ============================================================================
// SELECT PLAN BUILDER
// ============================================================================

/**
 * Build a complete SELECT plan tree
 *
 * This is the core of the optimizer. It constructs a tree of physical
 * operators that, when executed bottom-up, produce the query result.
 *
 * PLAN TREE CONSTRUCTION (bottom to top):
 *
 *   Step 1: Create base scan (SeqScan or IndexScan)
 *   Step 2: If JOIN → wrap scans with join operator
 *   Step 3: If WHERE (not absorbed) → wrap with FilterPlan
 *   Step 4: If aggregates → wrap with AggregatePlan
 *   Step 5: If ORDER BY → wrap with SortPlan
 *   Step 6: If specific columns → wrap with ProjectionPlan
 *   Step 7: If LIMIT → wrap with LimitPlan
 *
 * EXAMPLE: SELECT * FROM users WHERE key > 10 ORDER BY key DESC LIMIT 5
 *
 *   LimitPlan(5)                    ← Step 7: Cap at 5 rows
 *      |
 *   SortPlan("key", DESC)          ← Step 5: Sort descending
 *      |
 *   FilterPlan(key > 10)           ← Step 3: Filter rows
 *      |
 *   SeqScanPlan("users")           ← Step 1: Read all rows
 *
 * EXAMPLE: SELECT COUNT(*) FROM users JOIN orders ON users.key = orders.key
 *
 *   AggregatePlan([COUNT(*)])       ← Step 4: Count rows
 *      |
 *   HashJoinPlan("key", "key")     ← Step 2: Join tables
 *      /              \
 *   SeqScan("users")  SeqScan("orders")  ← Step 1: Read tables
 */
std::shared_ptr<PlanNode> Optimizer::buildSelectPlan(
    const ParsedStatement& statement) {

    // ====================================================================
    // Step 1: Create base scan plan
    // ====================================================================
    // Choose between IndexScan and SeqScan based on WHERE clause.
    // If IndexScan is chosen, the simple equality predicate is "absorbed"
    // into the scan — no separate Filter needed for that predicate.

    auto [scan_plan, filter_absorbed] = chooseScanMethod(statement);
    std::shared_ptr<PlanNode> current = scan_plan;

    // ====================================================================
    // Step 2: Handle JOIN (if present)
    // ====================================================================
    // If the query has a JOIN clause, we need to create a join operator
    // with two scan children (left = primary table, right = join table).
    //
    // The current scan becomes the left child, and we create a new
    // SeqScan for the right (joined) table.

    if (statement.has_join) {
        current = buildJoinPlan(statement, current);
    }

    // ====================================================================
    // Step 3: Apply WHERE clause filter (if not absorbed by IndexScan)
    // ====================================================================
    // If the WHERE clause was NOT fully handled by IndexScan (i.e., it's
    // a complex predicate like key > 10 or value = 'Alice'), we add a
    // FilterPlan operator to evaluate predicates row-by-row.
    //
    // PREDICATE PUSHDOWN NOTE:
    //   Ideally, we would push predicates below the join (filter each
    //   table separately before joining). Our simplified version places
    //   the filter above the join. This still produces correct results,
    //   just processes more rows through the join. Production databases
    //   decompose predicates and push applicable ones to each scan.

    if (!filter_absorbed && !statement.where_clause.empty()) {
        auto filter = std::make_shared<FilterPlan>(statement.where_clause);
        filter->addChild(current);
        current = filter;
    }

    // ====================================================================
    // Step 4: Apply aggregation (if aggregate functions present)
    // ====================================================================
    // Aggregation computes summary values (COUNT, SUM, AVG, MIN, MAX)
    // over groups of rows. If GROUP BY is specified, rows are grouped
    // by the group column before aggregation.
    //
    // WHY AFTER FILTER:
    //   We want to aggregate only the rows that pass the WHERE clause.
    //   "SELECT COUNT(*) FROM users WHERE key > 10" should count only
    //   rows with key > 10.

    if (!statement.aggregates.empty()) {
        auto agg = std::make_shared<AggregatePlan>(
            statement.aggregates, statement.group_by_column);
        agg->addChild(current);
        current = agg;
    }

    // ====================================================================
    // Step 5: Apply sorting (if ORDER BY present)
    // ====================================================================
    // Sorting is a blocking operator — it must read all input rows,
    // sort them in memory, then output them in order.
    //
    // WHY AFTER AGGREGATE:
    //   If we have GROUP BY + ORDER BY, we sort the aggregated groups,
    //   not the raw rows. This is both correct and more efficient
    //   (fewer rows to sort).

    if (!statement.order_by_column.empty()) {
        auto sort = std::make_shared<SortPlan>(
            statement.order_by_column, statement.order_ascending);
        sort->addChild(current);
        current = sort;
    }

    // ====================================================================
    // Step 6: Apply projection (if specific columns requested)
    // ====================================================================
    // Projection removes unwanted columns from the output. In our
    // simplified key-value model, this is limited to "key", "value",
    // or both ("*"). Production databases with full schemas benefit
    // much more from projection (fewer columns = less memory/network).
    //
    // We skip projection for "*" (all columns) and for aggregate queries
    // (aggregates produce their own output format).

    if (!statement.select_columns.empty() &&
        statement.select_columns[0] != "*" &&
        statement.aggregates.empty()) {
        auto project = std::make_shared<ProjectionPlan>(statement.select_columns);
        project->addChild(current);
        current = project;
    }

    // ====================================================================
    // Step 7: Apply LIMIT (if present)
    // ====================================================================
    // LIMIT caps the number of output rows. It's always the last
    // operator in the plan tree because it applies to the final result.
    //
    // PRODUCTION OPTIMIZATION:
    //   PostgreSQL's optimizer can push LIMIT information down to Sort
    //   to enable "top-N sort" — keeping only the top N rows during
    //   sorting instead of sorting everything. This reduces memory
    //   usage from O(total_rows) to O(N).

    if (statement.limit_count > 0) {
        auto limit = std::make_shared<LimitPlan>(statement.limit_count);
        limit->addChild(current);
        current = limit;
    }

    return current;
}

// ============================================================================
// SCAN METHOD SELECTION
// ============================================================================

/**
 * Choose between IndexScan and SeqScan
 *
 * DECISION TREE:
 *
 *   Has WHERE clause?
 *     No  → SeqScan (must read everything)
 *     Yes → Is it a single "key = value" equality?
 *       Yes → IndexScan (O(log n), filter absorbed)
 *       No  → SeqScan (complex predicate needs row-by-row evaluation)
 *
 * WHY ONLY KEY EQUALITY FOR INDEX:
 *   Our B+ Tree's search() method only supports exact key lookup.
 *   For range queries (key > 10), we would need rangeScan() which
 *   the optimizer could use in the future. For now, any predicate
 *   other than "key = value" requires SeqScan + Filter.
 *
 * RETURNS:
 *   pair<scan_plan, filter_absorbed>
 *   - filter_absorbed = true means the WHERE clause is fully handled
 *     by IndexScan, so no FilterPlan is needed above it.
 */
std::pair<std::shared_ptr<PlanNode>, bool> Optimizer::chooseScanMethod(
    const ParsedStatement& statement) {

    // Check if WHERE clause is a simple key = value equality
    if (!statement.where_clause.empty() &&
        statement.where_clause.predicates.size() == 1 &&
        statement.where_clause.predicates[0].column == "key" &&
        statement.where_clause.predicates[0].op == ComparisonOp::EQ &&
        statement.where_clause.logical_ops.empty() &&
        !statement.has_join) {
        // Single key equality → IndexScan
        // The IndexScan directly looks up the key in the B+ Tree.
        // No need for a separate Filter operator.
        try {
            int64_t key = std::stoll(statement.where_clause.predicates[0].value);
            auto plan = std::make_shared<IndexScanPlan>(statement.table_name, key);
            LOG_INFO("Chose IndexScan for key = " + std::to_string(key));
            return {plan, true};  // filter absorbed
        } catch (...) {
            // If we can't parse the value as int, fall through to SeqScan
        }
    }

    // Fallback to SeqScan for all other cases:
    // - No WHERE clause
    // - Range predicates (key > 10)
    // - Value column predicates (value = 'Alice')
    // - Multiple predicates (key > 10 AND key < 100)
    // - JOIN queries (need all rows for join)
    auto plan = std::make_shared<SeqScanPlan>(statement.table_name);
    LOG_INFO("Chose SeqScan for table: " + statement.table_name);
    return {plan, false};  // filter NOT absorbed
}

// ============================================================================
// JOIN PLAN BUILDER
// ============================================================================

/**
 * Build join plan with appropriate algorithm
 *
 * ALGORITHM SELECTION:
 *   We default to HashJoin for equi-joins because it's O(n+m) time
 *   complexity vs O(n*m) for NestedLoopJoin. HashJoin is the preferred
 *   algorithm in most production databases for equi-joins.
 *
 * PLAN STRUCTURE:
 *   HashJoinPlan (or NestedLoopJoinPlan)
 *      /              \
 *   left_scan       SeqScanPlan(join_table)
 *
 * BUILD vs PROBE SIDE:
 *   In a real optimizer, we would choose the smaller table as the build
 *   side (hash table) and the larger as the probe side. Without statistics,
 *   we use the left (primary) table as the build side by convention.
 *   The executor can swap sides if needed.
 */
std::shared_ptr<PlanNode> Optimizer::buildJoinPlan(
    const ParsedStatement& statement,
    std::shared_ptr<PlanNode> left_scan) {

    // Create scan for the right (joined) table
    auto right_scan = std::make_shared<SeqScanPlan>(statement.join_table);

    // Choose join algorithm: HashJoin for equi-joins (our only join type)
    //
    // WHY HASH JOIN:
    //   Our ON clause is always an equality (t1.col = t2.col).
    //   HashJoin is ideal for equi-joins: build a hash table on one side,
    //   probe with the other. O(n+m) time, O(min(n,m)) memory.
    //
    //   If we supported non-equi joins (ON t1.key > t2.key), we would
    //   need NestedLoopJoin because you can't hash an inequality.

    auto join = std::make_shared<HashJoinPlan>(
        statement.join_left_column, statement.join_right_column);
    join->addChild(left_scan);   // First child = left (build) side
    join->addChild(right_scan);  // Second child = right (probe) side

    LOG_INFO("Built HashJoin on " + statement.join_left_column +
             " = " + statement.join_right_column);

    return join;
}

// ============================================================================
// COST ESTIMATION
// ============================================================================

/**
 * Estimate execution cost of a plan node
 *
 * This is a simplified cost model using heuristic values. The cost
 * roughly represents the relative expense of executing each operator.
 *
 * COST MODEL:
 *
 *   SeqScan:         100.0 (high — must read entire table)
 *   IndexScan:         1.0 (low — only traverse B+ tree path)
 *   Filter:           child_cost (pass-through, trivial per-row cost)
 *   NestedLoopJoin:   left * right (quadratic — O(n*m))
 *   HashJoin:         left + right (linear — O(n+m))
 *   Aggregate:        child_cost + 10.0 (hash table overhead)
 *   Sort:             child_cost * 1.5 (n log n sorting overhead)
 *   Projection:       child_cost (trivial column selection)
 *   Limit:            min(child_cost, limit_value)
 *   Insert/Update/Delete: 5.0 (single B+ tree operation)
 *
 * WHY SIMPLIFIED:
 *   Without table statistics (row count, page count, index height),
 *   we can't compute accurate costs. The heuristic values still allow
 *   the optimizer to make correct relative comparisons (e.g., IndexScan
 *   is always cheaper than SeqScan for point queries).
 *
 * PRODUCTION IMPROVEMENT:
 *   Add an ANALYZE command that computes table statistics, then use:
 *     SeqScan cost = pages * PAGE_READ_COST + rows * CPU_TUPLE_COST
 *     IndexScan cost = height * PAGE_READ_COST + selectivity * rows * CPU_TUPLE_COST
 *     HashJoin cost = build_rows * HASH_INSERT_COST + probe_rows * HASH_LOOKUP_COST
 */
double Optimizer::estimateCost(const PlanNode* plan) {
    if (!plan) return 0.0;

    switch (plan->getType()) {
        case PlanType::SEQ_SCAN:
            // Full table scan: most expensive scan method
            // In reality: num_pages * PAGE_IO_COST + num_rows * CPU_COST
            return 100.0;

        case PlanType::INDEX_SCAN:
            // B+ Tree point lookup: very cheap
            // In reality: tree_height * PAGE_IO_COST ≈ 3-4 page reads
            return 1.0;

        case PlanType::INSERT:
        case PlanType::UPDATE:
        case PlanType::DELETE_OP:
            // Single-row modification via B+ Tree
            return 5.0;

        case PlanType::FILTER: {
            // Filter cost = child cost (we process every child row)
            // The per-row predicate evaluation cost is negligible
            const auto& children = plan->getChildren();
            if (!children.empty()) {
                return estimateCost(children[0].get());
            }
            return 100.0;
        }

        case PlanType::PROJECT: {
            // Projection: trivial per-row cost (just column selection)
            const auto& children = plan->getChildren();
            if (!children.empty()) {
                return estimateCost(children[0].get());
            }
            return 100.0;
        }

        case PlanType::NESTED_LOOP_JOIN: {
            // Nested loop: O(n*m) — product of children costs
            const auto& children = plan->getChildren();
            if (children.size() >= 2) {
                double left = estimateCost(children[0].get());
                double right = estimateCost(children[1].get());
                return left * right;
            }
            return 10000.0;
        }

        case PlanType::HASH_JOIN: {
            // Hash join: O(n+m) — sum of children costs
            const auto& children = plan->getChildren();
            if (children.size() >= 2) {
                double left = estimateCost(children[0].get());
                double right = estimateCost(children[1].get());
                return left + right + 10.0;  // +10 for hash table overhead
            }
            return 210.0;
        }

        case PlanType::AGGREGATE: {
            // Aggregate: child cost + grouping overhead
            const auto& children = plan->getChildren();
            double child_cost = children.empty() ? 100.0
                                                 : estimateCost(children[0].get());
            return child_cost + 10.0;
        }

        case PlanType::SORT: {
            // Sort: child cost * 1.5 (accounts for n log n sorting)
            const auto& children = plan->getChildren();
            double child_cost = children.empty() ? 100.0
                                                 : estimateCost(children[0].get());
            return child_cost * 1.5;
        }

        case PlanType::LIMIT: {
            // Limit: can reduce effective cost
            const auto& children = plan->getChildren();
            double child_cost = children.empty() ? 100.0
                                                 : estimateCost(children[0].get());
            return child_cost;  // Cost is child cost (limit just caps output)
        }

        default:
            return 100.0;
    }
}

} // namespace minidb
