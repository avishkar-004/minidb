/**
 * ============================================================================
 * FILE: record.h
 * ============================================================================
 * PURPOSE:
 *   Defines the Record structure representing a single row/tuple in a table.
 *   Records are the fundamental unit of data storage in relational databases.
 *
 * WHAT YOU'LL LEARN:
 *   - How records (rows) are represented in memory
 *   - Record Identifier (RID) concept for locating records
 *   - Trade-offs between simple key-value and structured schemas
 *   - Foundation for extending to multi-column records
 *
 * KEY CONCEPTS:
 *
 * 1. RECORD (ROW/TUPLE):
 *    - Single entry in a table
 *    - In SQL: "INSERT INTO users VALUES (1, 'Alice')" creates one record
 *    - Contains all column values for that row
 *
 * 2. RECORD IDENTIFIER (RID):
 *    - Unique physical address for a record
 *    - Typically: (page_id, slot_number)
 *    - Allows fast direct access: "fetch record at RID(100, 5)"
 *    - Similar to memory address but for disk pages
 *
 * 3. KEY-VALUE vs STRUCTURED RECORDS:
 *
 *    Key-Value (Current Implementation):
 *      Record: {key=42, data="Alice"}
 *      ✓ Simple and fast
 *      ✗ No type safety for columns
 *      ✗ No schema enforcement
 *
 *    Structured (Future Extension):
 *      Record: {id=42, name="Alice", age=25, email="alice@example.com"}
 *      ✓ Type safety (age must be int)
 *      ✓ Schema enforcement
 *      ✗ More complex implementation
 *
 * CURRENT DESIGN:
 *   - Simple key-value pairs
 *   - Key stored in B+ Tree index
 *   - Value stored as string blob
 *   - Extensible to multi-column records
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - PostgreSQL: Uses tuple structure with header (MVCC info, null bitmap)
 *   - MySQL InnoDB: Clustered index stores full row with primary key
 *   - SQLite: Variable-length records with type affinity
 *   - Our approach: Simplified for learning, but foundational
 *
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <string>
#include <vector>

namespace minidb {

// ============================================================================
// RECORD STRUCTURE
// ============================================================================

/**
 * Record represents a single row/tuple in a database table
 *
 * CURRENT DESIGN:
 *   - Simple key-value model
 *   - RID: Physical location on disk (page + slot)
 *   - data: String containing the value (can be extended to schema)
 *
 * EXAMPLE USAGE:
 *   // Create a record
 *   RID rid = {page_id: 5, slot_num: 10};
 *   Record rec(rid, "Alice");
 *
 *   // Record is physically located at page 5, slot 10
 *   // Contains value "Alice"
 *
 * FUTURE EXTENSIONS:
 *   1. Schema support:
 *      - std::vector<Column> schema_;
 *      - Type-safe column access
 *      - Null value handling
 *
 *   2. Variable-length fields:
 *      - Offset array for column boundaries
 *      - VARCHAR, TEXT support
 *
 *   3. MVCC support:
 *      - Transaction ID
 *      - Timestamp
 *      - Visibility info
 *
 * WHY SIMPLE NOW:
 *   - Focus on core database concepts (indexing, transactions)
 *   - Easy to understand and debug
 *   - Foundation for more complex record formats
 */
struct Record {
    /**
     * RID: Record Identifier - physical location of this record
     *
     * STRUCTURE:
     *   page_id: Which disk page contains this record
     *   slot_num: Position within that page
     *
     * EXAMPLE:
     *   RID(100, 5) means:
     *     - Page 100 on disk
     *     - Slot 5 within that page
     *
     * WHY RID IS IMPORTANT:
     *   - Fast direct access (no scanning)
     *   - Used by indexes to point to actual data
     *   - B+ Tree leaf: key → RID → actual record
     */
    RID rid;

    /**
     * data: The actual record content (value)
     *
     * CURRENT IMPLEMENTATION:
     *   - Simple string blob
     *   - Can store any serialized data
     *
     * EXAMPLE VALUES:
     *   - Simple: "Alice"
     *   - JSON: "{\"name\":\"Alice\",\"age\":25}"
     *   - Binary: "\x00\x01\x02..." (serialized struct)
     *
     * FUTURE: Could be replaced with:
     *   - std::vector<Field> fields_;  // Multi-column
     *   - Schema* schema_;             // Type information
     */
    std::string data;

