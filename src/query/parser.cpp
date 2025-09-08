/**
 * ============================================================================
 * FILE: parser.cpp
 * ============================================================================
 * PURPOSE:
 *   SQL Parser implementation - converts SQL text to ParsedStatement AST.
 *   Supports WHERE clauses with comparison/logical operators, JOINs,
 *   GROUP BY, ORDER BY, and aggregate functions.
 *
 * ARCHITECTURE:
 *   The parser uses a recursive descent approach:
 *     1. Tokenize SQL into a flat list of tokens
 *     2. Dispatch based on first token (SELECT/INSERT/UPDATE/DELETE)
 *     3. Each statement parser walks through tokens sequentially,
 *        calling clause parsers (WHERE, JOIN, GROUP BY, ORDER BY)
 *     4. Returns a fully populated ParsedStatement AST
 *
 * ENHANCED FEATURES (Phase 3):
 *   - WHERE clause: =, !=, <, <=, >, >=, AND, OR
 *   - JOIN: INNER JOIN with ON clause
 *   - GROUP BY: Single column grouping
 *   - ORDER BY: ASC/DESC sorting
 *   - Aggregates: COUNT(*), SUM(col), AVG(col), MIN(col), MAX(col)
 *   - UPDATE/DELETE: Now use full WHERE clause predicates
 *
 * TOKENIZATION IMPROVEMENTS:
 *   - Multi-character operators (!=, <=, >=) handled as single tokens
 *   - Dot notation for table-prefixed columns (users.key)
 *   - Parentheses preserved for aggregate function parsing
 * ============================================================================
 */

#include "query/parser.h"
#include "common/logger.h"
#include <sstream>
#include <algorithm>
#include <cctype>

