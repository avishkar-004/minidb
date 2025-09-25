/**
 * ============================================================================
 * FILE: executor.h
 * ============================================================================
 * PURPOSE:
 *   Query Executor - Executes physical query plans and returns results.
 *   Runs the plan chosen by the optimizer using materialized execution.
 *
 * WHAT YOU'LL LEARN:
 *   - Query execution principles
 *   - Materialized execution model
 *   - Filter (WHERE) execution with complex predicates
 *   - Nested loop join and hash join algorithms
 *   - Aggregation (COUNT, SUM, AVG, MIN, MAX) with GROUP BY
 *   - Sort (ORDER BY) using std::sort
 *   - Projection (SELECT columns)
 *   - Limit (LIMIT clause)
 *   - UPDATE/DELETE with WHERE clause predicates
 *   - Multi-table support for JOIN queries
 *
 * KEY CONCEPTS:
 *
 * 1. QUERY EXECUTION PIPELINE:
 *    SQL -> Parser -> Optimizer -> EXECUTOR -> Results
 *
 *    EXAMPLE FLOW:
 *      SQL: "SELECT * FROM users WHERE key > 10 ORDER BY key DESC LIMIT 5"
 *        | Parser
 *      ParsedStatement{type=SELECT, where={key>10}, order_by=key, desc, limit=5}
 *        | Optimizer
 *      LimitPlan(5) -> SortPlan(key, DESC) -> FilterPlan(key>10) -> SeqScan(users)
 *        | Executor (THIS FILE)
 *      ResultSet{rows=[{20,"Bob"},{15,"Eve"},{12,"Dan"},{11,"Carol"}], success=true}
 *
 * 2. MATERIALIZED EXECUTION:
 *    Our executor materializes intermediate results (stores all rows in memory
 *    between operators). This is simpler than iterator/Volcano-style execution
 *    but uses more memory for large result sets.
 *
 *    ALGORITHM:
 *      1. Execute child operator(s) → get all child rows
 *      2. Apply this operator's logic to child rows
 *      3. Return result rows
 *
 *    WHY MATERIALIZED:
 *      - Simpler to implement and understand
 *      - No complex iterator state management
 *      - Fine for educational/moderate-size data
 *
 *    PRODUCTION ALTERNATIVE (Iterator Model):
 *      - init/next/close interface per operator
 *      - Rows streamed one at a time
 *      - Lower memory, better for large datasets
 *      - Used by PostgreSQL, MySQL, most production databases
 *
 * 3. OPERATOR EXECUTION:
 *    Each operator type has its own execution function:
 *
 *    Data Access:
 *      executeSeqScan()     - Read all rows from table
 *      executeIndexScan()   - Lookup specific row by key
 *
 *    Data Modification:
 *      executeInsert()      - Add new row
 *      executeUpdate()      - Modify rows matching WHERE clause
 *      executeDelete()      - Remove rows matching WHERE clause
 *
 *    Query Processing:
 *      executeFilter()          - Apply WHERE predicates
 *      executeNestedLoopJoin()  - Join via nested loops O(n*m)
 *      executeHashJoin()        - Join via hash table O(n+m)
 *      executeAggregate()       - GROUP BY + aggregate functions
 *      executeSort()            - ORDER BY using std::sort
 *      executeProjection()      - Select specific columns
 *      executeLimit()           - Cap output rows
 *
 * DESIGN DECISIONS:
 *
 * 1. Multi-Table Support:
 *    The executor now supports multiple tables (via table map) to enable
 *    JOIN queries. Each table is identified by name and looked up when
 *    the corresponding scan operator executes.
 *
 * 2. Recursive Execution:
 *    Operators call execute() recursively on their children. This naturally
 *    handles the plan tree structure: leaf operators (scans) produce data,
 *    intermediate operators (filter, join) transform it, root operator
 *    returns the final result.
 *
 * PRODUCTION DATABASE COMPARISON:
 *
 * PostgreSQL:
 *   - Executor: src/backend/executor/
 *   - Iterator model with ExecInitNode, ExecProcNode, ExecEndNode
 *   - Supports parallel execution of scans, hash joins, aggregates
 *   - TupleTableSlot for row passing between operators
 *
 * MySQL:
 *   - Executor: sql/sql_executor.cc
 *   - Iterator model (refactored in 8.0)
 *   - Hash join added in 8.0.18 (previously only nested loop)
 *
 * ============================================================================
 */

#pragma once

#include "query/plan.h"
#include "storage/table.h"
#include <memory>
#include <vector>
#include <unordered_map>
#include <string>