    // ========================================================================
    // CONSTRUCTORS
    // ========================================================================

    /**
     * Default constructor
     * Creates empty record with invalid RID
     */
    Record() = default;

    /**
     * Construct record with RID and data
     *
     * PARAMETERS:
     *   rid: Physical location identifier
     *   data: Record content (value)
     *
     * EXAMPLE:
     *   RID rid = {page_id: 10, slot_num: 3};
     *   Record rec(rid, "Bob");
     *   // Record at page 10, slot 3, containing "Bob"
     */
    Record(const RID& rid, const std::string& data)
        : rid(rid), data(data) {}

    // ========================================================================
    // UTILITY METHODS
    // ========================================================================

    /**
     * Calculate total size of this record in bytes
     *
     * CALCULATION:
     *   Size = sizeof(RID) + data.size()
     *
     * EXAMPLE:
     *   RID: 16 bytes (2 * 8-byte integers)
     *   data: "Alice" = 5 bytes
     *   Total: 16 + 5 = 21 bytes
     *
     * WHY WE NEED THIS:
     *   - Determine if record fits in page
     *   - Calculate page utilization
     *   - Estimate storage requirements
     *
     * USED BY:
     *   - Buffer pool (page space management)
     *   - Storage layer (slot allocation)
     *   - Query optimizer (memory estimation)
     *
     * TIME COMPLEXITY: O(1)
     *   - sizeof(RID) is compile-time constant
     *   - std::string stores size internally
     */
    size_t size() const {
        return sizeof(RID) + data.size();
    }
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * EXTENDING TO STRUCTURED RECORDS:
 *
 * 1. Define Schema:
 *    struct Column {
 *        std::string name;
 *        DataType type;  // INT, VARCHAR, etc.
 *        size_t offset;  // Where in record
 *    };
 *
 * 2. Store Multiple Fields:
 *    struct StructuredRecord {
 *        RID rid;
 *        std::vector<byte_t> data;
 *        Schema* schema;
 *
 *        int getInt(size_t col_idx);
 *        std::string getString(size_t col_idx);
 *    };
 *
 * 3. Example Access:
 *    Record rec = ...;
 *    int age = rec.getInt(0);           // First column
 *    std::string name = rec.getString(1); // Second column
 *
 * PRODUCTION DATABASE RECORD FORMATS:
 *
 * 1. PostgreSQL:
 *    - HeapTupleHeader: 23 bytes overhead
 *    - Contains: xmin, xmax, command_id, ctid, null_bitmap
 *    - Variable-length fields stored in TOAST (The Oversized-Attribute Storage Technique)
 *
 * 2. MySQL InnoDB:
 *    - Clustered index: record includes primary key
 *    - Hidden columns: DB_TRX_ID, DB_ROLL_PTR (for MVCC)
 *    - Compact format to reduce space
 *
 * 3. SQLite:
 *    - Records are "cells" in B-Tree
 *    - Type stored with each value (dynamic typing)
 *    - Varint encoding for integers
 *
 * INTERVIEW QUESTIONS:
 *
 * Q: What is a RID and why is it important?
 * A: Record Identifier - physical address (page + slot). Enables direct access
 *    without scanning. Used by indexes to locate actual data.
 *
 * Q: Fixed-length vs variable-length records?
 * A: Fixed: All records same size, easier slot management, may waste space
 *    Variable: Efficient space use, requires offset array, more complex
 *
 * Q: How do you handle NULL values?
 * A: Null bitmap - one bit per column. Set=NULL, Unset=present value.
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 13: Data Storage Structures
 *   - PostgreSQL tuple format: src/include/access/htup_details.h
 *   - MySQL InnoDB record: storage/innobase/include/rem0rec.h
 *   - SQLite record format: https://www.sqlite.org/fileformat2.html
 */

} // namespace minidb
