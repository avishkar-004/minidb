/**
 * ============================================================================
 * FILE: plan.h
 * ============================================================================
 * PURPOSE:
 *   Query Plan Nodes - Physical operators that execute queries.
 *   Plans are trees of operators that process data row-by-row.
 *
 * WHAT YOU'LL LEARN:
 *   - Query execution plans (physical operators)
 *   - Iterator model (Volcano-style query processing)
 *   - Operator tree structure
 *   - Access methods (sequential scan vs index scan)
 *   - Join algorithms (nested loop join, hash join)
 *   - Aggregation (GROUP BY with COUNT, SUM, AVG, MIN, MAX)
 *   - Sorting (ORDER BY)
 *   - Filtering (WHERE clause with complex predicates)
 *   - Projection (SELECT specific columns)
 *
 * KEY CONCEPTS:
 *
 * 1. QUERY PLAN:
 *    - Tree of operators that execute a query
 *    - Each node is a physical operator (scan, filter, join, etc.)
 *    - Data flows from leaves (table scans) to root (result)
 *
 *    EXAMPLE: SELECT * FROM users WHERE key = 42
 *
 *      IndexScanPlan (root)
 *         table: "users"
 *         key: 42
 *
 *    More complex: SELECT * FROM users u JOIN orders o ON u.key = o.key
 *                  WHERE u.key > 10 ORDER BY u.key
 *
 *      SortPlan (root)
 *         sort_column: "key"
 *           |
 *      FilterPlan
 *         condition: key > 10
 *           |
 *      HashJoinPlan
 *         left_column: "key", right_column: "key"
 *          /           \
 *    SeqScanPlan     SeqScanPlan
 *      "users"         "orders"
 *
 * 2. ITERATOR MODEL (Volcano-Style):
 *    Each operator implements:
 *      - init(): Initialize operator state
 *      - next(): Get next row
 *      - close(): Cleanup resources
 *
 * 3. ACCESS METHODS:
 *    Sequential Scan (SeqScan):
 *      - Read all rows in table. O(n) complexity.
 *    Index Scan (IndexScan):
 *      - Use B+ Tree to find specific rows. O(log n) for point query.
 *
 * 4. OPERATOR TYPES:
 *
 *    Data Access:
 *      - SEQ_SCAN: Full table scan
 *      - INDEX_SCAN: Index-based lookup
 *
 *    Data Modification:
 *      - INSERT: Add new row
 *      - UPDATE: Modify existing row
 *      - DELETE: Remove row
 *
 *    Query Processing:
 *      - FILTER: Apply WHERE clause predicates
 *      - PROJECT: Select specific columns
 *      - NESTED_LOOP_JOIN: Join via nested loops (O(n*m))
 *      - HASH_JOIN: Join via hash table (O(n+m))
 *      - AGGREGATE: GROUP BY with aggregate functions
 *      - SORT: ORDER BY
 *
 * DESIGN DECISIONS:
 *
 * 1. Why Inheritance Hierarchy:
 *    - Polymorphism: Treat all operators uniformly
 *    - Extensibility: Easy to add new operator types
 *    - Code reuse: Common functionality in base class
 *
 * 2. Why shared_ptr for Children:
 *    - Shared ownership (optimizer, executor both hold plan)
 *    - Automatic cleanup (RAII)
 *    - Safe copying of plan trees
 *
 * PRODUCTION DATABASE COMPARISON:
 *
 * PostgreSQL:
 *   - Plan nodes: src/include/nodes/plannodes.h
 *   - 50+ operator types
 *   - Supports parallel query execution
 *   - Cost-based operator selection
 *
 * MySQL:
 *   - Query execution plan: sql/sql_executor.cc
 *   - Iterator model (similar to ours)
 *   - EXPLAIN shows execution plan
 *
 * SQLite:
 *   - Bytecode execution (VDBE)
 *   - Not iterator-based (compiled to opcodes)
 *   - Different model but same concepts
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "storage/bplustree.h"
#include <memory>
#include <vector>
#include <string>
#include <functional>

namespace minidb {

// ============================================================================
// OPERATOR TYPES
// ============================================================================

/**
 * Physical operator types
 *
 * CATEGORIES:
 *
 * 1. Access Operators (read from storage):
 *    - SEQ_SCAN: Sequential table scan (read all rows)
 *    - INDEX_SCAN: Index-based lookup (read specific rows)
 *
 * 2. Modification Operators (write to storage):
 *    - INSERT: Add new row
 *    - UPDATE: Modify existing row
 *    - DELETE: Remove row
 *
 * 3. Processing Operators (transform data):
 *    - FILTER: Apply predicate (WHERE clause)
 *    - PROJECT: Select columns (SELECT clause)
 *    - NESTED_LOOP_JOIN: Nested loop join algorithm
 *    - HASH_JOIN: Hash-based join algorithm
 *    - AGGREGATE: Group and aggregate (GROUP BY, COUNT, SUM)
 *    - SORT: Order results (ORDER BY)
 */
