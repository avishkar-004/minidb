/**
 * ============================================================================
 * FILE: optimizer.h
 * ============================================================================
 * PURPOSE:
 *   Query Optimizer - Chooses the best execution plan for a SQL query.
 *   Converts parsed SQL statements into optimized physical query plans.
 *
 * WHAT YOU'LL LEARN:
 *   - Query optimization principles
 *   - Cost-based optimization
 *   - Access method selection (SeqScan vs IndexScan)
 *   - Query plan generation
 *   - Trade-offs in optimization complexity
 *
 * KEY CONCEPTS:
 *
 * 1. QUERY OPTIMIZATION:
 *    Problem: Many ways to execute same query
 *    Goal: Choose fastest execution plan
 *
 *    EXAMPLE: SELECT * FROM users WHERE key = 42
 *
 *    Option 1: Sequential Scan
 *      - Read all rows
 *      - Filter key = 42
 *      - Cost: O(n) - read entire table
 *
 *    Option 2: Index Scan
 *      - Use B+ Tree to find key = 42
 *      - Cost: O(log n) - much faster!
 *
 *    Optimizer picks Option 2 (IndexScan)
 *
 * 2. COST-BASED OPTIMIZATION:
 *    Estimate cost of each plan, choose lowest cost
 *
 *    COST MODEL:
 *      Cost = (# disk I/Os) + CPU_FACTOR * (# tuples processed)
 *
 *    EXAMPLE COSTS:
 *      SeqScan on 1M row table:
 *        - I/O: 1000 pages * 10ms = 10 seconds
 *        - CPU: 1M tuples * 0.001ms = 1 second
 *        - Total: ~11 seconds
 *
 *      IndexScan for single row:
 *        - I/O: 4 pages * 10ms = 40ms
 *        - CPU: 1 tuple * 0.001ms = 0.001ms
 *        - Total: ~0.04 seconds
 *
 *      IndexScan is 275x faster!
 *
 * 3. OPTIMIZATION PHASES:
 *
 *    Phase 1: Parse SQL → AST
 *      "SELECT * FROM users WHERE key = 42"
 *        ↓
 *      ParsedStatement{type=SELECT, table="users", where_key=42}
 *
 *    Phase 2: Generate Logical Plans
 *      - SeqScan(users) + Filter(key=42)
 *      - IndexScan(users, key=42)
 *
 *    Phase 3: Estimate Costs
 *      - SeqScan: 11 seconds
 *      - IndexScan: 0.04 seconds
 *
 *    Phase 4: Choose Best Plan
 *      - IndexScan wins!
 *
 * 4. OPTIMIZATION STRATEGIES:
 *
 *    Simple (Our Approach):
 *      - Rule-based: If WHERE key=value, use IndexScan
 *      - Fast, predictable
 *      - Good for simple queries
 *
 *    Advanced (Production):
 *      - Enumerate all possible plans
 *      - Estimate cost of each
 *      - Use dynamic programming
 *      - Handle joins, subqueries, aggregates
 *
 * DESIGN DECISIONS:
 *
 * 1. Why Simple Optimizer:
 *    ✓ Easy to understand
 *    ✓ Fast optimization (milliseconds)
 *    ✓ Good for key-value queries
 *    ✓ Sufficient for learning
 *    ✗ Limited to simple queries
 *    ✗ Can't optimize complex queries
 *
 * 2. Rule-Based vs Cost-Based:
 *    Rule-Based: "Always use index for equality"
 *      ✓ Fast, deterministic
 *      ✗ May miss better plans
 *
 *    Cost-Based: Estimate all options, choose best
 *      ✓ Usually finds optimal plan
 *      ✗ Slower optimization
 *      ✗ Depends on accurate statistics
 *
 *    Our approach: Hybrid (simple rules + basic cost estimation)
 *
 * PRODUCTION DATABASE COMPARISON:
 *
 * PostgreSQL:
 *   - Optimizer: src/backend/optimizer/
 *   - Genetic algorithm for join ordering
 *   - Cost-based with statistics
 *   - Handles 10+ way joins
 *
 * MySQL:
 *   - Optimizer: sql/sql_optimizer.cc
 *   - Cost-based with heuristics
 *   - Index selection algorithms
 *   - EXPLAIN ANALYZE shows actual costs
 *
 * SQLite:
 *   - Simple optimizer (low overhead)
 *   - Uses ANALYZE for statistics
 *   - Good for embedded use cases
 *
 * ============================================================================
 */