namespace minidb {

// ============================================================================
// RESULT SET
// ============================================================================

/**
 * ResultSet - Query execution results
 *
 * PURPOSE:
 *   Encapsulates both data and metadata from query execution.
 *   Returned by executor for all query types.
 *
 * USAGE:
 *   - SELECT queries: rows contains matching rows
 *   - Aggregate queries: rows contains aggregate results
 *   - INSERT/UPDATE/DELETE: rows_affected shows count
 *   - All queries: success indicates execution outcome
 *
 * EXAMPLE 1: SELECT with filter
 *   Query: SELECT * FROM users WHERE key > 10
 *   Result: {
 *     rows = [{15, "Eve"}, {20, "Bob"}, {42, "Alice"}],
 *     rows_affected = 0,
 *     success = true,
 *     error_message = ""
 *   }
 *
 * EXAMPLE 2: Aggregate query
 *   Query: SELECT COUNT(*), SUM(key) FROM users
 *   Result: {
 *     rows = [{3, "8"}],  // count=3, sum=8 encoded in key/value
 *     rows_affected = 0,
 *     success = true
 *   }
 *
 * EXAMPLE 3: UPDATE with WHERE clause
 *   Query: UPDATE users SET value = 'new' WHERE key > 10
 *   Result: {
 *     rows = [],
 *     rows_affected = 3,
 *     success = true
 *   }
 */
struct ResultSet {
    /**
     * Query result rows (for SELECT)
     *
     * CONTENT:
     *   - SELECT: Matching rows after all operators applied
     *   - Aggregate: One row per group (or one total row)
     *   - INSERT/UPDATE/DELETE: Empty
     */
    std::vector<KeyValuePair> rows;

    /**
     * Number of rows affected (for INSERT/UPDATE/DELETE)
     */
    size_t rows_affected;

    /**
     * Execution success flag
     */
    bool success;

    /**
     * Error message (if success = false)
     */
    std::string error_message;

    /**
     * Default constructor - initializes to successful empty result
     */
    ResultSet() : rows_affected(0), success(true) {}
};

// ============================================================================
// QUERY EXECUTOR
// ============================================================================

/**
 * Executor - Executes physical query plans
 *
 * RESPONSIBILITY:
 *   Input: Query plan tree (from Optimizer)
 *   Output: ResultSet (data + metadata)
 *
 * EXECUTION PROCESS:
 *   1. Recursively walk plan tree from root to leaves
 *   2. Execute leaf operators (scans) to get base data
 *   3. Apply intermediate operators (filter, join, etc.)
 *   4. Return final result from root operator
 *
 * EXAMPLE USAGE:
 *
 *   // Single table
 *   Table users("users", buffer_pool);
 *   Executor executor(&users);
 *   ResultSet result = executor.execute(plan);
 *
 *   // Multi-table (for joins)
 *   Table users("users", bpm);
 *   Table orders("orders", bpm);
 *   std::unordered_map<std::string, Table*> tables = {
 *       {"users", &users}, {"orders", &orders}
 *   };
 *   Executor executor(tables);
 *   ResultSet result = executor.execute(join_plan);
 *
 * THREAD SAFETY:
 *   - Not thread-safe (executor has mutable state)
 *   - Create separate executor per thread
 */
class Executor {
public:
    /**
     * Construct executor for a single table
     *
     * PARAMETERS:
     *   table: Table to execute queries against
     *
     * OWNERSHIP:
     *   - Executor does NOT own table (raw pointer)
     *   - Caller must ensure table outlives executor
     *
     * USE CASE:
     *   Single-table queries (no joins)
     */
    explicit Executor(Table* table) : table_(table) {
        if (table) {
            tables_[table->getName()] = table;
        }
    }

    /**
     * Construct executor for multiple tables
     *
     * PARAMETERS:
     *   tables: Map of table name -> Table pointer
     *
     * USE CASE:
     *   Multi-table queries (JOIN)
     *
     * EXAMPLE:
     *   std::unordered_map<std::string, Table*> tables = {
     *       {"users", &users_table},
     *       {"orders", &orders_table}
     *   };
     *   Executor executor(tables);
     */
    explicit Executor(const std::unordered_map<std::string, Table*>& tables)
        : table_(nullptr), tables_(tables) {
        // Set default table_ to the first table in the map (for backward compat)
        if (!tables_.empty()) {
            table_ = tables_.begin()->second;
        }
    }

