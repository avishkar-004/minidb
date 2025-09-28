/**
 * ============================================================================
 * FILE: query_test.cpp
 * ============================================================================
 * PURPOSE:
 *   Comprehensive unit tests for the Phase 3 query processing subsystem.
 *   Tests the Parser, Optimizer, and Executor working together to handle:
 *     - WHERE clause parsing (single condition, AND, OR)
 *     - JOIN parsing and execution
 *     - Aggregate function parsing and execution
 *     - ORDER BY sorting
 *     - LIMIT clause
 *     - UPDATE and DELETE with complex WHERE clauses
 *     - Full end-to-end query execution
 *
 * TEST ORGANIZATION:
 *   1. ParserTest: Verify SQL -> AST conversion
 *   2. ExecutorFilterTest: Verify WHERE clause evaluation
 *   3. ExecutorJoinTest: Verify JOIN execution (nested loop + hash join)
 *   4. ExecutorAggregateTest: Verify aggregation + GROUP BY
 *   5. ExecutorSortTest: Verify ORDER BY
 *   6. ExecutorLimitTest: Verify LIMIT
 *   7. ExecutorUpdateDeleteTest: Verify UPDATE/DELETE with WHERE
 *   8. EndToEndTest: Full pipeline (parse -> optimize -> execute)
 *
 * HOW TO RUN:
 *   cd build && cmake .. && make run_tests && ./run_tests
 *   Or: ./run_tests --gtest_filter=ParserTest.*
 *
 * ============================================================================
 */

#include <gtest/gtest.h>
#include "query/parser.h"
#include "query/optimizer.h"
#include "query/executor.h"
#include "storage/table.h"
#include "storage/buffer_pool.h"
#include "storage/disk_manager.h"
#include "common/types.h"
#include <filesystem>
#include <unordered_map>
#include <algorithm>

namespace minidb {

// ============================================================================
// TEST FIXTURE: Shared setup for all query tests
// ============================================================================

/**
 * QueryTestBase - Base test fixture with table setup
 *
 * Creates a temporary database file, buffer pool, and table.
 * Inserts test data that subsequent tests can query against.
 *
 * TEST DATA:
 *   users table:
 *     {1, "Alice"}, {2, "Bob"}, {3, "Charlie"}, {4, "David"}, {5, "Eve"}
 *     {10, "Alice"}, {20, "Bob"}, {30, "Charlie"}
 *
 * This gives us enough data to test:
 *   - Point queries (key = 3)
 *   - Range queries (key > 5, key BETWEEN 2 AND 4)
 *   - Value filtering (value = 'Alice')
 *   - Duplicates in value column (Alice appears twice)
 */
class QueryTestBase : public ::testing::Test {
protected:
    void SetUp() override {
        db_file_ = "/tmp/test_query.db";
        std::filesystem::remove(db_file_);

        disk_manager_ = new DiskManager(db_file_);
        buffer_pool_ = new BufferPoolManager(100, disk_manager_);
        table_ = new Table("users", buffer_pool_);

        // Insert test data
        table_->insert(1, "Alice");
        table_->insert(2, "Bob");
        table_->insert(3, "Charlie");
        table_->insert(4, "David");
        table_->insert(5, "Eve");
        table_->insert(10, "Alice");
        table_->insert(20, "Bob");
        table_->insert(30, "Charlie");
    }

    void TearDown() override {
        delete table_;
        delete buffer_pool_;
        delete disk_manager_;
        std::filesystem::remove(db_file_);
    }

    std::string db_file_;
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_;
    Table* table_;
};

/**
 * JoinTestBase - Test fixture with two tables for JOIN tests
 *
 * TEST DATA:
 *   users:  {1, "Alice"}, {2, "Bob"}, {3, "Charlie"}
 *   orders: {1, "Order_A"}, {2, "Order_C"}
 *
 * JOIN on key should produce:
 *   User 1 (Alice) matches Order 1 (Order_A)
 *   User 2 (Bob) matches Order 2 (Order_C)
 *   User 3 (Charlie) has no matching orders
 *   -> 2 result rows
 *
 * NOTE: B+ Tree enforces unique keys, so each order has a unique key.
 *   In a production database with proper schemas, the orders table would
 *   have its own primary key and a foreign key column referencing users.
 */
class JoinTestBase : public ::testing::Test {
protected:
    void SetUp() override {
        users_file_ = "/tmp/test_query_users.db";
        orders_file_ = "/tmp/test_query_orders.db";
        std::filesystem::remove(users_file_);
        std::filesystem::remove(orders_file_);

        users_dm_ = new DiskManager(users_file_);
        orders_dm_ = new DiskManager(orders_file_);
        users_bpm_ = new BufferPoolManager(50, users_dm_);
        orders_bpm_ = new BufferPoolManager(50, orders_dm_);
        users_table_ = new Table("users", users_bpm_);
        orders_table_ = new Table("orders", orders_bpm_);

        // Insert user data
        users_table_->insert(1, "Alice");
        users_table_->insert(2, "Bob");
        users_table_->insert(3, "Charlie");

        // Insert order data (key = user_id for join)
        orders_table_->insert(1, "Order_A");
        // Note: B+ tree doesn't allow duplicate keys, so we use different keys
        // but same "user_id" encoded differently for the join test.
        // For simplicity, we'll test with unique keys matching user keys.
        orders_table_->insert(2, "Order_C");
    }