#pragma once

#include "query/parser.h"
#include "query/plan.h"
#include <memory>
#include <utility>

namespace minidb {

// ============================================================================
// QUERY OPTIMIZER
// ============================================================================

/**
 * Query Optimizer - Converts parsed SQL to optimized execution plan
 *
 * RESPONSIBILITY:
 *   Input: ParsedStatement (from Parser)
 *   Output: Optimized PlanNode tree (for Executor)
 *
 * OPTIMIZATION GOAL:
 *   Minimize execution time by choosing:
 *     - Best access method (SeqScan vs IndexScan)
 *     - Best join algorithm (future)
 *     - Best operator order (future)
 *
 * CURRENT CAPABILITIES:
 *   ✓ Choose SeqScan vs IndexScan
 *   ✓ Generate plans for SELECT, INSERT, UPDATE, DELETE
 *   ✓ Basic cost estimation
 *
 * FUTURE EXTENSIONS:
 *   - Join optimization (hash join, merge join, nested loop)
 *   - Index selection for multiple indexes
 *   - Predicate pushdown
 *   - Subquery optimization
 *   - Materialization vs pipelining
 *
 * EXAMPLE USAGE:
 *
 *   // Parse SQL
 *   Parser parser;
 *   auto stmt = parser.parse("SELECT * FROM users WHERE key = 42");
 *
 *   // Optimize
 *   Optimizer optimizer;
 *   auto plan = optimizer.optimize(stmt);
 *
 *   // Result: IndexScanPlan("users", 42)
 *   assert(plan->getType() == PlanType::INDEX_SCAN);
 *
 * THREAD SAFETY:
 *   - Stateless (no member variables)
 *   - Safe to use from multiple threads
 *   - Each optimize() call is independent
 */
class Optimizer {
public:
    /**
     * Default constructor
     * Optimizer is stateless - no initialization needed
     */
    Optimizer() = default;

    /**
     * Optimize a parsed SQL statement into an execution plan
     *
     * PARAMETERS:
     *   statement: Parsed SQL statement from Parser
     *
     * RETURNS:
     *   Optimized query plan (tree of PlanNode operators)
     *
     * ALGORITHM:
     *   1. Determine statement type (SELECT/INSERT/UPDATE/DELETE)
     *   2. For SELECT: Build full plan tree with scan, filter, join,
     *      aggregate, sort, projection, and limit operators
     *   3. For INSERT/UPDATE/DELETE: Generate modification plan
     *   4. Return optimized plan
     *
     * PLAN CONSTRUCTION ORDER (bottom to top):
     *   The optimizer builds a plan tree following this layered approach:
     *
     *   Layer 1 (Data Access):
     *     - SeqScan or IndexScan for each table
     *
     *   Layer 2 (Join — if applicable):
     *     - Choose NestedLoopJoin or HashJoin based on heuristics
     *     - Smaller table as build side for HashJoin
     *
     *   Layer 3 (Filter — WHERE clause):
     *     - Predicate pushdown: apply filters as close to data as possible
     *     - For simple key equality, use IndexScan (filter absorbed into scan)
     *
     *   Layer 4 (Aggregate — GROUP BY + aggregate functions):
     *     - Applied after filtering
     *
     *   Layer 5 (Sort — ORDER BY):
     *     - Applied after aggregation
     *
     *   Layer 6 (Projection — column selection):
     *     - Applied after sort
     *
     *   Layer 7 (Limit — LIMIT clause):
     *     - Applied last (caps output rows)
     *
     * EXAMPLES:
     *
     *   // Example 1: Point query → IndexScan (filter absorbed)
     *   "SELECT * FROM users WHERE key = 42"
     *   → IndexScanPlan("users", 42)
     *
     *   // Example 2: Range query with sort
     *   "SELECT * FROM users WHERE key > 10 ORDER BY key DESC"
     *   → SortPlan("key", DESC)
     *       → FilterPlan(key > 10)
     *           → SeqScanPlan("users")
     *
     *   // Example 3: Join with filter
     *   "SELECT * FROM users JOIN orders ON users.key = orders.key WHERE key > 10"
     *   → FilterPlan(key > 10)
     *       → HashJoinPlan("key", "key")
     *           → SeqScanPlan("users")
     *           → SeqScanPlan("orders")
     *
     *   // Example 4: Aggregate with group by
     *   "SELECT COUNT(*), SUM(key) FROM users GROUP BY value"
     *   → AggregatePlan([COUNT(*), SUM(key)], group_by="value")
     *       → SeqScanPlan("users")
     *
     *   // Example 5: UPDATE with complex WHERE
     *   "UPDATE users SET value = 'new' WHERE key > 5 AND key < 20"
     *   → UpdatePlan("users", {key>5 AND key<20}, "new")
     *
     * OPTIMIZATION STRATEGIES:
     *
     *   1. Index Selection:
     *      - Single key equality on "key" column → IndexScan
     *      - Everything else → SeqScan + Filter
     *      - This avoids full table scan when possible
     *
     *   2. Join Algorithm Selection:
     *      - Equi-join (ON a.key = b.key) → HashJoin (O(n+m))
     *      - Non-equi-join or very small tables → NestedLoopJoin
     *      - HashJoin is preferred for most cases (linear time)
     *
     *   3. Predicate Pushdown:
     *      - Filter rows as early as possible in the plan tree
     *      - Reduces data volume flowing through upper operators
     *      - For simple key=value: absorbed into IndexScan (no Filter needed)
     *
     *   4. Cost Estimation:
     *      - SeqScan: proportional to table size (pages * I/O_cost)
     *      - IndexScan: proportional to tree height (log n * I/O_cost)
     *      - HashJoin: O(n+m) vs NestedLoopJoin O(n*m)
     *      - Filter/Sort/Aggregate: proportional to input size
     *
     * TIME COMPLEXITY: O(1) for our rule-based approach
     *   Production optimizers with join enumeration: O(2^n) for n tables
     */
    std::shared_ptr<PlanNode> optimize(const ParsedStatement& statement);

private:
    // ========================================================================
    // PLAN CONSTRUCTION HELPERS
    // ========================================================================