enum class PlanType {
    SEQ_SCAN,          // Sequential scan - read all rows
    INDEX_SCAN,        // Index scan - use B+ Tree to find rows
    INSERT,            // Insert new row
    UPDATE,            // Update existing row
    DELETE_OP,         // Delete row (DELETE_OP avoids conflict with C++ keyword context)
    FILTER,            // Filter rows (WHERE clause)
    PROJECT,           // Select columns (SELECT clause)
    NESTED_LOOP_JOIN,  // Nested loop join (simple, O(n*m))
    HASH_JOIN,         // Hash join (fast, O(n+m), needs memory)
    AGGREGATE,         // Aggregation (GROUP BY, COUNT, SUM, AVG, MIN, MAX)
    SORT,              // Sort results (ORDER BY)
    LIMIT,             // Limit output rows (LIMIT clause)
};

// ============================================================================
// COMPARISON OPERATORS FOR WHERE CLAUSE
// ============================================================================

/**
 * ComparisonOp - Operators used in WHERE clause predicates
 *
 * EXAMPLES:
 *   WHERE key = 42         -> ComparisonOp::EQ
 *   WHERE key > 10         -> ComparisonOp::GT
 *   WHERE key <= 100       -> ComparisonOp::LE
 *   WHERE key != 0         -> ComparisonOp::NE
 */
enum class ComparisonOp {
    EQ,   // =   (equals)
    NE,   // !=  (not equals)
    LT,   // <   (less than)
    LE,   // <=  (less than or equal)
    GT,   // >   (greater than)
    GE,   // >=  (greater than or equal)
};

/**
 * LogicalOp - Logical connectors for compound predicates
 *
 * EXAMPLES:
 *   WHERE key > 10 AND key < 100  -> LogicalOp::AND
 *   WHERE key = 1 OR key = 2      -> LogicalOp::OR
 */
enum class LogicalOp {
    AND,
    OR,
    NONE,  // Single predicate (no connector)
};

// ============================================================================
// PREDICATE (WHERE CLAUSE CONDITION)
// ============================================================================

/**
 * Predicate - Represents a single comparison in a WHERE clause
 *
 * DESIGN:
 *   A predicate is a single condition like "key > 10" or "value = 'Alice'".
 *   Complex WHERE clauses are built by combining predicates with AND/OR.
 *
 * EXAMPLE:
 *   WHERE key > 10 AND value = 'Alice'
 *   This becomes two Predicates connected by AND:
 *     Predicate{column="key", op=GT, value="10"}
 *     Predicate{column="value", op=EQ, value="Alice"}
 *
 * EVALUATION:
 *   Each predicate evaluates against a KeyValuePair row.
 *   - "key" column: Compare against row.key (as int64_t)
 *   - "value" column: Compare against row.value (as string)
 *
 * WHY STRING VALUE:
 *   - Unified representation for both int and string comparisons
 *   - Conversion happens at evaluation time
 *   - Simpler to parse and store
 *   - Production would use a typed Value union
 */
struct Predicate {
    std::string column;     // Column name ("key" or "value")
    ComparisonOp op;        // Comparison operator (=, !=, <, <=, >, >=)
    std::string value;      // Comparison value (string representation)

    Predicate() : op(ComparisonOp::EQ) {}
    Predicate(const std::string& col, ComparisonOp cmp, const std::string& val)
        : column(col), op(cmp), value(val) {}

