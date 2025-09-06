/**
 * ============================================================================
 * FILE: parser.h
 * ============================================================================
 * PURPOSE:
 *   SQL Parser - Converts SQL text strings into structured Abstract Syntax
 *   Trees (AST) that can be processed by the query optimizer and executor.
 *
 * WHAT YOU'LL LEARN:
 *   - How SQL parsing works (lexical analysis, syntax analysis)
 *   - Abstract Syntax Tree (AST) representation
 *   - Tokenization and pattern matching
 *   - Parser design for database query languages
 *   - WHERE clause parsing with complex predicates (AND, OR, comparisons)
 *   - JOIN parsing with ON conditions
 *   - Aggregate function parsing (COUNT, SUM, AVG, MIN, MAX)
 *   - GROUP BY and ORDER BY clause parsing
 *
 * KEY CONCEPTS:
 *
 * 1. SQL PARSING PIPELINE:
 *    SQL String -> Tokenizer -> Parser -> AST -> Optimizer -> Executor
 *
 *    EXAMPLE:
 *      "SELECT * FROM users WHERE key > 10 AND key < 100 ORDER BY key"
 *        | Tokenize
 *      ["SELECT", "*", "FROM", "users", "WHERE", "key", ">", "10", ...]
 *        | Parse
 *      ParsedStatement{type=SELECT, table="users",
 *                      where_clause={key>10 AND key<100},
 *                      order_by="key", order_asc=true}
 *        | Optimize
 *      SortPlan -> FilterPlan -> SeqScanPlan
 *        | Execute
 *      ResultSet{rows=[...]}
 *
 * 2. SUPPORTED SQL SUBSET:
 *    Simple key-value operations (for learning):
 *      SELECT * FROM table WHERE key = value
 *      SELECT * FROM table WHERE key > 10 AND key < 100
 *      SELECT * FROM t1 JOIN t2 ON t1.key = t2.key
 *      SELECT COUNT(*), SUM(key), AVG(key) FROM table
 *      SELECT * FROM table GROUP BY value
 *      SELECT * FROM table ORDER BY key [ASC|DESC]
 *      INSERT INTO table VALUES (key, value)
 *      UPDATE table SET value = newval WHERE key > 10
 *      DELETE FROM table WHERE key > 10 AND value = 'old'
 *
 * 3. PARSER TYPES:
 *    - Recursive Descent (our approach - simple, hand-written)
 *    - LL/LR Parser (table-driven, generated from grammar)
 *    - Parser Combinators (functional approach)
 *    - Production: Often use parser generators (yacc/bison, ANTLR)
 *
 * PRODUCTION DATABASE COMPARISON:
 *
 * PostgreSQL:
 *   - Parser: Bison-generated (src/backend/parser/gram.y)
 *   - ~15,000 lines of grammar rules
 *   - Full SQL:2016 standard support
 *
 * MySQL:
 *   - Parser: Custom Bison (sql/sql_yacc.yy)
 *   - ~20,000 lines of grammar
 *
 * Our Approach:
 *   - Hand-written recursive descent
 *   - Educational, supports core SQL features
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "query/plan.h"
#include <string>
#include <memory>
#include <vector>

namespace minidb {

// ============================================================================
// STATEMENT TYPES
// ============================================================================

/**
 * SQL statement type enumeration
 *
 * CATEGORIES:
 *   - DML (Data Manipulation): SELECT, INSERT, UPDATE, DELETE
 *   - DDL (Data Definition): CREATE, DROP (not supported yet)
 *   - DCL (Data Control): GRANT, REVOKE (not supported)
 *   - TCL (Transaction Control): BEGIN, COMMIT (handled by TransactionManager)
 */
enum class StatementType {
    INVALID,    // Parse error or unsupported statement
    SELECT,     // Query data (read)
    INSERT,     // Add new data
    UPDATE,     // Modify existing data
    DELETE      // Remove data
};

// ============================================================================
// ABSTRACT SYNTAX TREE (AST)
// ============================================================================