namespace minidb {

// ============================================================================
// MAIN PARSE ENTRY POINT
// ============================================================================

/**
 * Parse SQL string into ParsedStatement
 *
 * ALGORITHM:
 *   1. Tokenize SQL (split into words/symbols)
 *   2. Identify command type (SELECT/INSERT/UPDATE/DELETE)
 *   3. Dispatch to appropriate parser
 *   4. Return ParsedStatement or INVALID on error
 */
ParsedStatement Parser::parse(const std::string& sql) {
    // Step 1: Split SQL into tokens
    auto tokens = tokenize(sql);

    // Empty input -> invalid
    if (tokens.empty()) {
        return ParsedStatement();
    }

    // Step 2: First token determines statement type (case-insensitive)
    std::string command = toUpper(tokens[0]);

    // Step 3: Dispatch to appropriate parser
    if (command == "SELECT") {
        return parseSelect(tokens);
    } else if (command == "INSERT") {
        return parseInsert(tokens);
    } else if (command == "UPDATE") {
        return parseUpdate(tokens);
    } else if (command == "DELETE") {
        return parseDelete(tokens);
    }

    // Unknown command
    LOG_WARN("Unknown SQL command: " + command);
    return ParsedStatement();  // type = INVALID
}

// ============================================================================
// TOKENIZER
// ============================================================================

/**
 * Tokenize SQL string
 *
 * ENHANCED APPROACH:
 *   - Split on whitespace
 *   - Handle quoted strings with spaces
 *   - Handle parentheses, commas, dots as separate tokens
 *   - Handle multi-character operators: !=, <=, >=
 *   - Handle single-character operators: =, <, >
 *
 * EXAMPLES:
 *   "SELECT * FROM users" -> ["SELECT", "*", "FROM", "users"]
 *   "WHERE key >= 10" -> ["WHERE", "key", ">=", "10"]
 *   "WHERE key != 0" -> ["WHERE", "key", "!=", "0"]
 *   "ON users.key = orders.key" -> ["ON", "users", ".", "key", "=", "orders", ".", "key"]
 *   "COUNT(*)" -> ["COUNT", "(", "*", ")"]
 */
std::vector<std::string> Parser::tokenize(const std::string& sql) {
    std::vector<std::string> tokens;
    std::string current;
    bool in_quotes = false;

    for (size_t i = 0; i < sql.length(); ++i) {
        char c = sql[i];

        // Handle quoted strings
        if (c == '\'' || c == '"') {
            if (in_quotes) {
                // End of quoted string - add token without quotes
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                in_quotes = false;
            } else {
                // Start of quoted string - save any previous token
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                in_quotes = true;
            }
            continue;
        }

        if (in_quotes) {
            // Inside quotes - add everything verbatim
            current += c;
        } else {
            // Outside quotes - handle delimiters and operators
            if (std::isspace(c)) {
                // Whitespace: flush current token
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
            } else if (c == '(' || c == ')' || c == ',' || c == '.') {
                // Single-character delimiters: always separate tokens
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                tokens.push_back(std::string(1, c));
            } else if (c == '!' && i + 1 < sql.length() && sql[i + 1] == '=') {
                // Multi-character operator: !=
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                tokens.push_back("!=");
                ++i;  // Skip the '='
            } else if (c == '<' && i + 1 < sql.length() && sql[i + 1] == '=') {
                // Multi-character operator: <=
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                tokens.push_back("<=");
                ++i;
            } else if (c == '>' && i + 1 < sql.length() && sql[i + 1] == '=') {
                // Multi-character operator: >=
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                tokens.push_back(">=");
                ++i;
            } else if (c == '<' || c == '>' || c == '=') {
                // Single-character comparison operators
                if (!current.empty()) {
                    tokens.push_back(current);
                    current.clear();
                }
                tokens.push_back(std::string(1, c));
            } else {
                // Regular character - accumulate
                current += c;
            }
        }
    }

    // Add final token if any
    if (!current.empty()) {
        tokens.push_back(current);
    }

    return tokens;
}

// ============================================================================
// HELPER FUNCTIONS
// ============================================================================

/**
 * Convert string to uppercase (for case-insensitive keyword matching)
 */
std::string Parser::toUpper(const std::string& s) {
    std::string result = s;
    std::transform(result.begin(), result.end(), result.begin(), ::toupper);
    return result;
}

/**
 * Check if a token is a known SQL keyword
 *
 * Used to stop predicate parsing when we hit the next clause keyword.
 * For example, in "WHERE key > 10 ORDER BY key", we stop parsing
 * the WHERE clause when we encounter "ORDER".
 */
bool Parser::isKeyword(const std::string& token) const {
    std::string upper = toUpper(token);
    return upper == "SELECT" || upper == "FROM" || upper == "WHERE" ||
           upper == "JOIN" || upper == "ON" || upper == "GROUP" ||
           upper == "ORDER" || upper == "BY" || upper == "AND" ||
           upper == "OR" || upper == "SET" || upper == "INTO" ||
           upper == "VALUES" || upper == "INSERT" || upper == "UPDATE" ||
           upper == "DELETE" || upper == "ASC" || upper == "DESC" ||
           upper == "COUNT" || upper == "SUM" || upper == "AVG" ||
           upper == "MIN" || upper == "MAX" || upper == "HAVING" ||
           upper == "LIMIT" || upper == "INNER" || upper == "LEFT" ||
           upper == "RIGHT" || upper == "OUTER";
}

/**
 * Parse a comparison operator token into ComparisonOp enum
 *
 * HANDLES: "=", "!=", "<", "<=", ">", ">="
 *
 * RETURNS: true if valid operator, false otherwise
 */
bool Parser::parseComparisonOp(const std::string& token, ComparisonOp& op) {
    if (token == "=") {
        op = ComparisonOp::EQ;
        return true;
    } else if (token == "!=") {
        op = ComparisonOp::NE;
        return true;
    } else if (token == "<") {
        op = ComparisonOp::LT;
        return true;
    } else if (token == "<=") {
        op = ComparisonOp::LE;
        return true;
    } else if (token == ">") {
        op = ComparisonOp::GT;
        return true;
    } else if (token == ">=") {
        op = ComparisonOp::GE;
        return true;
    }
    return false;
}

/**
 * Parse a column name, handling optional table prefix (table.column)
 *
 * ALGORITHM:
 *   1. Read first identifier
 *   2. If next token is ".", skip it and read the actual column name
 *   3. Otherwise, first identifier is the column name
 *
 * EXAMPLES:
 *   tokens: ["key", ">", "10"] at pos=0 -> returns "key", pos=1
 *   tokens: ["users", ".", "key", "="] at pos=0 -> returns "key", pos=3
 */
std::string Parser::parseColumnName(const std::vector<std::string>& tokens,
                                     size_t& pos) {
    if (pos >= tokens.size()) return "";

    std::string name = tokens[pos];
    ++pos;

    // Check for table.column syntax
    if (pos + 1 < tokens.size() && tokens[pos] == ".") {
        ++pos;  // Skip "."
        name = tokens[pos];  // Use the column name after the dot
        ++pos;
    }

    return name;
}

// ============================================================================
// WHERE CLAUSE PARSER
// ============================================================================

/**
 * Parse a single predicate: column operator value
 *
 * EXPECTED FORMAT:
 *   column op value
 *   Where: column is an identifier (may have table prefix)
 *          op is a comparison operator (=, !=, <, <=, >, >=)
 *          value is a number or string
 *
 * EXAMPLES:
 *   "key = 42"         -> Predicate{column="key", op=EQ, value="42"}
 *   "users.key > 10"   -> Predicate{column="key", op=GT, value="10"}
 *   "value != 'Alice'" -> Predicate{column="value", op=NE, value="Alice"}
 */
size_t Parser::parsePredicate(const std::vector<std::string>& tokens,
                               size_t pos, Predicate& predicate) {
    if (pos >= tokens.size()) return pos;

    // Step 1: Parse column name (with optional table prefix)
    predicate.column = parseColumnName(tokens, pos);

    // Step 2: Parse comparison operator
    if (pos >= tokens.size()) return pos;
    ComparisonOp op;
    if (!parseComparisonOp(tokens[pos], op)) {
        LOG_WARN("Expected comparison operator at position " + std::to_string(pos));
        return pos;
    }
    predicate.op = op;
    ++pos;

    // Step 3: Parse value
    if (pos >= tokens.size()) return pos;
    predicate.value = tokens[pos];
    ++pos;

    return pos;
}

/**
 * Parse a WHERE clause with multiple predicates connected by AND/OR
 *
 * ALGORITHM:
 *   1. Parse first predicate
 *   2. Check if next token is AND or OR
 *   3. If yes: record logical operator, parse next predicate, goto 2
 *   4. If no: done
 *
 * EXAMPLES:
 *   "key = 42"
 *     -> WhereClause{predicates: [{key, EQ, "42"}], logical_ops: []}
 *
 *   "key > 10 AND key < 100"
 *     -> WhereClause{predicates: [{key, GT, "10"}, {key, LT, "100"}],
 *                    logical_ops: [AND]}
 *
 *   "key = 1 OR key = 2 OR key = 3"
 *     -> WhereClause{predicates: [{key, EQ, "1"}, {key, EQ, "2"}, {key, EQ, "3"}],
 *                    logical_ops: [OR, OR]}
 *
 * RETURNS: Index of first token after the WHERE clause
 */
size_t Parser::parseWhereClause(const std::vector<std::string>& tokens,
                                 size_t pos, WhereClause& where_clause) {
    // Parse first predicate
    Predicate pred;
    pos = parsePredicate(tokens, pos, pred);
    where_clause.predicates.push_back(pred);

    // Parse additional predicates connected by AND/OR
    while (pos < tokens.size()) {
        std::string upper_token = toUpper(tokens[pos]);

        if (upper_token == "AND") {
            where_clause.logical_ops.push_back(LogicalOp::AND);
            ++pos;
            Predicate next_pred;
            pos = parsePredicate(tokens, pos, next_pred);
            where_clause.predicates.push_back(next_pred);
        } else if (upper_token == "OR") {
            where_clause.logical_ops.push_back(LogicalOp::OR);
            ++pos;
            Predicate next_pred;
            pos = parsePredicate(tokens, pos, next_pred);
            where_clause.predicates.push_back(next_pred);
        } else {
            // Not AND/OR - we've reached the end of the WHERE clause
            // Could be ORDER BY, GROUP BY, or end of statement
            break;
        }
    }

    return pos;
}

// ============================================================================
// SELECT COLUMN LIST PARSER
// ============================================================================

/**
 * Parse SELECT column list and aggregate functions
 *
 * HANDLES:
 *   SELECT *                          -> select_columns = ["*"]
 *   SELECT key, value                 -> select_columns = ["key", "value"]
 *   SELECT COUNT(*)                   -> aggregates = [{COUNT, "*"}]
 *   SELECT COUNT(*), SUM(key)         -> aggregates = [{COUNT, "*"}, {SUM, "key"}]
 *   SELECT value, COUNT(*)            -> select_columns = ["value"], aggregates = [{COUNT, "*"}]
 *
 * ALGORITHM:
 *   1. Start at pos (first token after SELECT)
 *   2. For each item before FROM:
 *      a. Check if it's an aggregate function name (COUNT, SUM, etc.)
 *      b. If aggregate: parse func_name(column)
 *      c. If not: it's a column name
 *      d. Skip commas between items
 *   3. Return pos pointing at FROM
 */
size_t Parser::parseSelectColumns(const std::vector<std::string>& tokens,
                                   size_t pos, ParsedStatement& stmt) {
    while (pos < tokens.size()) {
        std::string upper = toUpper(tokens[pos]);

        // Check if we've reached FROM keyword
        if (upper == "FROM") {
            break;
        }

        // Skip commas
        if (tokens[pos] == ",") {
            ++pos;
            continue;
        }

        // Check for aggregate functions: COUNT, SUM, AVG, MIN, MAX
        if ((upper == "COUNT" || upper == "SUM" || upper == "AVG" ||
             upper == "MIN" || upper == "MAX") &&
            pos + 3 < tokens.size() && tokens[pos + 1] == "(") {

            AggregateType agg_type;
            if (upper == "COUNT") agg_type = AggregateType::COUNT;
            else if (upper == "SUM") agg_type = AggregateType::SUM;
            else if (upper == "AVG") agg_type = AggregateType::AVG;
            else if (upper == "MIN") agg_type = AggregateType::MIN;
            else agg_type = AggregateType::MAX;

            // Parse: FUNC ( column )
            // tokens[pos] = "COUNT"
            // tokens[pos+1] = "("
            // tokens[pos+2] = column or "*"
            // tokens[pos+3] = ")"
            std::string agg_column = tokens[pos + 2];
            stmt.aggregates.push_back(AggregateFunc(agg_type, agg_column));
            pos += 4;  // Skip past "FUNC ( col )"
        } else {
            // Regular column name
            stmt.select_columns.push_back(tokens[pos]);
            ++pos;
        }
    }

    // Default: if no columns and no aggregates specified, use "*"
    if (stmt.select_columns.empty() && stmt.aggregates.empty()) {
        stmt.select_columns.push_back("*");
    }

    return pos;
}

// ============================================================================
// STATEMENT PARSERS
// ============================================================================

/**
 * Parse SELECT statement
 *
 * SUPPORTED FORMATS:
 *   SELECT * FROM <table>
 *   SELECT * FROM <table> WHERE <predicates>
 *   SELECT * FROM <table> JOIN <table2> ON <col> = <col>
 *   SELECT * FROM <table> WHERE <pred> ORDER BY <col> [ASC|DESC]
 *   SELECT COUNT(*), SUM(key) FROM <table> GROUP BY <col>
 *   SELECT * FROM <table> WHERE key = <val>  (backward compat)
 *
 * ALGORITHM:
 *   1. Parse column list / aggregates (between SELECT and FROM)
 *   2. Parse FROM clause (table name)
 *   3. Check for JOIN clause (optional)
 *   4. Check for WHERE clause (optional)
 *   5. Check for GROUP BY clause (optional)
 *   6. Check for ORDER BY clause (optional)
 *   7. For backward compatibility, set where_key if simple equality on key
 */
ParsedStatement Parser::parseSelect(const std::vector<std::string>& tokens) {
    ParsedStatement stmt;
    stmt.type = StatementType::SELECT;

    if (tokens.size() < 4) {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid SELECT syntax: too few tokens");
        return stmt;
    }

    // Step 1: Parse SELECT columns / aggregates (starting at token 1)
    size_t pos = 1;
    pos = parseSelectColumns(tokens, pos, stmt);

    // Step 2: Parse FROM clause
    if (pos >= tokens.size() || toUpper(tokens[pos]) != "FROM") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid SELECT: missing FROM clause");
        return stmt;
    }
    ++pos;  // Skip "FROM"