    /**
     * Evaluate this predicate against a key-value row
     *
     * ALGORITHM:
     *   1. Determine which field to compare (key or value)
     *   2. For key: Convert value to int64_t, do numeric comparison
     *   3. For value: Do string comparison
     *   4. Apply comparison operator
     *
     * RETURNS: true if the row matches this predicate
     *
     * EXAMPLES:
     *   Predicate("key", GT, "10").evaluate({42, "Alice"}) -> true  (42 > 10)
     *   Predicate("value", EQ, "Bob").evaluate({1, "Alice"}) -> false
     */
    bool evaluate(const KeyValuePair& row) const {
        if (column == "key") {
            // Numeric comparison on key
            int64_t compare_val = 0;
            try {
                compare_val = std::stoll(value);
            } catch (...) {
                return false;
            }
            switch (op) {
                case ComparisonOp::EQ: return row.key == compare_val;
                case ComparisonOp::NE: return row.key != compare_val;
                case ComparisonOp::LT: return row.key < compare_val;
                case ComparisonOp::LE: return row.key <= compare_val;
                case ComparisonOp::GT: return row.key > compare_val;
                case ComparisonOp::GE: return row.key >= compare_val;
            }
        } else {
            // String comparison on value column
            switch (op) {
                case ComparisonOp::EQ: return row.value == value;
                case ComparisonOp::NE: return row.value != value;
                case ComparisonOp::LT: return row.value < value;
                case ComparisonOp::LE: return row.value <= value;
                case ComparisonOp::GT: return row.value > value;
                case ComparisonOp::GE: return row.value >= value;
            }
        }
        return false;
    }
};

/**
 * WhereClause - Represents a complete WHERE clause with AND/OR logic
 *
 * DESIGN:
 *   Stores a list of predicates and the logical operators connecting them.
 *   Currently supports flat AND/OR chains (no nested parentheses).
 *
 * EXAMPLE:
 *   WHERE key > 10 AND key < 100 AND value = 'Alice'
 *   predicates: [{key, GT, "10"}, {key, LT, "100"}, {value, EQ, "Alice"}]
 *   logical_ops: [AND, AND]
 *
 * EVALUATION:
 *   - AND: All predicates must match
 *   - OR: At least one predicate must match
 *   - Mixed AND/OR: Evaluated left-to-right (AND binds tighter in standard SQL,
 *     but our simplified version evaluates left-to-right for clarity)
 *
 * PRODUCTION ALTERNATIVE:
 *   A proper expression tree with AND/OR nodes and predicate leaves
 *   would handle operator precedence and nested expressions correctly.
 */
struct WhereClause {
    std::vector<Predicate> predicates;
    std::vector<LogicalOp> logical_ops;  // Size = predicates.size() - 1

    /**
     * Check if there are any predicates in this WHERE clause
     */
    bool empty() const { return predicates.empty(); }

    /**
     * Evaluate the entire WHERE clause against a row
     *
     * ALGORITHM:
     *   1. If no predicates, return true (no WHERE = match all)
     *   2. Evaluate first predicate
     *   3. For each subsequent predicate:
     *      - AND: result = result AND next_predicate
     *      - OR: result = result OR next_predicate
     *   4. Return combined result
     *
     * EXAMPLES:
     *   Empty WHERE: always true
     *   WHERE key > 10: evaluate(row.key > 10)
     *   WHERE key > 10 AND key < 100: (row.key > 10) && (row.key < 100)
     */
    bool evaluate(const KeyValuePair& row) const {
        if (predicates.empty()) return true;

        bool result = predicates[0].evaluate(row);

        for (size_t i = 1; i < predicates.size(); ++i) {
            bool next = predicates[i].evaluate(row);
            if (i - 1 < logical_ops.size()) {
                if (logical_ops[i - 1] == LogicalOp::AND) {
                    result = result && next;
                } else if (logical_ops[i - 1] == LogicalOp::OR) {
                    result = result || next;
                }
            }
        }

        return result;
    }
};

// ============================================================================
// AGGREGATE FUNCTION TYPES
// ============================================================================

/**
 * AggregateType - Types of aggregate functions
 *
 * EXAMPLES:
 *   SELECT COUNT(*) FROM users           -> COUNT
 *   SELECT SUM(key) FROM users           -> SUM
 *   SELECT AVG(key) FROM users           -> AVG
 *   SELECT MIN(key) FROM users           -> MIN
 *   SELECT MAX(key) FROM users           -> MAX
 *
 * HOW THEY WORK:
 *   COUNT: Increment counter for each row
 *   SUM: Add value for each row
 *   AVG: Track sum and count, divide at end
 *   MIN: Track minimum value seen
 *   MAX: Track maximum value seen
 */
enum class AggregateType {
    COUNT,  // Count number of rows
    SUM,    // Sum of values
    AVG,    // Average of values (= SUM / COUNT)
    MIN,    // Minimum value
    MAX,    // Maximum value
};