/**
 * ParsedStatement - Abstract Syntax Tree for a SQL statement
 *
 * DESIGN:
 *   Struct containing all information from SQL statement.
 *   Different fields used depending on statement type.
 *
 * EXAMPLE 1: Simple SELECT
 *   SQL: "SELECT * FROM users WHERE key = 42"
 *   AST: {
 *     type = SELECT,
 *     table_name = "users",
 *     where_clause = {predicates: [{key, EQ, "42"}]}
 *   }
 *
 * EXAMPLE 2: Complex SELECT with JOIN
 *   SQL: "SELECT * FROM users JOIN orders ON users.key = orders.key
 *         WHERE users.key > 10 ORDER BY key"
 *   AST: {
 *     type = SELECT,
 *     table_name = "users",
 *     has_join = true,
 *     join_table = "orders",
 *     join_left_column = "key",
 *     join_right_column = "key",
 *     where_clause = {predicates: [{key, GT, "10"}]},
 *     order_by_column = "key",
 *     order_ascending = true
 *   }
 *
 * EXAMPLE 3: Aggregate SELECT
 *   SQL: "SELECT COUNT(*), SUM(key) FROM users GROUP BY value"
 *   AST: {
 *     type = SELECT,
 *     table_name = "users",
 *     aggregates = [{COUNT, "*"}, {SUM, "key"}],
 *     group_by_column = "value"
 *   }
 *
 * EXAMPLE 4: INSERT
 *   SQL: "INSERT INTO users VALUES (10, 'Alice')"
 *   AST: {type=INSERT, table_name="users", insert_key=10, insert_value="Alice"}
 *
 * EXAMPLE 5: UPDATE with WHERE
 *   SQL: "UPDATE users SET value = 'Bob' WHERE key > 5 AND key < 20"
 *   AST: {
 *     type = UPDATE,
 *     table_name = "users",
 *     update_value = "Bob",
 *     where_clause = {predicates: [{key, GT, "5"}, {key, LT, "20"}],
 *                     logical_ops: [AND]}
 *   }
 */
struct ParsedStatement {
    /**
     * Statement type (SELECT, INSERT, UPDATE, DELETE)
     */
    StatementType type;

    /**
     * Primary table name (used by all statement types)
     */
    std::string table_name;

    // ========================================================================
    // SELECT-SPECIFIC FIELDS
    // ========================================================================

    /**
     * Columns to select (e.g., ["*"], ["key"], ["key", "value"])
     * If empty, defaults to ["*"]
     */
    std::vector<std::string> select_columns;

    /**
     * Aggregate functions (e.g., COUNT(*), SUM(key), AVG(key))
     * Empty if no aggregates in SELECT
     */
    std::vector<AggregateFunc> aggregates;

    /**
     * GROUP BY column (empty string if no GROUP BY)
     */
    std::string group_by_column;

    /**
     * ORDER BY column (empty string if no ORDER BY)
     */
    std::string order_by_column;

    /**
     * ORDER BY direction: true = ASC (default), false = DESC
     */
    bool order_ascending;

    /**
     * LIMIT count (0 means no LIMIT clause)
     *
     * EXAMPLE:
     *   SELECT * FROM users LIMIT 10  -> limit_count = 10
     *   SELECT * FROM users           -> limit_count = 0 (no limit)
     */
    size_t limit_count;

    // ========================================================================
    // JOIN-SPECIFIC FIELDS
    // ========================================================================

    /**
     * Whether this SELECT has a JOIN clause
     */
    bool has_join;

    /**
     * Table to join with (empty if no JOIN)
     */
    std::string join_table;

    /**
     * Left table column for JOIN ON condition
     * Example: "users.key" -> join_left_column = "key"
     */
    std::string join_left_column;

    /**
     * Right table column for JOIN ON condition
     * Example: "orders.key" -> join_right_column = "key"
     */
    std::string join_right_column;

    // ========================================================================
    // INSERT-SPECIFIC FIELDS
    // ========================================================================

    /**
     * Key to insert (primary key)
     */
    int64_t insert_key;

    /**
     * Value to insert
     */
    std::string insert_value;