    /**
     * Execute a query plan
     *
     * ALGORITHM:
     *   1. Check plan type
     *   2. Dispatch to appropriate execution function
     *   3. Recursive: child operators are executed first
     *   4. Return combined ResultSet
     *
     * SUPPORTED OPERATORS:
     *   SEQ_SCAN, INDEX_SCAN, INSERT, UPDATE, DELETE_OP,
     *   FILTER, PROJECT, NESTED_LOOP_JOIN, HASH_JOIN,
     *   AGGREGATE, SORT, LIMIT
     */
    ResultSet execute(const std::shared_ptr<PlanNode>& plan);

private:
    // ========================================================================
    // SCAN OPERATORS
    // ========================================================================

    /**
     * Execute sequential scan - read all rows from a table
     *
     * ALGORITHM:
     *   1. Look up table by name
     *   2. Scan all rows (MIN_KEY to MAX_KEY)
     *   3. Return all rows in ResultSet
     *
     * TIME COMPLEXITY: O(n) where n = number of rows
     */
    ResultSet executeSeqScan(const SeqScanPlan* plan);

    /**
     * Execute index scan - lookup specific row by key
     *
     * ALGORITHM:
     *   1. Look up table by name
     *   2. Use B+ Tree to find key
     *   3. Return matching row (or empty if not found)
     *
     * TIME COMPLEXITY: O(log n) via B+ Tree
     */
    ResultSet executeIndexScan(const IndexScanPlan* plan);

    // ========================================================================
    // MODIFICATION OPERATORS
    // ========================================================================

    /**
     * Execute insert - add new row to table
     *
     * TIME COMPLEXITY: O(log n)
     */
    ResultSet executeInsert(const InsertPlan* plan);

    /**
     * Execute update - modify rows matching WHERE clause
     *
     * ENHANCED: Now supports complex WHERE predicates.
     *
     * ALGORITHM (simple key):
     *   1. Look up row by key
     *   2. Remove old row, insert updated row
     *
     * ALGORITHM (WHERE clause):
     *   1. Scan all rows
     *   2. For each row matching WHERE clause:
     *      a. Remove old row
     *      b. Insert row with new value
     *   3. Return count of affected rows
     *
     * TIME COMPLEXITY:
     *   Simple key: O(log n)
     *   WHERE clause: O(n) scan + O(k log n) modifications
     */
    ResultSet executeUpdate(const UpdatePlan* plan);

    /**
     * Execute delete - remove rows matching WHERE clause
     *
     * ENHANCED: Now supports complex WHERE predicates.
     *
     * ALGORITHM (simple key):
     *   1. Remove row by key
     *
     * ALGORITHM (WHERE clause):
     *   1. Scan all rows
     *   2. Collect keys of matching rows
     *   3. Remove each matching row
     *   4. Return count of affected rows
     *
     * NOTE: We collect keys first, then delete. Deleting during scan
     *   would invalidate the scan iterator (a common gotcha in databases).
     *
     * TIME COMPLEXITY:
     *   Simple key: O(log n)
     *   WHERE clause: O(n) scan + O(k log n) deletions
     */
    ResultSet executeDelete(const DeletePlan* plan);

    // ========================================================================
    // QUERY PROCESSING OPERATORS
    // ========================================================================

    /**
     * Execute filter - apply WHERE clause predicates to child output
     *
     * ALGORITHM:
     *   1. Execute child operator to get all input rows
     *   2. For each row: evaluate WHERE clause predicates
     *   3. Keep rows that pass all predicates (AND/OR logic)
     *   4. Return filtered rows
     *
     * EXAMPLE:
     *   Input: [{1,"A"}, {5,"B"}, {10,"C"}, {20,"D"}]
     *   Filter: key > 3 AND key < 15
     *   Output: [{5,"B"}, {10,"C"}]
     *
     * TIME COMPLEXITY: O(n) where n = input rows
     * SELECTIVITY: Fraction of rows that pass (0.0 to 1.0)
     */
    ResultSet executeFilter(const FilterPlan* plan);

    /**
     * Execute nested loop join
     *
     * ALGORITHM:
     *   for each row in left_table:         // outer loop
     *     for each row in right_table:      // inner loop
     *       if left.join_col == right.join_col:
     *         emit combined_row(left, right)
     *
     * COMBINED ROW FORMAT:
     *   For our key-value model, the combined row stores:
     *   - key = left.key (primary key from left table)
     *   - value = left.value + "|" + right.key + ":" + right.value
     *   This preserves data from both tables in a readable format.
     *
     * EXAMPLE:
     *   Left: [{1,"Alice"}, {2,"Bob"}]
     *   Right: [{1,"Order1"}, {2,"Order2"}, {1,"Order3"}]
     *   Join on key = key
     *   Output: [{1,"Alice|1:Order1"}, {1,"Alice|1:Order3"}, {2,"Bob|2:Order2"}]
     *
     * TIME COMPLEXITY: O(n * m) where n = left rows, m = right rows
     * MEMORY: O(1) extra (just row pairs)
     *
     * WHEN USED:
     *   - Very small tables
     *   - Non-equi joins (inequality conditions)
     *   - As fallback when hash join not applicable
     */
    ResultSet executeNestedLoopJoin(const NestedLoopJoinPlan* plan);