/**
 * AggregateFunc - Describes one aggregate function call
 *
 * EXAMPLE:
 *   SELECT COUNT(*), SUM(key), AVG(key) FROM users
 *   This produces three AggregateFunc entries:
 *     {COUNT, "*"}
 *     {SUM, "key"}
 *     {AVG, "key"}
 */
struct AggregateFunc {
    AggregateType type;     // Which aggregate function
    std::string column;     // Which column to aggregate ("*" for COUNT(*))

    AggregateFunc() : type(AggregateType::COUNT) {}
    AggregateFunc(AggregateType t, const std::string& col) : type(t), column(col) {}
};

// ============================================================================
// BASE PLAN NODE
// ============================================================================

/**
 * PlanNode - Base class for all query plan operators
 *
 * DESIGN PATTERN: Composite Pattern
 *   - Each operator is a node in a tree
 *   - Can have zero or more children
 *   - Children provide input data
 *
 * OPERATOR TREE EXAMPLE:
 *
 *   Query: SELECT name FROM users WHERE age > 18
 *
 *   Tree:
 *          PROJECT(name)         <-- Root (returns final result)
 *               |
 *          FILTER(age > 18)      <-- Intermediate (filters rows)
 *               |
 *          SEQ_SCAN(users)       <-- Leaf (reads from storage)
 */
class PlanNode {
public:
    /**
     * Construct plan node of given type
     */
    explicit PlanNode(PlanType type) : type_(type) {}

    /**
     * Virtual destructor for polymorphic deletion
     */
    virtual ~PlanNode() = default;

    /**
     * Get operator type
     */
    PlanType getType() const { return type_; }

    /**
     * Add a child operator
     */
    void addChild(std::shared_ptr<PlanNode> child) {
        children_.push_back(child);
    }

    /**
     * Get all children
     */
    const std::vector<std::shared_ptr<PlanNode>>& getChildren() const {
        return children_;
    }

private:
    PlanType type_;
    std::vector<std::shared_ptr<PlanNode>> children_;
};

// ============================================================================
// SCAN OPERATORS
// ============================================================================

/**
 * SeqScanPlan - Sequential table scan
 *
 * OPERATION:
 *   Read all rows from a table sequentially.
 *   No filtering (just return everything).
 *
 * PERFORMANCE:
 *   - Time: O(n) where n = number of rows
 *   - Good for: Small tables, no index, reading most rows
 */
class SeqScanPlan : public PlanNode {
public:
    SeqScanPlan(const std::string& table)
        : PlanNode(PlanType::SEQ_SCAN), table_name_(table) {}

    const std::string& getTableName() const { return table_name_; }

private:
    std::string table_name_;
};

/**
 * IndexScanPlan - Index-based lookup
 *
 * OPERATION:
 *   Use B+ Tree index to find specific row(s) by key.
 *   Much faster than sequential scan for selective queries.
 *
 * PERFORMANCE:
 *   - Time: O(log n) for point query
 */
class IndexScanPlan : public PlanNode {
public:
    IndexScanPlan(const std::string& table, int64_t key)
        : PlanNode(PlanType::INDEX_SCAN), table_name_(table), key_(key) {}

    const std::string& getTableName() const { return table_name_; }
    int64_t getKey() const { return key_; }

private:
    std::string table_name_;
    int64_t key_;
};

// ============================================================================
// MODIFICATION OPERATORS
// ============================================================================

/**
 * InsertPlan - Insert new row
 *
 * OPERATION: Add a new row to table via B+ Tree insertion
 * PERFORMANCE: O(log n)
 */
class InsertPlan : public PlanNode {
public:
    InsertPlan(const std::string& table, int64_t key, const std::string& value)
        : PlanNode(PlanType::INSERT), table_name_(table), key_(key), value_(value) {}

    const std::string& getTableName() const { return table_name_; }
    int64_t getKey() const { return key_; }
    const std::string& getValue() const { return value_; }

private:
    std::string table_name_;
    int64_t key_;
    std::string value_;
};

/**
 * UpdatePlan - Update existing row
 *
 * OPERATION: Modify the value of an existing row
 *
 * ENHANCED DESIGN:
 *   Now supports WHERE clause with complex predicates,
 *   not just a single key lookup. When where_clause is provided,
 *   all matching rows are updated. When only key is provided,
 *   the legacy single-key update path is used.
 *
 * PERFORMANCE: O(log n) for single key, O(n) for predicate-based
 */
class UpdatePlan : public PlanNode {
public:
    /**
     * Legacy constructor: Update a single row by key
     */
    UpdatePlan(const std::string& table, int64_t key, const std::string& value)
        : PlanNode(PlanType::UPDATE), table_name_(table), key_(key),
          value_(value), use_where_clause_(false) {}