    if (pos >= tokens.size()) {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid SELECT: missing table name after FROM");
        return stmt;
    }
    stmt.table_name = tokens[pos];
    ++pos;

    // Step 3: Check for JOIN clause (optional)
    // Format: JOIN <table2> ON <col1> = <col2>
    if (pos < tokens.size()) {
        std::string next_upper = toUpper(tokens[pos]);
        if (next_upper == "JOIN" || next_upper == "INNER") {
            // Skip optional "INNER" keyword
            if (next_upper == "INNER") {
                ++pos;
                if (pos >= tokens.size() || toUpper(tokens[pos]) != "JOIN") {
                    stmt.type = StatementType::INVALID;
                    LOG_WARN("Expected JOIN after INNER");
                    return stmt;
                }
            }
            ++pos;  // Skip "JOIN"

            stmt.has_join = true;

            // Parse join table name
            if (pos >= tokens.size()) {
                stmt.type = StatementType::INVALID;
                LOG_WARN("Missing table name after JOIN");
                return stmt;
            }
            stmt.join_table = tokens[pos];
            ++pos;

            // Parse ON clause
            if (pos >= tokens.size() || toUpper(tokens[pos]) != "ON") {
                stmt.type = StatementType::INVALID;
                LOG_WARN("Missing ON clause in JOIN");
                return stmt;
            }
            ++pos;  // Skip "ON"

            // Parse: left_col = right_col (with optional table prefix)
            if (pos + 2 >= tokens.size()) {
                stmt.type = StatementType::INVALID;
                LOG_WARN("Incomplete ON clause");
                return stmt;
            }

            // Left column
            stmt.join_left_column = parseColumnName(tokens, pos);

            // Expect "="
            if (pos >= tokens.size() || tokens[pos] != "=") {
                stmt.type = StatementType::INVALID;
                LOG_WARN("Expected '=' in ON clause");
                return stmt;
            }
            ++pos;  // Skip "="

            // Right column
            stmt.join_right_column = parseColumnName(tokens, pos);
        }
    }