    void TearDown() override {
        delete orders_table_;
        delete users_table_;
        delete orders_bpm_;
        delete users_bpm_;
        delete orders_dm_;
        delete users_dm_;
        std::filesystem::remove(users_file_);
        std::filesystem::remove(orders_file_);
    }

    std::string users_file_, orders_file_;
    DiskManager *users_dm_, *orders_dm_;
    BufferPoolManager *users_bpm_, *orders_bpm_;
    Table *users_table_, *orders_table_;
};

// ============================================================================
// PARSER TESTS
// ============================================================================

/**
 * Test WHERE clause parsing with single condition
 */
TEST(ParserTest, ParseWhereClauseSingleCondition) {
    Parser parser;

    // Test: WHERE key = 42
    auto stmt = parser.parse("SELECT * FROM users WHERE key = 42");
    EXPECT_EQ(stmt.type, StatementType::SELECT);
    EXPECT_EQ(stmt.table_name, "users");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 1u);
    EXPECT_EQ(stmt.where_clause.predicates[0].column, "key");
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::EQ);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "42");

    // Test: WHERE key > 10
    stmt = parser.parse("SELECT * FROM users WHERE key > 10");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 1u);
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::GT);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "10");

    // Test: WHERE key <= 100
    stmt = parser.parse("SELECT * FROM users WHERE key <= 100");
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::LE);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "100");

    // Test: WHERE key != 0
    stmt = parser.parse("SELECT * FROM users WHERE key != 0");
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::NE);
}

/**
 * Test WHERE clause with AND
 */
TEST(ParserTest, ParseWhereClauseAND) {
    Parser parser;

    auto stmt = parser.parse("SELECT * FROM users WHERE key > 10 AND key < 100");
    EXPECT_EQ(stmt.type, StatementType::SELECT);
    EXPECT_EQ(stmt.where_clause.predicates.size(), 2u);
    EXPECT_EQ(stmt.where_clause.logical_ops.size(), 1u);

    // First predicate: key > 10
    EXPECT_EQ(stmt.where_clause.predicates[0].column, "key");
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::GT);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "10");

    // Logical operator: AND
    EXPECT_EQ(stmt.where_clause.logical_ops[0], LogicalOp::AND);

    // Second predicate: key < 100
    EXPECT_EQ(stmt.where_clause.predicates[1].column, "key");
    EXPECT_EQ(stmt.where_clause.predicates[1].op, ComparisonOp::LT);
    EXPECT_EQ(stmt.where_clause.predicates[1].value, "100");
}

/**
 * Test WHERE clause with OR
 */
TEST(ParserTest, ParseWhereClauseOR) {
    Parser parser;

    auto stmt = parser.parse("SELECT * FROM users WHERE key = 1 OR key = 2");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 2u);
    EXPECT_EQ(stmt.where_clause.logical_ops.size(), 1u);
    EXPECT_EQ(stmt.where_clause.logical_ops[0], LogicalOp::OR);
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::EQ);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "1");
    EXPECT_EQ(stmt.where_clause.predicates[1].value, "2");
}

/**
 * Test WHERE clause with mixed AND/OR (three predicates)
 */
TEST(ParserTest, ParseWhereClauseMultiple) {
    Parser parser;

    auto stmt = parser.parse(
        "SELECT * FROM users WHERE key > 0 AND key < 100 AND value = Alice");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 3u);
    EXPECT_EQ(stmt.where_clause.logical_ops.size(), 2u);
    EXPECT_EQ(stmt.where_clause.logical_ops[0], LogicalOp::AND);
    EXPECT_EQ(stmt.where_clause.logical_ops[1], LogicalOp::AND);
    EXPECT_EQ(stmt.where_clause.predicates[2].column, "value");
    EXPECT_EQ(stmt.where_clause.predicates[2].value, "Alice");
}

/**
 * Test JOIN parsing
 */