    /**
     * Enhanced constructor: Update rows matching a WHERE clause
     *
     * EXAMPLE:
     *   UPDATE users SET value = 'NewVal' WHERE key > 10 AND key < 20
     *   -> UpdatePlan("users", where_clause, "NewVal")
     */
    UpdatePlan(const std::string& table, const WhereClause& where,
               const std::string& value)
        : PlanNode(PlanType::UPDATE), table_name_(table), key_(0),
          value_(value), where_clause_(where), use_where_clause_(true) {}

    const std::string& getTableName() const { return table_name_; }
    int64_t getKey() const { return key_; }
    const std::string& getValue() const { return value_; }
    const WhereClause& getWhereClause() const { return where_clause_; }
    bool usesWhereClause() const { return use_where_clause_; }

private:
    std::string table_name_;
    int64_t key_;
    std::string value_;
    WhereClause where_clause_;
    bool use_where_clause_;
};

/**
 * DeletePlan - Delete row
 *
 * OPERATION: Remove a row from the table
 *
 * ENHANCED DESIGN:
 *   Now supports WHERE clause with complex predicates.
 *   When where_clause is provided, all matching rows are deleted.
 *
 * PERFORMANCE: O(log n) for single key, O(n) for predicate-based
 */
class DeletePlan : public PlanNode {
public:
    /**
     * Legacy constructor: Delete a single row by key
     */
    DeletePlan(const std::string& table, int64_t key)
        : PlanNode(PlanType::DELETE_OP), table_name_(table), key_(key),
          use_where_clause_(false) {}

    /**
     * Enhanced constructor: Delete rows matching a WHERE clause
     */
    DeletePlan(const std::string& table, const WhereClause& where)
        : PlanNode(PlanType::DELETE_OP), table_name_(table), key_(0),
          where_clause_(where), use_where_clause_(true) {}

    const std::string& getTableName() const { return table_name_; }
    int64_t getKey() const { return key_; }
    const WhereClause& getWhereClause() const { return where_clause_; }
    bool usesWhereClause() const { return use_where_clause_; }

private:
    std::string table_name_;
    int64_t key_;
    WhereClause where_clause_;
    bool use_where_clause_;
};

// ============================================================================
// FILTER OPERATOR
// ============================================================================

/**
 * FilterPlan - Filter rows based on predicates (WHERE clause)
 *
 * OPERATION:
 *   Pull rows from child operator, evaluate predicate, pass matching rows up.
 *   This is the core of WHERE clause execution.
 *
 * ALGORITHM:
 *   for each row from child:
 *     if predicate.evaluate(row) == true:
 *       emit row to parent
 *
 * EXAMPLE:
 *   Query: SELECT * FROM users WHERE key > 10 AND key < 100
 *
 *   Plan:
 *     FilterPlan(where_clause: key > 10 AND key < 100)
 *        |
 *     SeqScanPlan("users")
 *
 *   Execution:
 *     1. SeqScan returns all rows from users
 *     2. Filter evaluates "key > 10 AND key < 100" for each row
 *     3. Only matching rows are returned
 *
 * PERFORMANCE:
 *   - Time: O(n) where n = input rows (must check every row)
 *   - Selectivity: Fraction of rows that pass filter
 *   - High selectivity (few rows pass): Filter is very effective
 *   - Low selectivity (most rows pass): Consider removing filter
 *
 * PRODUCTION OPTIMIZATION: Predicate pushdown
 *   Push filter as close to data source as possible.
 *   Filter during scan instead of after = fewer rows to process.
 */
class FilterPlan : public PlanNode {
public:
    /**
     * Construct filter with a WHERE clause
     *
     * PARAMETERS:
     *   where: WhereClause containing predicates to evaluate
     *
     * EXAMPLE:
     *   WhereClause where;
     *   where.predicates.push_back({"key", ComparisonOp::GT, "10"});
     *   auto filter = std::make_shared<FilterPlan>(where);
     *   filter->addChild(scan_plan);
     */
    explicit FilterPlan(const WhereClause& where)
        : PlanNode(PlanType::FILTER), where_clause_(where) {}

    const WhereClause& getWhereClause() const { return where_clause_; }

private:
    WhereClause where_clause_;
};

// ============================================================================
// PROJECTION OPERATOR
// ============================================================================