    /**
     * Build a complete SELECT plan tree
     *
     * Constructs the plan tree from bottom (data access) to top (output).
     * Each layer wraps the previous one as a child node.
     *
     * ALGORITHM:
     *   1. Create base scan plan (SeqScan or IndexScan)
     *   2. If JOIN: create join plan with two scan children
     *   3. If WHERE: wrap with FilterPlan (unless absorbed into IndexScan)
     *   4. If aggregates: wrap with AggregatePlan
     *   5. If ORDER BY: wrap with SortPlan
     *   6. If specific columns: wrap with ProjectionPlan
     *   7. If LIMIT: wrap with LimitPlan
     *   8. Return root of plan tree
     */
    std::shared_ptr<PlanNode> buildSelectPlan(const ParsedStatement& statement);

    /**
     * Choose between sequential scan and index scan
     *
     * DECISION CRITERIA:
     *   - Single equality predicate on "key" column → IndexScan
     *   - All other cases → SeqScan (with Filter applied later)
     *
     * WHY THIS HEURISTIC:
     *   Our B+ Tree is indexed on the "key" column. IndexScan can only
     *   find rows by exact key match. For range queries (key > 10),
     *   we use SeqScan + Filter because our simple IndexScan only
     *   supports point lookups.
     *
     * RETURNS:
     *   {scan_plan, filter_absorbed}
     *   - scan_plan: The chosen scan operator
     *   - filter_absorbed: true if the WHERE clause was fully handled by
     *     IndexScan (so no additional Filter is needed)
     *
     * COST ESTIMATION:
     *   SeqScan cost = estimated_pages * PAGE_READ_COST
     *   IndexScan cost = TREE_HEIGHT * PAGE_READ_COST
     *   IndexScan is ~250x faster for point queries on large tables
     */
    std::pair<std::shared_ptr<PlanNode>, bool> chooseScanMethod(
        const ParsedStatement& statement);

    /**
     * Choose join algorithm based on heuristics
     *
     * DECISION:
     *   - Equi-join on "key" column → HashJoin (preferred, O(n+m))
     *   - Fallback → NestedLoopJoin (O(n*m) but always works)
     *
     * WHY HASH JOIN FOR EQUI-JOINS:
     *   Hash join builds a hash table on one side and probes with the other.
     *   This gives O(n+m) time complexity vs O(n*m) for nested loop.
     *   For 1000 rows each: Hash ~2000 ops vs Nested Loop ~1,000,000 ops.
     *
     * PARAMETERS:
     *   statement: Contains join table, left/right columns
     *   left_scan: Scan plan for the left (primary) table
     *
     * RETURNS:
     *   Join plan node with both scans as children
     */
    std::shared_ptr<PlanNode> buildJoinPlan(
        const ParsedStatement& statement,
        std::shared_ptr<PlanNode> left_scan);