    // Step 4: Check for WHERE clause (optional)
    if (pos < tokens.size() && toUpper(tokens[pos]) == "WHERE") {
        ++pos;  // Skip "WHERE"
        pos = parseWhereClause(tokens, pos, stmt.where_clause);

        // Backward compatibility: If single equality predicate on "key",
        // also set the legacy where_key field
        if (stmt.where_clause.predicates.size() == 1 &&
            stmt.where_clause.predicates[0].column == "key" &&
            stmt.where_clause.predicates[0].op == ComparisonOp::EQ) {
            try {
                stmt.where_key = std::stoll(stmt.where_clause.predicates[0].value);
            } catch (...) {
                // Not a numeric key - leave where_key as 0
            }
        }
    }

    // Step 5: Check for GROUP BY clause (optional)
    if (pos + 1 < tokens.size() &&
        toUpper(tokens[pos]) == "GROUP" && toUpper(tokens[pos + 1]) == "BY") {
        pos += 2;  // Skip "GROUP BY"
        if (pos < tokens.size()) {
            stmt.group_by_column = tokens[pos];
            ++pos;
        }
    }

    // Step 6: Check for ORDER BY clause (optional)
    if (pos + 1 < tokens.size() &&
        toUpper(tokens[pos]) == "ORDER" && toUpper(tokens[pos + 1]) == "BY") {
        pos += 2;  // Skip "ORDER BY"
        if (pos < tokens.size()) {
            stmt.order_by_column = tokens[pos];
            ++pos;

            // Check for ASC/DESC (optional, default ASC)
            if (pos < tokens.size()) {
                std::string dir = toUpper(tokens[pos]);
                if (dir == "ASC") {
                    stmt.order_ascending = true;
                    ++pos;
                } else if (dir == "DESC") {
                    stmt.order_ascending = false;
                    ++pos;
                }
                // If neither ASC nor DESC, default is ASC (already set)
            }
        }
    }