TEST(ParserTest, ParseJoin) {
    Parser parser;

    auto stmt = parser.parse(
        "SELECT * FROM users JOIN orders ON users.key = orders.key");
    EXPECT_EQ(stmt.type, StatementType::SELECT);
    EXPECT_EQ(stmt.table_name, "users");
    EXPECT_TRUE(stmt.has_join);
    EXPECT_EQ(stmt.join_table, "orders");
    EXPECT_EQ(stmt.join_left_column, "key");
    EXPECT_EQ(stmt.join_right_column, "key");
}

/**
 * Test INNER JOIN parsing
 */
TEST(ParserTest, ParseInnerJoin) {
    Parser parser;

    auto stmt = parser.parse(
        "SELECT * FROM users INNER JOIN orders ON users.key = orders.key");
    EXPECT_EQ(stmt.type, StatementType::SELECT);
    EXPECT_TRUE(stmt.has_join);
    EXPECT_EQ(stmt.join_table, "orders");
    EXPECT_EQ(stmt.join_left_column, "key");
    EXPECT_EQ(stmt.join_right_column, "key");
}

/**
 * Test JOIN with WHERE clause
 */
TEST(ParserTest, ParseJoinWithWhere) {
    Parser parser;

    auto stmt = parser.parse(
        "SELECT * FROM users JOIN orders ON users.key = orders.key WHERE key > 5");
    EXPECT_TRUE(stmt.has_join);
    EXPECT_EQ(stmt.join_table, "orders");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 1u);
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::GT);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "5");
}

/**
 * Test aggregate function parsing
 */
TEST(ParserTest, ParseAggregates) {
    Parser parser;

    // Single aggregate: COUNT(*)
    auto stmt = parser.parse("SELECT COUNT(*) FROM users");
    EXPECT_EQ(stmt.aggregates.size(), 1u);
    EXPECT_EQ(stmt.aggregates[0].type, AggregateType::COUNT);
    EXPECT_EQ(stmt.aggregates[0].column, "*");

    // Multiple aggregates: COUNT(*), SUM(key), AVG(key)
    stmt = parser.parse("SELECT COUNT(*), SUM(key), AVG(key) FROM users");
    EXPECT_EQ(stmt.aggregates.size(), 3u);
    EXPECT_EQ(stmt.aggregates[0].type, AggregateType::COUNT);
    EXPECT_EQ(stmt.aggregates[1].type, AggregateType::SUM);
    EXPECT_EQ(stmt.aggregates[1].column, "key");
    EXPECT_EQ(stmt.aggregates[2].type, AggregateType::AVG);

    // MIN and MAX
    stmt = parser.parse("SELECT MIN(key), MAX(key) FROM users");
    EXPECT_EQ(stmt.aggregates.size(), 2u);
    EXPECT_EQ(stmt.aggregates[0].type, AggregateType::MIN);
    EXPECT_EQ(stmt.aggregates[1].type, AggregateType::MAX);
}

/**
 * Test GROUP BY parsing
 */
TEST(ParserTest, ParseGroupBy) {
    Parser parser;

    auto stmt = parser.parse(
        "SELECT COUNT(*) FROM users GROUP BY value");
    EXPECT_EQ(stmt.aggregates.size(), 1u);
    EXPECT_EQ(stmt.group_by_column, "value");
}

/**
 * Test ORDER BY parsing (ASC and DESC)
 */
TEST(ParserTest, ParseOrderBy) {
    Parser parser;

    // ORDER BY key (default ASC)
    auto stmt = parser.parse("SELECT * FROM users ORDER BY key");
    EXPECT_EQ(stmt.order_by_column, "key");
    EXPECT_TRUE(stmt.order_ascending);

    // ORDER BY key ASC
    stmt = parser.parse("SELECT * FROM users ORDER BY key ASC");
    EXPECT_EQ(stmt.order_by_column, "key");
    EXPECT_TRUE(stmt.order_ascending);

    // ORDER BY key DESC
    stmt = parser.parse("SELECT * FROM users ORDER BY key DESC");
    EXPECT_EQ(stmt.order_by_column, "key");
    EXPECT_FALSE(stmt.order_ascending);

    // ORDER BY value DESC
    stmt = parser.parse("SELECT * FROM users ORDER BY value DESC");
    EXPECT_EQ(stmt.order_by_column, "value");
    EXPECT_FALSE(stmt.order_ascending);
}

/**
 * Test LIMIT parsing
 */