    /**
     * Execute hash join
     *
     * ALGORITHM (two phases):
     *
     *   Phase 1 - BUILD:
     *     Build hash table from left (build) side
     *     hash_table[row.join_column_value] = row
     *
     *   Phase 2 - PROBE:
     *     For each row in right (probe) side:
     *       probe_key = row.join_column_value
     *       if hash_table.contains(probe_key):
     *         emit combined_row(hash_table[probe_key], row)
     *
     * WHY HASH JOIN IS FAST:
     *   Build phase: O(n) to hash all rows from smaller table
     *   Probe phase: O(m) to probe each row, O(1) per lookup
     *   Total: O(n + m) — much better than O(n * m) nested loop
     *
     * EXAMPLE:
     *   Left (build): [{1,"Alice"}, {2,"Bob"}]
     *   Hash table: {1 -> [{1,"Alice"}], 2 -> [{2,"Bob"}]}
     *
     *   Right (probe): [{1,"Order1"}, {3,"Order3"}, {1,"Order4"}]
     *   Probe key=1: match! -> emit {1,"Alice|1:Order1"}
     *   Probe key=3: no match
     *   Probe key=1: match! -> emit {1,"Alice|1:Order4"}
     *
     *   Output: [{1,"Alice|1:Order1"}, {1,"Alice|1:Order4"}]
     *
     * TIME COMPLEXITY: O(n + m) average case
     * MEMORY: O(n) for hash table of build side
     *
     * WHEN USED:
     *   - Equi-joins (equality condition)
     *   - Large tables (much faster than nested loop)
     *   - Sufficient memory for hash table
     */
    ResultSet executeHashJoin(const HashJoinPlan* plan);

    /**
     * Execute aggregation with optional GROUP BY
     *
     * ALGORITHM (without GROUP BY):
     *   Initialize accumulators for each aggregate function
     *   for each row from child:
     *     update accumulators (count++, sum+=val, etc.)
     *   Return single result row with final values
     *
     * ALGORITHM (with GROUP BY):
     *   groups = HashMap<group_key, accumulators>
     *   for each row from child:
     *     group_key = row[group_by_column]
     *     update groups[group_key] accumulators
     *   Return one row per group
     *
     * RESULT FORMAT:
     *   Each aggregate function produces a value. The result row encodes:
     *   - key = first aggregate value (as int, or 0)
     *   - value = comma-separated aggregate values as string
     *
     *   For GROUP BY:
     *   - key = group key (if grouping by key column)
     *   - value = group_value + ":" + aggregate results
     *
     * EXAMPLE (no GROUP BY):
     *   Input: [{1,"A"}, {2,"B"}, {3,"C"}]
     *   Aggregates: COUNT(*), SUM(key)
     *   Output: [{3, "3,6"}]  // count=3, sum=6
     *
     * EXAMPLE (with GROUP BY):
     *   Input: [{1,"A"}, {2,"A"}, {3,"B"}]
     *   Aggregates: COUNT(*)
     *   Group by: value
     *   Output: [{0, "A:2"}, {0, "B:1"}]  // group A has 2, B has 1
     *
     * TIME COMPLEXITY: O(n) where n = input rows
     * MEMORY: O(g) where g = number of groups
     */
    ResultSet executeAggregate(const AggregatePlan* plan);

    /**
     * Execute sort (ORDER BY)
     *
     * ALGORITHM:
     *   1. Execute child to get all input rows
     *   2. Sort using std::sort with custom comparator
     *   3. Comparator uses sort_column (key or value)
     *   4. Direction: ascending or descending
     *   5. Return sorted rows
     *
     * WHY BLOCKING:
     *   Sort must see ALL input rows before producing any output.
     *   This is inherent to comparison-based sorting — you can't know
     *   the smallest element without seeing all elements.
     *
     * EXAMPLE:
     *   Input: [{3,"Charlie"}, {1,"Alice"}, {2,"Bob"}]
     *   Sort by key ASC
     *   Output: [{1,"Alice"}, {2,"Bob"}, {3,"Charlie"}]
     *
     * TIME COMPLEXITY: O(n log n)
     * MEMORY: O(n) — must materialize all rows
     */
    ResultSet executeSort(const SortPlan* plan);