/**
 * ProjectionPlan - Select specific columns (SELECT clause)
 *
 * OPERATION:
 *   Extract only specified columns from input rows.
 *   Reduces data volume flowing up the plan tree.
 *
 * EXAMPLE:
 *   Query: SELECT key FROM users
 *   ProjectionPlan(columns=["key"])
 *      |
 *   SeqScanPlan("users")
 *
 * NOTE: In our simplified key-value model, projection is limited to
 *       "key", "value", or "*" (both). Production databases have
 *       full schema with many columns to project from.
 *
 * PERFORMANCE:
 *   - Time: O(n) where n = input rows (trivial per-row cost)
 *   - Reduces memory usage by dropping unneeded columns
 */
class ProjectionPlan : public PlanNode {
public:
    explicit ProjectionPlan(const std::vector<std::string>& columns)
        : PlanNode(PlanType::PROJECT), columns_(columns) {}

    const std::vector<std::string>& getColumns() const { return columns_; }

private:
    std::vector<std::string> columns_;
};

// ============================================================================
// JOIN OPERATORS
// ============================================================================

/**
 * NestedLoopJoinPlan - Join two tables using nested loops
 *
 * ALGORITHM:
 *   for each row_left in left_table:
 *     for each row_right in right_table:
 *       if join_condition(row_left, row_right):
 *         emit combined_row(row_left, row_right)
 *
 * EXAMPLE:
 *   Query: SELECT * FROM users JOIN orders ON users.key = orders.key
 *
 *   Plan:
 *     NestedLoopJoinPlan(left_col="key", right_col="key")
 *        /                  \
 *   SeqScanPlan("users")  SeqScanPlan("orders")
 *
 * PERFORMANCE:
 *   - Time: O(n * m) where n = left rows, m = right rows
 *   - I/O: For each left row, scan all right rows
 *   - Memory: O(1) extra memory (just current row pair)
 *
 * WHEN TO USE:
 *   - One of the tables is very small
 *   - No equi-join condition (non-equality join)
 *   - Index nested loop variant: Use index on inner table
 *
 * COMPARISON WITH HASH JOIN:
 *   Nested Loop: O(n*m) time, O(1) memory
 *   Hash Join: O(n+m) time, O(min(n,m)) memory
 *   -> Hash join is usually faster for equi-joins on large tables
 *   -> Nested loop is better for small tables or non-equi joins
 */
class NestedLoopJoinPlan : public PlanNode {
public:
    /**
     * Construct nested loop join
     *
     * PARAMETERS:
     *   left_column: Join column from left table (e.g., "key")
     *   right_column: Join column from right table (e.g., "key")
     *
     * NOTE: Children must be added separately:
     *   plan->addChild(left_scan);   // First child = left table
     *   plan->addChild(right_scan);  // Second child = right table
     */
    NestedLoopJoinPlan(const std::string& left_column,
                       const std::string& right_column)
        : PlanNode(PlanType::NESTED_LOOP_JOIN),
          left_column_(left_column), right_column_(right_column) {}

    const std::string& getLeftColumn() const { return left_column_; }
    const std::string& getRightColumn() const { return right_column_; }

private:
    std::string left_column_;   // Column from left child (e.g., "key")
    std::string right_column_;  // Column from right child (e.g., "key")
};

/**
 * HashJoinPlan - Join two tables using a hash table
 *
 * ALGORITHM:
 *   Phase 1 (Build): Build hash table from smaller table (build side)
 *     for each row in build_table:
 *       hash_table[row.join_key] = row
 *
 *   Phase 2 (Probe): Probe hash table with larger table (probe side)
 *     for each row in probe_table:
 *       if hash_table.contains(row.join_key):
 *         emit combined_row(hash_table[row.join_key], row)
 *
 * EXAMPLE:
 *   Query: SELECT * FROM users JOIN orders ON users.key = orders.key
 *
 *   Build phase: Hash all users by key
 *     {1: {1, "Alice"}, 2: {2, "Bob"}, 3: {3, "Charlie"}}
 *
 *   Probe phase: For each order, look up user
 *     Order{1, "order1"} -> Match user{1, "Alice"} -> Emit joined row
 *
 * PERFORMANCE:
 *   - Time: O(n + m) average case (n = build, m = probe)
 *   - Memory: O(min(n, m)) for hash table of smaller table
 *   - Build: O(n) to hash all rows
 *   - Probe: O(m) to probe all rows, O(1) each lookup
 *
 * WHEN TO USE:
 *   - Large tables with equi-join condition
 *   - Enough memory to hold hash table of smaller table
 *   - Not suitable for non-equi joins (can't hash inequality)
 *
 * PRODUCTION OPTIMIZATIONS:
 *   - Grace hash join: Spill to disk if hash table too large
 *   - Hybrid hash join: Partially in-memory
 *   - Parallel hash join: Build in parallel, probe in parallel
 */