TEST(ParserTest, ParseLimit) {
    Parser parser;

    auto stmt = parser.parse("SELECT * FROM users LIMIT 10");
    EXPECT_EQ(stmt.limit_count, 10u);

    // LIMIT with ORDER BY
    stmt = parser.parse("SELECT * FROM users ORDER BY key DESC LIMIT 5");
    EXPECT_EQ(stmt.order_by_column, "key");
    EXPECT_FALSE(stmt.order_ascending);
    EXPECT_EQ(stmt.limit_count, 5u);
}

/**
 * Test UPDATE parsing with complex WHERE
 */
TEST(ParserTest, ParseUpdateWithWhere) {
    Parser parser;

    auto stmt = parser.parse(
        "UPDATE users SET value = NewVal WHERE key > 5 AND key < 25");
    EXPECT_EQ(stmt.type, StatementType::UPDATE);
    EXPECT_EQ(stmt.table_name, "users");
    EXPECT_EQ(stmt.update_value, "NewVal");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 2u);
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::GT);
    EXPECT_EQ(stmt.where_clause.predicates[1].op, ComparisonOp::LT);
    EXPECT_EQ(stmt.where_clause.logical_ops[0], LogicalOp::AND);
}

/**
 * Test DELETE parsing with complex WHERE
 */
TEST(ParserTest, ParseDeleteWithWhere) {
    Parser parser;

    auto stmt = parser.parse(
        "DELETE FROM users WHERE key >= 10 AND key <= 20");
    EXPECT_EQ(stmt.type, StatementType::DELETE);
    EXPECT_EQ(stmt.table_name, "users");
    EXPECT_EQ(stmt.where_clause.predicates.size(), 2u);
    EXPECT_EQ(stmt.where_clause.predicates[0].op, ComparisonOp::GE);
    EXPECT_EQ(stmt.where_clause.predicates[0].value, "10");
    EXPECT_EQ(stmt.where_clause.predicates[1].op, ComparisonOp::LE);
    EXPECT_EQ(stmt.where_clause.predicates[1].value, "20");
}

// ============================================================================
// EXECUTOR: FILTER TESTS
// ============================================================================

/**
 * Test filter execution with single predicate
 */
TEST_F(QueryTestBase, ExecuteFilterSinglePredicate) {
    Executor executor(table_);

    // Build plan: FilterPlan(key > 5) -> SeqScan("users")
    WhereClause where;
    where.predicates.push_back(Predicate("key", ComparisonOp::GT, "5"));

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto filter = std::make_shared<FilterPlan>(where);
    filter->addChild(scan);

    ResultSet result = executor.execute(filter);

    ASSERT_TRUE(result.success);
    // Keys > 5: 10, 20, 30 (3 rows)
    EXPECT_EQ(result.rows.size(), 3u);
    for (const auto& row : result.rows) {
        EXPECT_GT(row.key, 5);
    }
}

/**
 * Test filter execution with AND predicate
 */
TEST_F(QueryTestBase, ExecuteFilterANDPredicate) {
    Executor executor(table_);

    // Build plan: FilterPlan(key >= 2 AND key <= 4) -> SeqScan
    WhereClause where;
    where.predicates.push_back(Predicate("key", ComparisonOp::GE, "2"));
    where.logical_ops.push_back(LogicalOp::AND);
    where.predicates.push_back(Predicate("key", ComparisonOp::LE, "4"));

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto filter = std::make_shared<FilterPlan>(where);
    filter->addChild(scan);

    ResultSet result = executor.execute(filter);

    ASSERT_TRUE(result.success);
    // Keys 2, 3, 4 -> 3 rows
    EXPECT_EQ(result.rows.size(), 3u);
}

/**
 * Test filter execution with OR predicate
 */
TEST_F(QueryTestBase, ExecuteFilterORPredicate) {
    Executor executor(table_);

    // Build plan: FilterPlan(key = 1 OR key = 5) -> SeqScan
    WhereClause where;
    where.predicates.push_back(Predicate("key", ComparisonOp::EQ, "1"));
    where.logical_ops.push_back(LogicalOp::OR);
    where.predicates.push_back(Predicate("key", ComparisonOp::EQ, "5"));

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto filter = std::make_shared<FilterPlan>(where);
    filter->addChild(scan);

    ResultSet result = executor.execute(filter);

    ASSERT_TRUE(result.success);
    // Keys 1 and 5 -> 2 rows
    EXPECT_EQ(result.rows.size(), 2u);
}

/**
 * Test filter on value column
 */
TEST_F(QueryTestBase, ExecuteFilterOnValue) {
    Executor executor(table_);

    // Build plan: FilterPlan(value = "Alice") -> SeqScan
    WhereClause where;
    where.predicates.push_back(Predicate("value", ComparisonOp::EQ, "Alice"));

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto filter = std::make_shared<FilterPlan>(where);
    filter->addChild(scan);

    ResultSet result = executor.execute(filter);

    ASSERT_TRUE(result.success);
    // Alice at keys 1 and 10 -> 2 rows
    EXPECT_EQ(result.rows.size(), 2u);
    for (const auto& row : result.rows) {
        EXPECT_EQ(row.value, "Alice");
    }
}