    // Step 7: Check for LIMIT clause (optional)
    // Format: LIMIT <count>
    // LIMIT restricts the number of rows returned by a query.
    // This is parsed last because it always appears at the end of a SELECT.
    //
    // EXAMPLES:
    //   SELECT * FROM users LIMIT 10         -> limit_count = 10
    //   SELECT * FROM users ORDER BY key LIMIT 5 -> limit_count = 5
    //
    // PRODUCTION NOTE:
    //   PostgreSQL and MySQL also support OFFSET for pagination:
    //     SELECT * FROM users LIMIT 10 OFFSET 20
    //   We only support LIMIT for simplicity.
    if (pos < tokens.size() && toUpper(tokens[pos]) == "LIMIT") {
        ++pos;  // Skip "LIMIT"
        if (pos < tokens.size()) {
            try {
                stmt.limit_count = static_cast<size_t>(std::stoll(tokens[pos]));
                ++pos;
            } catch (...) {
                LOG_WARN("Invalid LIMIT value: " + tokens[pos]);
            }
        }
    }

    LOG_INFO("Parsed SELECT from table: " + stmt.table_name);
    return stmt;
}

/**
 * Parse INSERT statement
 *
 * EXPECTED FORMAT:
 *   INSERT INTO <table> VALUES (<key>, <value>)
 *
 * ALGORITHM:
 *   1. Find "INTO" keyword -> next token is table name
 *   2. Find "VALUES" keyword
 *   3. Parse (<key>, <value>) - values in parentheses, separated by comma
 *   4. Return ParsedStatement with extracted info
 */