    /**
     * Execute projection (column selection)
     *
     * ALGORITHM:
     *   1. Execute child to get all input rows
     *   2. For each row: keep only selected columns
     *   3. Return projected rows
     *
     * In our key-value model:
     *   - "key" → keep key, clear value
     *   - "value" → set key to 0, keep value
     *   - "*" → keep both (no-op)
     *
     * TIME COMPLEXITY: O(n) where n = input rows
     */
    ResultSet executeProjection(const ProjectionPlan* plan);

    /**
     * Execute limit (LIMIT clause)
     *
     * ALGORITHM:
     *   1. Execute child to get all input rows
     *   2. Return only the first N rows (where N = limit)
     *
     * NOTE: In a production database with iterator model, LIMIT would
     *   simply stop calling child.next() after N rows — no need to
     *   materialize all rows first. Our materialized approach fetches
     *   all child rows then truncates.
     *
     * TIME COMPLEXITY: O(child_cost) — child still produces all rows
     */
    ResultSet executeLimit(const LimitPlan* plan);

    // ========================================================================
    // HELPER FUNCTIONS
    // ========================================================================

    /**
     * Look up a table by name in the tables map
     *
     * RETURNS: Table pointer, or nullptr if not found
     *
     * USED BY: Scan operators to find the correct table
     */
    Table* getTable(const std::string& name) const;

    /**
     * Get the join column value from a row
     *
     * PARAMETERS:
     *   row: The row to extract from
     *   column: Column name ("key" or "value")
     *
     * RETURNS: The column value as int64_t (for hash/comparison)
     *
     * USED BY: Join operators for matching rows
     */
    int64_t getJoinColumnValue(const KeyValuePair& row,
                               const std::string& column) const;

    // ========================================================================
    // STATE
    // ========================================================================

    /**
     * Default table (for backward compatibility with single-table queries)
     */
    Table* table_;

    /**
     * Map of table name -> Table pointer
     *
     * Supports multi-table queries (JOINs).
     * Each scan operator looks up its table by name.
     */
    std::unordered_map<std::string, Table*> tables_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * EXECUTION MODEL COMPARISON:
 *
 * Materialized (Our Approach):
 *   execute(plan) -> ResultSet (all rows at once)
 *   + Simple to implement
 *   + Easy to debug (inspect intermediate results)
 *   - High memory for large results
 *   - All work done before any output
 *
 * Iterator / Volcano (Production):
 *   init(plan) -> ready
 *   next() -> one row at a time
 *   close() -> cleanup
 *   + Low memory (one row in flight)
 *   + Can start output immediately
 *   + Pipeline parallelism
 *   - More complex state management
 *   - Harder to debug
 *
 * Vectorized (Modern High-Performance):
 *   next_batch() -> batch of 1000 rows
 *   + Best of both worlds
 *   + SIMD-friendly
 *   + Good cache behavior
 *   - Most complex to implement
 *   Used by: DuckDB, Vectorwise, ClickHouse
 *
 * JOIN ALGORITHM COMPARISON:
 *
 *   Algorithm        Time      Memory    When to Use
 *   -----------      ----      ------    -----------
 *   Nested Loop      O(n*m)    O(1)      Small tables, non-equi
 *   Hash Join        O(n+m)    O(n)      Large tables, equi-join
 *   Sort-Merge Join  O(nlogn)  O(n)      Pre-sorted data
 *   Index NL Join    O(n*logm) O(1)      Index on inner table
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: How does a hash join work?
 * A: Two phases: (1) Build hash table from smaller table on join key,
 *    (2) Probe hash table with each row from larger table. O(n+m) time.
 *
 * Q: When would you use nested loop join over hash join?
 * A: When one table is very small (< 100 rows), for non-equi joins
 *    (inequality conditions), or when memory is too limited for hash table.
 *
 * Q: What is predicate pushdown?
 * A: Moving filter conditions as close to the data source as possible.
 *    Reduces the number of rows processed by expensive operators like joins.
 *
 * Q: How does GROUP BY + aggregation work?
 * A: Use a hash map keyed by group column. For each input row, look up
 *    its group and update the accumulators (count, sum, min, max, etc.).
 *    Emit one result row per group.
 */

} // namespace minidb
// executor: UPDATE and DELETE use filter pipeline