// ============================================================================
// EXECUTOR: JOIN TESTS
// ============================================================================

/**
 * Test hash join execution
 */
TEST_F(JoinTestBase, ExecuteHashJoin) {
    std::unordered_map<std::string, Table*> tables = {
        {"users", users_table_},
        {"orders", orders_table_}
    };
    Executor executor(tables);

    // Build plan: HashJoin(key, key)
    //   Left: SeqScan(users)   -> {1,Alice}, {2,Bob}, {3,Charlie}
    //   Right: SeqScan(orders) -> {1,Order_A}, {2,Order_C}
    auto left_scan = std::make_shared<SeqScanPlan>("users");
    auto right_scan = std::make_shared<SeqScanPlan>("orders");
    auto join = std::make_shared<HashJoinPlan>("key", "key");
    join->addChild(left_scan);
    join->addChild(right_scan);

    ResultSet result = executor.execute(join);

    ASSERT_TRUE(result.success);
    // User 1 matches Order 1, User 2 matches Order 2 -> 2 rows
    EXPECT_EQ(result.rows.size(), 2u);

    // Verify join results contain data from both tables
    for (const auto& row : result.rows) {
        EXPECT_TRUE(row.key == 1 || row.key == 2);
        // Value should contain "|" separator from combined row
        EXPECT_NE(row.value.find("|"), std::string::npos);
    }
}

/**
 * Test nested loop join execution
 */
TEST_F(JoinTestBase, ExecuteNestedLoopJoin) {
    std::unordered_map<std::string, Table*> tables = {
        {"users", users_table_},
        {"orders", orders_table_}
    };
    Executor executor(tables);

    auto left_scan = std::make_shared<SeqScanPlan>("users");
    auto right_scan = std::make_shared<SeqScanPlan>("orders");
    auto join = std::make_shared<NestedLoopJoinPlan>("key", "key");
    join->addChild(left_scan);
    join->addChild(right_scan);

    ResultSet result = executor.execute(join);

    ASSERT_TRUE(result.success);
    // Same as hash join: 2 matching rows
    EXPECT_EQ(result.rows.size(), 2u);
}

// ============================================================================
// EXECUTOR: AGGREGATE TESTS
// ============================================================================

/**
 * Test COUNT(*) aggregation
 */
TEST_F(QueryTestBase, ExecuteAggregateCount) {
    Executor executor(table_);

    std::vector<AggregateFunc> funcs = {AggregateFunc(AggregateType::COUNT, "*")};
    auto scan = std::make_shared<SeqScanPlan>("users");
    auto agg = std::make_shared<AggregatePlan>(funcs);
    agg->addChild(scan);

    ResultSet result = executor.execute(agg);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // 8 rows in test data -> count = 8
    EXPECT_EQ(result.rows[0].key, 8);
    EXPECT_EQ(result.rows[0].value, "8");
}

/**
 * Test SUM(key) aggregation
 */
TEST_F(QueryTestBase, ExecuteAggregateSum) {
    Executor executor(table_);

    std::vector<AggregateFunc> funcs = {AggregateFunc(AggregateType::SUM, "key")};
    auto scan = std::make_shared<SeqScanPlan>("users");
    auto agg = std::make_shared<AggregatePlan>(funcs);
    agg->addChild(scan);

    ResultSet result = executor.execute(agg);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // Sum of keys: 1+2+3+4+5+10+20+30 = 75
    EXPECT_EQ(result.rows[0].key, 75);
}

/**
 * Test MIN(key) and MAX(key) aggregation
 */
TEST_F(QueryTestBase, ExecuteAggregateMinMax) {
    Executor executor(table_);

    std::vector<AggregateFunc> funcs = {
        AggregateFunc(AggregateType::MIN, "key"),
        AggregateFunc(AggregateType::MAX, "key")
    };
    auto scan = std::make_shared<SeqScanPlan>("users");
    auto agg = std::make_shared<AggregatePlan>(funcs);
    agg->addChild(scan);

    ResultSet result = executor.execute(agg);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // MIN = 1, MAX = 30
    EXPECT_EQ(result.rows[0].value, "1,30");
}

/**
 * Test multiple aggregates: COUNT(*), SUM(key), AVG(key)
 */