ParsedStatement Parser::parseInsert(const std::vector<std::string>& tokens) {
    ParsedStatement stmt;
    stmt.type = StatementType::INSERT;

    // Tokens: INSERT INTO <table> VALUES ( <key> , <value> )
    // Minimum length: 9 tokens
    if (tokens.size() < 8) {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid INSERT syntax: too few tokens");
        return stmt;
    }

    // Find INTO keyword (should be at index 1)
    if (toUpper(tokens[1]) != "INTO") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid INSERT: missing INTO");
        return stmt;
    }
    stmt.table_name = tokens[2];

    // Find VALUES keyword (should be at index 3)
    if (toUpper(tokens[3]) != "VALUES") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid INSERT: missing VALUES");
        return stmt;
    }

    // Parse VALUES ( <key> , <value> )
    if (tokens.size() >= 9 && tokens[4] == "(" && tokens[6] == "," && tokens[8] == ")") {
        try {
            stmt.insert_key = std::stoll(tokens[5]);
            stmt.insert_value = tokens[7];
        } catch (...) {
            stmt.type = StatementType::INVALID;
            LOG_WARN("Invalid INSERT: cannot parse key/value");
            return stmt;
        }
    } else {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid INSERT: malformed VALUES clause");
        return stmt;
    }

    LOG_INFO("Parsed INSERT into table: " + stmt.table_name);
    return stmt;
}

/**
 * Parse UPDATE statement
 *
 * SUPPORTED FORMATS:
 *   UPDATE <table> SET value = <newvalue> WHERE key = <key>
 *   UPDATE <table> SET value = <newvalue> WHERE <complex predicates>
 *
 * ALGORITHM:
 *   1. Extract table name (token after UPDATE)
 *   2. Find "SET" keyword -> parse column = value
 *   3. Find "WHERE" keyword -> parse WHERE clause with predicates
 *   4. Return ParsedStatement with extracted info
 */