    // ========================================================================
    // WHERE CLAUSE (used by SELECT, UPDATE, DELETE)
    // ========================================================================

    /**
     * Complex WHERE clause with multiple predicates and AND/OR logic
     *
     * REPLACES the old where_key field for enhanced predicate support.
     * Supports: =, !=, <, <=, >, >=, AND, OR
     *
     * EXAMPLES:
     *   WHERE key = 42           -> single predicate
     *   WHERE key > 10 AND key < 100  -> two predicates with AND
     *   WHERE key = 1 OR key = 2      -> two predicates with OR
     *   WHERE key > 0 AND value = 'x' -> mixed column predicates
     */
    WhereClause where_clause;

    /**
     * Legacy where_key field for backward compatibility
     * Used when WHERE clause is a simple "key = value"
     */
    int64_t where_key;

    // ========================================================================
    // UPDATE-SPECIFIC FIELDS
    // ========================================================================

    /**
     * New value for UPDATE SET clause
     */
    std::string update_value;

    /**
     * Default constructor - initializes to INVALID statement
     */
    ParsedStatement()
        : type(StatementType::INVALID),
          order_ascending(true),
          limit_count(0),
          has_join(false),
          insert_key(0),
          where_key(0) {}
};

// ============================================================================
// PARSER CLASS
// ============================================================================

/**
 * Parser - Converts SQL strings to ParsedStatement AST
 *
 * ALGORITHM (Recursive Descent):
 *   1. Tokenize: Split SQL into words/symbols
 *   2. Identify statement type (first token: SELECT/INSERT/etc.)
 *   3. Match pattern for that statement type
 *   4. Extract fields (table name, WHERE clause, JOIN, etc.)
 *   5. Return ParsedStatement
 *
 * ENHANCED CAPABILITIES:
 *   - WHERE clause with comparison operators: =, !=, <, <=, >, >=
 *   - WHERE clause with logical operators: AND, OR
 *   - JOIN with ON clause
 *   - GROUP BY clause
 *   - ORDER BY clause with ASC/DESC
 *   - Aggregate functions: COUNT(), SUM(), AVG(), MIN(), MAX()
 *
 * THREAD SAFETY:
 *   - Stateless (no member variables)
 *   - Safe to use from multiple threads
 *   - Each parse() call is independent
 */
class Parser {
public:
    Parser() = default;

    /**
     * Parse a SQL statement into AST
     *
     * PARAMETERS:
     *   sql: SQL string to parse
     *
     * RETURNS:
     *   ParsedStatement with extracted information
     *   If parse fails: type=INVALID
     *
     * EXAMPLES:
     *
     *   // Simple SELECT
     *   auto stmt = parser.parse("SELECT * FROM users WHERE key = 42");
     *
     *   // Complex WHERE
     *   stmt = parser.parse("SELECT * FROM users WHERE key > 10 AND key < 100");
     *
     *   // JOIN
     *   stmt = parser.parse("SELECT * FROM users JOIN orders ON users.key = orders.key");
     *
     *   // Aggregate with GROUP BY
     *   stmt = parser.parse("SELECT COUNT(*), SUM(key) FROM users GROUP BY value");
     *
     *   // ORDER BY
     *   stmt = parser.parse("SELECT * FROM users ORDER BY key DESC");
     *
     *   // UPDATE with complex WHERE
     *   stmt = parser.parse("UPDATE users SET value = 'new' WHERE key > 5");
     *
     *   // DELETE with complex WHERE
     *   stmt = parser.parse("DELETE FROM users WHERE key >= 10 AND key <= 20");
     *
     * TIME COMPLEXITY: O(n) where n = length of SQL string
     */
    ParsedStatement parse(const std::string& sql);

private:
    // ========================================================================
    // TOKENIZATION
    // ========================================================================

    /**
     * Tokenize SQL string into words and symbols
     *
     * ENHANCED:
     *   - Handles comparison operators: !=, <=, >=, <, >, =
     *   - Preserves multi-character operators as single tokens
     *   - Handles parentheses, commas, dots as separate tokens
     *   - Preserves quoted strings
     *
     * EXAMPLE:
     *   "SELECT * FROM users WHERE key >= 10 AND key != 0"
     *     |
     *   ["SELECT", "*", "FROM", "users", "WHERE", "key", ">=", "10",
     *    "AND", "key", "!=", "0"]
     */
    std::vector<std::string> tokenize(const std::string& sql);