TEST_F(QueryTestBase, ExecuteMultipleAggregates) {
    Executor executor(table_);

    std::vector<AggregateFunc> funcs = {
        AggregateFunc(AggregateType::COUNT, "*"),
        AggregateFunc(AggregateType::SUM, "key"),
        AggregateFunc(AggregateType::AVG, "key")
    };
    auto scan = std::make_shared<SeqScanPlan>("users");
    auto agg = std::make_shared<AggregatePlan>(funcs);
    agg->addChild(scan);

    ResultSet result = executor.execute(agg);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // count=8, sum=75, avg=75/8=9.375
    // Value format: "8,75,9.375"
    EXPECT_NE(result.rows[0].value.find("8"), std::string::npos);
    EXPECT_NE(result.rows[0].value.find("75"), std::string::npos);
}

/**
 * Test GROUP BY with COUNT(*)
 */
TEST_F(QueryTestBase, ExecuteGroupByCount) {
    Executor executor(table_);

    std::vector<AggregateFunc> funcs = {AggregateFunc(AggregateType::COUNT, "*")};
    auto scan = std::make_shared<SeqScanPlan>("users");
    auto agg = std::make_shared<AggregatePlan>(funcs, "value");
    agg->addChild(scan);

    ResultSet result = executor.execute(agg);

    ASSERT_TRUE(result.success);
    // Groups: Alice(2), Bob(2), Charlie(2), David(1), Eve(1) -> 5 groups
    EXPECT_EQ(result.rows.size(), 5u);

    // Check that each group has the right count
    for (const auto& row : result.rows) {
        // Value format: "GroupName:count"
        if (row.value.find("Alice") != std::string::npos) {
            EXPECT_NE(row.value.find(":2"), std::string::npos);
        }
        if (row.value.find("David") != std::string::npos) {
            EXPECT_NE(row.value.find(":1"), std::string::npos);
        }
    }
}

// ============================================================================
// EXECUTOR: SORT TESTS
// ============================================================================

/**
 * Test sort by key ascending
 */
TEST_F(QueryTestBase, ExecuteSortKeyAsc) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto sort = std::make_shared<SortPlan>("key", true);
    sort->addChild(scan);

    ResultSet result = executor.execute(sort);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 8u);

    // Verify ascending order
    for (size_t i = 1; i < result.rows.size(); ++i) {
        EXPECT_LE(result.rows[i - 1].key, result.rows[i].key);
    }
    EXPECT_EQ(result.rows[0].key, 1);
    EXPECT_EQ(result.rows[7].key, 30);
}

/**
 * Test sort by key descending
 */
TEST_F(QueryTestBase, ExecuteSortKeyDesc) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto sort = std::make_shared<SortPlan>("key", false);
    sort->addChild(scan);

    ResultSet result = executor.execute(sort);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 8u);

    // Verify descending order
    for (size_t i = 1; i < result.rows.size(); ++i) {
        EXPECT_GE(result.rows[i - 1].key, result.rows[i].key);
    }
    EXPECT_EQ(result.rows[0].key, 30);
    EXPECT_EQ(result.rows[7].key, 1);
}

/**
 * Test sort by value
 */
TEST_F(QueryTestBase, ExecuteSortValue) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto sort = std::make_shared<SortPlan>("value", true);
    sort->addChild(scan);

    ResultSet result = executor.execute(sort);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 8u);

    // Verify lexicographic ascending order
    for (size_t i = 1; i < result.rows.size(); ++i) {
        EXPECT_LE(result.rows[i - 1].value, result.rows[i].value);
    }
}

// ============================================================================
// EXECUTOR: LIMIT TESTS
// ============================================================================

/**
 * Test LIMIT on sorted results
 */
TEST_F(QueryTestBase, ExecuteLimit) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto sort = std::make_shared<SortPlan>("key", true);
    sort->addChild(scan);
    auto limit = std::make_shared<LimitPlan>(3);
    limit->addChild(sort);

    ResultSet result = executor.execute(limit);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 3u);
    // First 3 sorted by key ASC: 1, 2, 3
    EXPECT_EQ(result.rows[0].key, 1);
    EXPECT_EQ(result.rows[1].key, 2);
    EXPECT_EQ(result.rows[2].key, 3);
}

/**
 * Test LIMIT larger than result set
 */
TEST_F(QueryTestBase, ExecuteLimitLargerThanResult) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto limit = std::make_shared<LimitPlan>(100);
    limit->addChild(scan);

    ResultSet result = executor.execute(limit);

    ASSERT_TRUE(result.success);
    // Only 8 rows in table, limit 100 -> 8 rows
    EXPECT_EQ(result.rows.size(), 8u);
}

/**
 * Test LIMIT 1
 */