class HashJoinPlan : public PlanNode {
public:
    HashJoinPlan(const std::string& left_column,
                 const std::string& right_column)
        : PlanNode(PlanType::HASH_JOIN),
          left_column_(left_column), right_column_(right_column) {}

    const std::string& getLeftColumn() const { return left_column_; }
    const std::string& getRightColumn() const { return right_column_; }

private:
    std::string left_column_;
    std::string right_column_;
};

// ============================================================================
// AGGREGATE OPERATOR
// ============================================================================

/**
 * AggregatePlan - Aggregation with optional GROUP BY
 *
 * OPERATION:
 *   Apply aggregate functions (COUNT, SUM, AVG, MIN, MAX) to input rows,
 *   optionally grouped by a column.
 *
 * ALGORITHM (without GROUP BY):
 *   Initialize accumulators for each aggregate function
 *   for each row from child:
 *     update each accumulator with row's value
 *   Emit single result row with final accumulator values
 *
 * ALGORITHM (with GROUP BY):
 *   groups = HashMap<group_key, accumulators>
 *   for each row from child:
 *     group_key = row[group_by_column]
 *     update groups[group_key] accumulators
 *   for each group in groups:
 *     emit result row with group key + accumulator values
 *
 * EXAMPLE 1: No GROUP BY
 *   Query: SELECT COUNT(*), SUM(key) FROM users
 *   Plan: AggregatePlan(funcs=[COUNT(*), SUM(key)])
 *            |
 *         SeqScanPlan("users")
 *
 *   Execution:
 *     count=0, sum=0
 *     Row{1, "Alice"}: count=1, sum=1
 *     Row{2, "Bob"}:   count=2, sum=3
 *     Row{5, "Eve"}:   count=3, sum=8
 *     Result: {count=3, sum=8}
 *
 * EXAMPLE 2: With GROUP BY
 *   Query: SELECT value, COUNT(*) FROM users GROUP BY value
 *   Plan: AggregatePlan(funcs=[COUNT(*)], group_by="value")
 *
 * PERFORMANCE:
 *   - Time: O(n) where n = input rows
 *   - Memory: O(g) where g = number of groups
 *   - Without GROUP BY: O(1) extra memory (fixed accumulators)
 */
class AggregatePlan : public PlanNode {
public:
    /**
     * Construct aggregate plan
     *
     * PARAMETERS:
     *   functions: List of aggregate functions to compute
     *   group_by_column: Column to group by ("" for no grouping)
     */
    AggregatePlan(const std::vector<AggregateFunc>& functions,
                  const std::string& group_by_column = "")
        : PlanNode(PlanType::AGGREGATE),
          functions_(functions), group_by_column_(group_by_column) {}

    const std::vector<AggregateFunc>& getFunctions() const { return functions_; }
    const std::string& getGroupByColumn() const { return group_by_column_; }
    bool hasGroupBy() const { return !group_by_column_.empty(); }

private:
    std::vector<AggregateFunc> functions_;
    std::string group_by_column_;
};

// ============================================================================
// SORT OPERATOR
// ============================================================================

/**
 * SortPlan - Sort results (ORDER BY)
 *
 * OPERATION:
 *   Collect all rows from child, sort by specified column, emit in order.
 *   This is a blocking operator: must read all input before producing output.
 *
 * ALGORITHM:
 *   1. Collect all rows from child into buffer
 *   2. Sort buffer by sort_column using std::sort
 *   3. Emit rows in sorted order
 *
 * EXAMPLE:
 *   Query: SELECT * FROM users ORDER BY key DESC
 *
 *   Plan:
 *     SortPlan(column="key", ascending=false)
 *        |
 *     SeqScanPlan("users")
 *
 *   Execution:
 *     Input: [{3, "Charlie"}, {1, "Alice"}, {2, "Bob"}]
 *     After sort: [{3, "Charlie"}, {2, "Bob"}, {1, "Alice"}]
 *
 * PERFORMANCE:
 *   - Time: O(n log n) where n = number of rows
 *   - Memory: O(n) - must materialize all rows for sorting
 *   - This is a blocking operator (must see all rows before output)
 *
 * PRODUCTION OPTIMIZATIONS:
 *   - External sort: For data larger than memory
 *   - Top-N sort: Only keep top N rows (for LIMIT)
 *   - Index-ordered scan: Skip sort if index provides order
 */