ParsedStatement Parser::parseUpdate(const std::vector<std::string>& tokens) {
    ParsedStatement stmt;
    stmt.type = StatementType::UPDATE;

    // Minimum: UPDATE <table> SET <col> = <val> WHERE <col> <op> <val>
    if (tokens.size() < 8) {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid UPDATE syntax: too few tokens");
        return stmt;
    }

    // Extract table name (index 1)
    stmt.table_name = tokens[1];

    // Find SET keyword (index 2)
    if (toUpper(tokens[2]) != "SET") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid UPDATE: missing SET");
        return stmt;
    }

    // Parse SET column = value
    // tokens[3] = column name (we allow any column, typically "value")
    // tokens[4] = "="
    // tokens[5] = new value
    size_t pos = 3;
    if (pos + 2 >= tokens.size() || tokens[pos + 1] != "=") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid UPDATE: malformed SET clause");
        return stmt;
    }
    stmt.update_value = tokens[pos + 2];
    pos = pos + 3;  // Move past "column = value"

    // Find WHERE keyword
    if (pos >= tokens.size() || toUpper(tokens[pos]) != "WHERE") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid UPDATE: missing WHERE clause");
        return stmt;
    }
    ++pos;  // Skip "WHERE"

    // Parse WHERE clause with full predicate support
    pos = parseWhereClause(tokens, pos, stmt.where_clause);

    // Backward compatibility: set legacy where_key for simple key = value
    if (stmt.where_clause.predicates.size() == 1 &&
        stmt.where_clause.predicates[0].column == "key" &&
        stmt.where_clause.predicates[0].op == ComparisonOp::EQ) {
        try {
            stmt.where_key = std::stoll(stmt.where_clause.predicates[0].value);
        } catch (...) {
            // Not numeric
        }
    }

    LOG_INFO("Parsed UPDATE for table: " + stmt.table_name);
    return stmt;
}

/**
 * Parse DELETE statement
 *
 * SUPPORTED FORMATS:
 *   DELETE FROM <table> WHERE key = <key>
 *   DELETE FROM <table> WHERE <complex predicates>
 *
 * ALGORITHM:
 *   1. Find "FROM" keyword -> next token is table name
 *   2. Find "WHERE" keyword -> parse WHERE clause with predicates
 *   3. Return ParsedStatement with extracted info
 */
ParsedStatement Parser::parseDelete(const std::vector<std::string>& tokens) {
    ParsedStatement stmt;
    stmt.type = StatementType::DELETE;

    // Minimum: DELETE FROM <table> WHERE <col> <op> <val>
    if (tokens.size() < 7) {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid DELETE syntax: too few tokens");
        return stmt;
    }

    // Find FROM keyword (index 1)
    if (toUpper(tokens[1]) != "FROM") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid DELETE: missing FROM");
        return stmt;
    }
    stmt.table_name = tokens[2];

    // Find WHERE keyword (index 3)
    size_t pos = 3;
    if (pos >= tokens.size() || toUpper(tokens[pos]) != "WHERE") {
        stmt.type = StatementType::INVALID;
        LOG_WARN("Invalid DELETE: missing WHERE clause");
        return stmt;
    }
    ++pos;  // Skip "WHERE"

    // Parse WHERE clause with full predicate support
    pos = parseWhereClause(tokens, pos, stmt.where_clause);

    // Backward compatibility
    if (stmt.where_clause.predicates.size() == 1 &&
        stmt.where_clause.predicates[0].column == "key" &&
        stmt.where_clause.predicates[0].op == ComparisonOp::EQ) {
        try {
            stmt.where_key = std::stoll(stmt.where_clause.predicates[0].value);
        } catch (...) {
            // Not numeric
        }
    }

    LOG_INFO("Parsed DELETE from table: " + stmt.table_name);
    return stmt;
}

} // namespace minidb
// parser: INSERT/UPDATE/DELETE statement support added
// parser: JOIN ON and GROUP BY HAVING clauses