TEST_F(QueryTestBase, ExecuteLimitOne) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto sort = std::make_shared<SortPlan>("key", false);  // DESC
    sort->addChild(scan);
    auto limit = std::make_shared<LimitPlan>(1);
    limit->addChild(sort);

    ResultSet result = executor.execute(limit);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // Largest key = 30
    EXPECT_EQ(result.rows[0].key, 30);
}

// ============================================================================
// EXECUTOR: UPDATE AND DELETE TESTS
// ============================================================================

/**
 * Test UPDATE with WHERE clause (range predicate)
 */
TEST_F(QueryTestBase, ExecuteUpdateWithWhere) {
    Executor executor(table_);

    // UPDATE users SET value = 'Updated' WHERE key > 5
    WhereClause where;
    where.predicates.push_back(Predicate("key", ComparisonOp::GT, "5"));

    auto plan = std::make_shared<UpdatePlan>("users", where, "Updated");
    ResultSet result = executor.execute(plan);

    ASSERT_TRUE(result.success);
    // Keys > 5: 10, 20, 30 -> 3 rows updated
    EXPECT_EQ(result.rows_affected, 3u);

    // Verify updates
    auto val10 = table_->get(10);
    ASSERT_TRUE(val10.has_value());
    EXPECT_EQ(val10.value(), "Updated");

    auto val20 = table_->get(20);
    ASSERT_TRUE(val20.has_value());
    EXPECT_EQ(val20.value(), "Updated");

    // Key 5 should NOT be updated
    auto val5 = table_->get(5);
    ASSERT_TRUE(val5.has_value());
    EXPECT_EQ(val5.value(), "Eve");
}

/**
 * Test DELETE with WHERE clause (range predicate)
 */
TEST_F(QueryTestBase, ExecuteDeleteWithWhere) {
    Executor executor(table_);

    // DELETE FROM users WHERE key >= 10 AND key <= 20
    WhereClause where;
    where.predicates.push_back(Predicate("key", ComparisonOp::GE, "10"));
    where.logical_ops.push_back(LogicalOp::AND);
    where.predicates.push_back(Predicate("key", ComparisonOp::LE, "20"));

    auto plan = std::make_shared<DeletePlan>("users", where);
    ResultSet result = executor.execute(plan);

    ASSERT_TRUE(result.success);
    // Keys 10 and 20 match -> 2 rows deleted
    EXPECT_EQ(result.rows_affected, 2u);

    // Verify deletions
    EXPECT_FALSE(table_->get(10).has_value());
    EXPECT_FALSE(table_->get(20).has_value());

    // Others should remain
    EXPECT_TRUE(table_->get(1).has_value());
    EXPECT_TRUE(table_->get(5).has_value());
    EXPECT_TRUE(table_->get(30).has_value());
}

/**
 * Test UPDATE with single key (legacy path)
 */
TEST_F(QueryTestBase, ExecuteUpdateSingleKey) {
    Executor executor(table_);

    auto plan = std::make_shared<UpdatePlan>("users", 3, "NewCharlie");
    ResultSet result = executor.execute(plan);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows_affected, 1u);

    auto val = table_->get(3);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(val.value(), "NewCharlie");
}

/**
 * Test DELETE with single key (legacy path)
 */
TEST_F(QueryTestBase, ExecuteDeleteSingleKey) {
    Executor executor(table_);

    auto plan = std::make_shared<DeletePlan>("users", 3);
    ResultSet result = executor.execute(plan);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows_affected, 1u);
    EXPECT_FALSE(table_->get(3).has_value());
}

// ============================================================================
// END-TO-END TESTS
// ============================================================================

/**
 * Test full pipeline: Parse -> Optimize -> Execute for SELECT with WHERE
 */
TEST_F(QueryTestBase, EndToEndSelectWhere) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("SELECT * FROM users WHERE key > 10");
    ASSERT_EQ(stmt.type, StatementType::SELECT);

    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);

    // Keys > 10: 20, 30 -> 2 rows
    EXPECT_EQ(result.rows.size(), 2u);
    for (const auto& row : result.rows) {
        EXPECT_GT(row.key, 10);
    }
}

/**
 * Test full pipeline: SELECT with ORDER BY and LIMIT
 */
TEST_F(QueryTestBase, EndToEndSelectOrderByLimit) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("SELECT * FROM users ORDER BY key DESC LIMIT 3");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 3u);

    // Top 3 keys descending: 30, 20, 10
    EXPECT_EQ(result.rows[0].key, 30);
    EXPECT_EQ(result.rows[1].key, 20);
    EXPECT_EQ(result.rows[2].key, 10);
}

/**
 * Test full pipeline: SELECT with index scan (key = value)
 */