class SortPlan : public PlanNode {
public:
    /**
     * Construct sort plan
     *
     * PARAMETERS:
     *   sort_column: Column to sort by ("key" or "value")
     *   ascending: true for ASC (default), false for DESC
     */
    SortPlan(const std::string& sort_column, bool ascending = true)
        : PlanNode(PlanType::SORT),
          sort_column_(sort_column), ascending_(ascending) {}

    const std::string& getSortColumn() const { return sort_column_; }
    bool isAscending() const { return ascending_; }

private:
    std::string sort_column_;
    bool ascending_;
};

// ============================================================================
// LIMIT OPERATOR
// ============================================================================

/**
 * LimitPlan - Limit number of output rows (LIMIT clause)
 *
 * OPERATION:
 *   Pass through rows from child operator, but stop after emitting
 *   the specified number of rows. This is a non-blocking operator
 *   that simply caps the output.
 *
 * ALGORITHM:
 *   count = 0
 *   for each row from child:
 *     if count >= limit: stop
 *     emit row
 *     count++
 *
 * EXAMPLE:
 *   Query: SELECT * FROM users ORDER BY key LIMIT 10
 *
 *   Plan:
 *     LimitPlan(limit=10)
 *        |
 *     SortPlan("key", ASC)
 *        |
 *     SeqScanPlan("users")
 *
 *   Execution: Sort all users by key, return only first 10
 *
 * PERFORMANCE:
 *   - Time: O(limit) for the limit operator itself
 *   - Memory: O(1) extra (just a counter)
 *   - Note: Child operators may still process all rows (e.g., Sort)
 *
 * PRODUCTION OPTIMIZATIONS:
 *   - Top-N sort: Combine LIMIT with SORT to keep only top N rows
 *     during sorting, reducing memory from O(n) to O(limit)
 *   - Early termination: Stop child operator once limit reached
 *     (works for non-blocking children like Filter, SeqScan)
 *
 * WHY SEPARATE OPERATOR:
 *   In production databases (PostgreSQL, MySQL), LIMIT is a separate
 *   plan node so the optimizer can reason about it independently.
 *   For example, knowing that only 10 rows are needed can influence
 *   join algorithm selection (nested loop may beat hash join for LIMIT 1).
 */
class LimitPlan : public PlanNode {
public:
    /**
     * Construct limit plan
     *
     * PARAMETERS:
     *   limit: Maximum number of rows to return
     *
     * EXAMPLE:
     *   auto limit = std::make_shared<LimitPlan>(10);
     *   limit->addChild(sort_plan);
     */
    explicit LimitPlan(size_t limit)
        : PlanNode(PlanType::LIMIT), limit_(limit) {}

    size_t getLimit() const { return limit_; }

private:
    size_t limit_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * OPERATOR COMPOSITION EXAMPLES:
 *
 * Simple query:
 *   SELECT * FROM users WHERE key = 42
 *   -> IndexScanPlan("users", 42)
 *
 * Range query with sort:
 *   SELECT * FROM users WHERE key > 10 ORDER BY key DESC
 *   -> SortPlan("key", DESC)
 *        |
 *      FilterPlan(key > 10)
 *        |
 *      SeqScanPlan("users")
 *
 * Join with aggregation:
 *   SELECT COUNT(*) FROM users JOIN orders ON users.key = orders.key
 *   -> AggregatePlan([COUNT(*)])
 *        |
 *      HashJoinPlan("key", "key")
 *        /              \
 *   SeqScan("users")  SeqScan("orders")
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: What is the difference between a blocking and non-blocking operator?
 * A: Blocking operators (Sort, Aggregate) must consume all input before
 *    producing any output. Non-blocking operators (Filter, Project) can
 *    produce output as soon as they receive matching input.
 *
 * Q: Why is Hash Join usually faster than Nested Loop Join?
 * A: Hash Join is O(n+m) vs Nested Loop's O(n*m). For 1000 rows each:
 *    Hash Join: ~2000 operations, Nested Loop: ~1,000,000 operations.
 *
 * Q: When would you prefer Nested Loop Join over Hash Join?
 * A: When one table is very small (index nested loop with index),
 *    for non-equi joins (can't hash inequality), or when memory is limited.
 */

} // namespace minidb