    // ========================================================================
    // STATEMENT PARSERS
    // ========================================================================

    ParsedStatement parseSelect(const std::vector<std::string>& tokens);
    ParsedStatement parseInsert(const std::vector<std::string>& tokens);
    ParsedStatement parseUpdate(const std::vector<std::string>& tokens);
    ParsedStatement parseDelete(const std::vector<std::string>& tokens);

    // ========================================================================
    // CLAUSE PARSERS
    // ========================================================================

    /**
     * Parse a WHERE clause starting at given token index
     *
     * ALGORITHM:
     *   1. Expect token at pos to be "WHERE" (already verified by caller)
     *   2. Parse first predicate: column op value
     *   3. Check for AND/OR
     *   4. If found, parse next predicate
     *   5. Repeat until no more AND/OR
     *
     * PARAMETERS:
     *   tokens: Full token list
     *   pos: Index of first token AFTER "WHERE" keyword
     *   where_clause: Output WHERE clause to populate
     *
     * RETURNS:
     *   Index of first token after the WHERE clause
     *
     * EXAMPLES:
     *   "WHERE key = 42"           -> pos after: points past "42"
     *   "WHERE key > 10 AND k < 100" -> pos after: points past "100"
     *   "WHERE key > 10 ORDER BY key" -> pos after: points to "ORDER"
     */
    size_t parseWhereClause(const std::vector<std::string>& tokens,
                            size_t pos, WhereClause& where_clause);

    /**
     * Parse a single predicate: column op value
     *
     * ALGORITHM:
     *   1. Read column name (may include table prefix: "users.key" -> "key")
     *   2. Read comparison operator (=, !=, <, <=, >, >=)
     *   3. Read value (number or string)
     *
     * RETURNS:
     *   Index of first token after the predicate
     */
    size_t parsePredicate(const std::vector<std::string>& tokens,
                          size_t pos, Predicate& predicate);

    /**
     * Parse SELECT column list (before FROM)
     *
     * HANDLES:
     *   - "*" (all columns)
     *   - "key", "value" (specific columns)
     *   - "COUNT(*)", "SUM(key)", "AVG(key)", "MIN(key)", "MAX(key)"
     *
     * RETURNS:
     *   Index of the FROM keyword
     */
    size_t parseSelectColumns(const std::vector<std::string>& tokens,
                              size_t pos, ParsedStatement& stmt);

    /**
     * Try to parse a column name, stripping optional table prefix
     *
     * EXAMPLES:
     *   "key"          -> "key"
     *   "users.key"    -> "key"   (parsed as "users" "." "key")
     *   "t1.value"     -> "value" (parsed as "t1" "." "value")
     */
    std::string parseColumnName(const std::vector<std::string>& tokens,
                                size_t& pos);

    // ========================================================================
    // HELPER FUNCTIONS
    // ========================================================================

    /**
     * Convert a comparison operator string to ComparisonOp enum
     *
     * HANDLES: "=", "!=", "<", "<=", ">", ">="
     *
     * RETURNS: true if valid operator found, false otherwise
     */
    bool parseComparisonOp(const std::string& token, ComparisonOp& op);

    /**
     * Check if a token is a SQL keyword (case-insensitive)
     *
     * KEYWORDS: SELECT, FROM, WHERE, JOIN, ON, GROUP, ORDER, BY,
     *           AND, OR, SET, INTO, VALUES, INSERT, UPDATE, DELETE,
     *           ASC, DESC, COUNT, SUM, AVG, MIN, MAX
     */
    bool isKeyword(const std::string& token) const;

    /**
     * Convert a token to uppercase for case-insensitive comparison
     */
    static std::string toUpper(const std::string& s);
};

} // namespace minidb
// parser: WHERE clause with comparison and logical operators