TEST_F(QueryTestBase, EndToEndIndexScan) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("SELECT * FROM users WHERE key = 3");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    // Optimizer should choose IndexScan for key = value
    EXPECT_EQ(plan->getType(), PlanType::INDEX_SCAN);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    EXPECT_EQ(result.rows[0].key, 3);
    EXPECT_EQ(result.rows[0].value, "Charlie");
}

/**
 * Test full pipeline: SELECT COUNT(*), SUM(key) FROM users
 */
TEST_F(QueryTestBase, EndToEndAggregate) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("SELECT COUNT(*), SUM(key) FROM users");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 1u);
    // count=8, sum=75
    EXPECT_NE(result.rows[0].value.find("8"), std::string::npos);
    EXPECT_NE(result.rows[0].value.find("75"), std::string::npos);
}

/**
 * Test full pipeline: INSERT
 */
TEST_F(QueryTestBase, EndToEndInsert) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("INSERT INTO users VALUES (100, TestUser)");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows_affected, 1u);

    // Verify insertion
    auto val = table_->get(100);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(val.value(), "TestUser");
}

/**
 * Test full pipeline: UPDATE with complex WHERE
 */
TEST_F(QueryTestBase, EndToEndUpdateWhere) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("UPDATE users SET value = NewValue WHERE key > 4 AND key < 11");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    // Keys 5 and 10 match -> 2 rows updated
    EXPECT_EQ(result.rows_affected, 2u);

    EXPECT_EQ(table_->get(5).value(), "NewValue");
    EXPECT_EQ(table_->get(10).value(), "NewValue");
    // Key 4 should not be updated
    EXPECT_EQ(table_->get(4).value(), "David");
}

/**
 * Test full pipeline: DELETE with complex WHERE
 */
TEST_F(QueryTestBase, EndToEndDeleteWhere) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse("DELETE FROM users WHERE key >= 20");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);
    // Keys 20 and 30 match -> 2 rows deleted
    EXPECT_EQ(result.rows_affected, 2u);

    EXPECT_FALSE(table_->get(20).has_value());
    EXPECT_FALSE(table_->get(30).has_value());
    EXPECT_TRUE(table_->get(10).has_value());
}

/**
 * Test full pipeline: SELECT with WHERE range and ORDER BY
 */
TEST_F(QueryTestBase, EndToEndSelectWhereOrderBy) {
    Parser parser;
    Optimizer optimizer;
    Executor executor(table_);

    auto stmt = parser.parse(
        "SELECT * FROM users WHERE key >= 3 AND key <= 20 ORDER BY key DESC");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);

    // Keys in [3, 20]: 3, 4, 5, 10, 20 -> 5 rows, sorted DESC
    EXPECT_EQ(result.rows.size(), 5u);
    EXPECT_EQ(result.rows[0].key, 20);
    EXPECT_EQ(result.rows[4].key, 3);

    // Verify descending order
    for (size_t i = 1; i < result.rows.size(); ++i) {
        EXPECT_GE(result.rows[i - 1].key, result.rows[i].key);
    }
}

/**
 * Test full pipeline: JOIN between two tables
 */
TEST_F(JoinTestBase, EndToEndJoin) {
    Parser parser;
    Optimizer optimizer;

    std::unordered_map<std::string, Table*> tables = {
        {"users", users_table_},
        {"orders", orders_table_}
    };
    Executor executor(tables);

    auto stmt = parser.parse(
        "SELECT * FROM users JOIN orders ON users.key = orders.key");
    auto plan = optimizer.optimize(stmt);
    ASSERT_NE(plan, nullptr);

    ResultSet result = executor.execute(plan);
    ASSERT_TRUE(result.success);

    // User 1 matches Order 1, User 2 matches Order 2 -> 2 rows
    EXPECT_EQ(result.rows.size(), 2u);
}

// ============================================================================
// PROJECTION TESTS
// ============================================================================

/**
 * Test projection to select specific columns
 */
TEST_F(QueryTestBase, ExecuteProjectionKeyOnly) {
    Executor executor(table_);

    auto scan = std::make_shared<SeqScanPlan>("users");
    auto project = std::make_shared<ProjectionPlan>(
        std::vector<std::string>{"key"});
    project->addChild(scan);

    ResultSet result = executor.execute(project);

    ASSERT_TRUE(result.success);
    EXPECT_EQ(result.rows.size(), 8u);
    // Projected rows should have key set but value cleared
    for (const auto& row : result.rows) {
        EXPECT_NE(row.key, 0);  // key should be preserved
        EXPECT_TRUE(row.value.empty());  // value should be cleared
    }
}

} // namespace minidb