    /**
     * Estimate cost of a plan node
     *
     * COST MODEL:
     *   Cost = I/O_cost + CPU_FACTOR * tuples_processed
     *
     *   OPERATOR COSTS:
     *     SeqScan:        100.0 (read entire table, high I/O)
     *     IndexScan:        1.0 (traverse B+ Tree, minimal I/O)
     *     Filter:          child_cost * selectivity_factor
     *     NestedLoopJoin:  left_cost * right_cost (quadratic)
     *     HashJoin:        left_cost + right_cost (linear)
     *     Aggregate:       child_cost + grouping_overhead
     *     Sort:            child_cost * log(child_cost)
     *     Projection:      child_cost (trivial per-row)
     *     Limit:           min(child_cost, limit)
     *
     * NOTE: These are simplified heuristic costs, not real I/O measurements.
     *   Production databases use table statistics (ANALYZE) for accurate costs.
     */
    double estimateCost(const PlanNode* plan);
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * QUERY OPTIMIZATION CONCEPTS:
 *
 * 1. LOGICAL vs PHYSICAL PLANS:
 *
 *    Logical Plan:
 *      - What to do (SELECT, JOIN, FILTER)
 *      - Independent of execution method
 *      - Example: "Get users where age > 18"
 *
 *    Physical Plan:
 *      - How to do it (IndexScan, HashJoin)
 *      - Specific algorithms and access methods
 *      - Example: "IndexScan on age_idx, Filter age > 18"
 *
 *    Our optimizer generates physical plans directly
 *    Production systems often use separate logical/physical layers
 *
 * 2. JOIN OPTIMIZATION (Future):
 *
 *    Problem: N-table join has N! possible orders
 *      3 tables: 6 orderings
 *      5 tables: 120 orderings
 *      10 tables: 3.6 million orderings!
 *
 *    Solution: Dynamic Programming
 *      - Build optimal plans bottom-up
 *      - Prune expensive partial plans
 *      - O(2^N) instead of O(N!)
 *
 *    Heuristics:
 *      - Push predicates down (filter early)
 *      - Join small tables first
 *      - Use indexes when available
 *
 * 3. STATISTICS FOR OPTIMIZATION:
 *
 *    Table Statistics:
 *      - Number of rows (cardinality)
 *      - Number of pages
 *      - Average row size
 *
 *    Column Statistics:
 *      - Number of distinct values (NDV)
 *      - Min/max values
 *      - Histogram (data distribution)
 *      - Null percentage
 *
 *    Index Statistics:
 *      - Tree height
 *      - Number of leaf pages
 *      - Clustering factor
 *
 * 4. ADAPTIVE OPTIMIZATION:
 *
 *    Problem: Estimates may be wrong
 *    Solution: Re-optimize during execution
 *
 *    Techniques:
 *      - Mid-query replanning
 *      - Switch join algorithms dynamically
 *      - Learn from past executions
 *      - Update statistics incrementally
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: Why is query optimization important?
 * A: Same query can execute in milliseconds or hours depending on plan.
 *    Example: IndexScan vs SeqScan can be 1000x difference.
 *
 * Q: Rule-based vs cost-based optimization?
 * A: Rule-based: Simple rules, fast, may miss optimal plan.
 *    Cost-based: Estimate all options, usually finds best, requires stats.
 *
 * Q: How to optimize multi-way joins?
 * A: Dynamic programming (System R algorithm), greedy heuristics,
 *    or genetic algorithms. Push predicates down, join small tables first.
 *
 * Q: What if statistics are outdated?
 * A: Wrong estimates → suboptimal plans. Solutions: Regular ANALYZE,
 *    adaptive optimization, histogram maintenance.
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 16: Query Optimization
 *   - "Access Path Selection in a Relational Database" (System R paper)
 *   - PostgreSQL optimizer: src/backend/optimizer/path/
 *   - Andy Pavlo's optimizer lectures (CMU 15-445)
 */

} // namespace minidb
// refactor: extracted predicate eval into standalone helper
