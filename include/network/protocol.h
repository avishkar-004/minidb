/**
 * ============================================================================
 * FILE: protocol.h
 * ============================================================================
 * PURPOSE:
 *   Network Protocol - Defines how clients and servers communicate.
 *   This is the "language" that database clients and servers speak to each other.
 *
 * WHY THIS FILE EXISTS:
 *   - Need a standardized way to send queries and receive results over network
 *   - Must serialize data structures (convert to bytes for network transmission)
 *   - Need to handle different message types (query, response, error)
 *   - Must be efficient (minimize bytes sent) and robust (handle errors)
 *
 * MAIN RESPONSIBILITIES:
 *   1. Define message format (how bytes are structured)
 *   2. Define message types (request vs response vs error)
 *   3. Serialize: Convert C++ objects → bytes (for sending)
 *   4. Deserialize: Convert bytes → C++ objects (for receiving)
 *   5. Handle protocol versioning
 *
 * PROTOCOL DESIGN:
 *   Each message consists of:
 *   [4 bytes: message length] [1 byte: message type] [N bytes: payload]
 *
 *   Example: Client sends "SELECT * FROM users WHERE key = 42"
 *   Wire format:
 *     [0x00, 0x00, 0x00, 0x2D]  → 45 bytes total length
 *     [0x01]                     → Message type: QUERY_REQUEST
 *     ["SELECT * FROM..."]       → SQL query string
 *
 * KEY CONCEPTS:
 *   - Wire Protocol: The on-the-wire format of messages
 *   - Serialization: Object → Bytes (also called "marshalling")
 *   - Deserialization: Bytes → Object (also called "unmarshalling")
 *   - Endianness: Byte order (we use network byte order / big-endian)
 *
 * COMPARISON WITH REAL DATABASES:
 *   PostgreSQL Wire Protocol:
 *     - Very complex: 50+ message types
 *     - Binary format for efficiency
 *     - Supports prepared statements, cursors, bulk operations
 *     - ~5000 lines of protocol handling code
 *
 *   MySQL Wire Protocol:
 *     - Text protocol (easy to debug) and binary protocol
 *     - Packets with sequence numbers
 *     - Authentication handshake
 *     - Compression support
 *
 *   Our Protocol:
 *     - Simple: 3 message types
 *     - Text-based for simplicity
 *     - ~200 lines (educational, not production-grade)
 *
 * DESIGN DECISIONS:
 *   1. Why text-based not binary?
 *      ✓ Easier to debug (can see messages in network sniffer)
 *      ✓ Simpler to implement
 *      ✗ Less efficient (more bytes)
 *
 *   2. Why length-prefix instead of delimiters?
 *      ✓ Can handle any data (including null bytes)
 *      ✓ Know message size upfront (can allocate buffer)
 *      ✓ Standard pattern (used by most protocols)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <string>
#include <vector>
#include <cstdint>

namespace minidb {

// ============================================================================
// MESSAGE TYPES
// ============================================================================

/**
 * Message type enumeration
 *
 * PURPOSE:
 *   Identifies what kind of message is being sent/received.
 *   Allows receiver to know how to interpret the payload.
 *
 * WHY WE NEED THIS:
 *   - Same network connection carries different message types
 *   - Receiver must know how to parse payload bytes
 *   - Enables protocol extension (add new message types)
 *
 * TYPES:
 *   QUERY_REQUEST: Client → Server (SQL query to execute)
 *   QUERY_RESPONSE: Server → Client (query results)
 *   ERROR_RESPONSE: Server → Client (error message)
 *
 * WIRE FORMAT:
 *   Encoded as single byte (uint8_t)
 *   Example: 0x01 = QUERY_REQUEST
 */
enum class MessageType : uint8_t {
    QUERY_REQUEST = 1,   // Client sends SQL query
    QUERY_RESPONSE = 2,  // Server sends results
    ERROR_RESPONSE = 3   // Server sends error
};

// ============================================================================
// MESSAGE STRUCTURES
// ============================================================================

/**
 * QueryRequest - Client's request to execute a query
 *
 * PURPOSE:
 *   Encapsulates a SQL query from client to server.
 *
 * WHY THIS STRUCTURE:
 *   - Need to send SQL string over network
 *   - May add future fields (transaction ID, options, etc.)
 *   - Provides clean interface for serialization
 *
 * EXAMPLE USAGE:
 *   QueryRequest req;
 *   req.sql = "SELECT * FROM users WHERE key = 42";
 *   auto bytes = req.serialize();
 *   // Send bytes over network...
 *
 * WIRE FORMAT:
 *   [4 bytes: total length]
 *   [1 byte: type = QUERY_REQUEST]
 *   [4 bytes: SQL length]
 *   [N bytes: SQL string]
 *
 * EXAMPLE:
 *   SQL: "SELECT * FROM users"
 *   Bytes: [0x00,0x00,0x00,0x19] [0x01] [0x00,0x00,0x00,0x14] "SELECT * FROM users"
 */
struct QueryRequest {
    std::string sql;  // SQL query to execute

    /**
     * Serialize to bytes for network transmission
     *
     * ALGORITHM:
     *   1. Calculate total message length
     *   2. Write length prefix (4 bytes, big-endian)
     *   3. Write message type (1 byte)
     *   4. Write SQL string length (4 bytes)
     *   5. Write SQL string bytes
     *   6. Return complete byte vector
     *
     * EXAMPLE:
     *   sql = "SELECT * FROM users"
     *   Returns: [0x00,0x00,0x00,0x19, 0x01, 0x00,0x00,0x00,0x14, 'S','E','L'...]
     */
    std::vector<uint8_t> serialize() const;

    /**
     * Deserialize from bytes received from network
     *
     * ALGORITHM:
     *   1. Read and verify message type (should be QUERY_REQUEST)
     *   2. Read SQL string length
     *   3. Read SQL string bytes
     *   4. Populate this QueryRequest object
     *   5. Return true on success, false on parse error
     *
     * EXAMPLE:
     *   bytes = [0x01, 0x00,0x00,0x00,0x14, 'S','E','L'...]
     *   deserialize(bytes) → sql = "SELECT * FROM users", return true
     */
    static QueryRequest deserialize(const std::vector<uint8_t>& data);
};

/**
 * QueryResponse - Server's response with query results
 *
 * PURPOSE:
 *   Encapsulates query results from server to client.
 *   Contains result rows and metadata (success, rows affected).
 *
 * WHY THIS STRUCTURE:
 *   - Need to send variable-length result sets
 *   - Must indicate success/failure
 *   - Provide row count for DML operations
 *
 * EXAMPLE USAGE:
 *   QueryResponse resp;
 *   resp.success = true;
 *   resp.rows.push_back({1, "Alice"});
 *   resp.rows.push_back({2, "Bob"});
 *   auto bytes = resp.serialize();
 *   // Send bytes to client...
 *
 * WIRE FORMAT:
 *   [4 bytes: total length]
 *   [1 byte: type = QUERY_RESPONSE]
 *   [1 byte: success (1=true, 0=false)]
 *   [4 bytes: rows_affected]
 *   [4 bytes: number of rows]
 *   For each row:
 *     [8 bytes: key]
 *     [4 bytes: value length]
 *     [N bytes: value string]
 */
struct QueryResponse {
    bool success;                       // Did query succeed?
    size_t rows_affected;               // For INSERT/UPDATE/DELETE
    std::vector<KeyValuePair> rows;     // Result rows (for SELECT)
    std::string error_message;          // If success=false

    /**
     * Serialize to bytes
     *
     * ALGORITHM:
     *   1. Calculate total length (varies by number of rows)
     *   2. Write length prefix
     *   3. Write message type (QUERY_RESPONSE)
     *   4. Write success flag
     *   5. Write rows_affected
     *   6. Write row count
     *   7. For each row: write key + value length + value bytes
     *   8. If error: write error message
     */
    std::vector<uint8_t> serialize() const;

    /**
     * Deserialize from bytes
     *
     * ALGORITHM:
     *   1. Verify message type
     *   2. Read success flag
     *   3. Read rows_affected
     *   4. Read row count
     *   5. For each row: read key, value length, value
     *   6. If error: read error message
     */
    static QueryResponse deserialize(const std::vector<uint8_t>& data);
};

/**
 * ErrorResponse - Server's error response
 *
 * PURPOSE:
 *   Dedicated error message type (instead of using QueryResponse).
 *   Makes error handling explicit and clear.
 *
 * WHY SEPARATE TYPE:
 *   - Clear separation of success and error paths
 *   - Can add error codes, severity levels, etc.
 *   - Easier to debug protocol issues
 *
 * EXAMPLE:
 *   ErrorResponse err;
 *   err.message = "Syntax error: unexpected token WHERE";
 *   err.code = 1001;
 *
 * WIRE FORMAT:
 *   [4 bytes: total length]
 *   [1 byte: type = ERROR_RESPONSE]
 *   [4 bytes: error code]
 *   [4 bytes: message length]
 *   [N bytes: error message]
 */
struct ErrorResponse {
    int32_t code;           // Error code (for programmatic handling)
    std::string message;    // Human-readable error message

    std::vector<uint8_t> serialize() const;
    static ErrorResponse deserialize(const std::vector<uint8_t>& data);
};

// ============================================================================
// PROTOCOL UTILITIES
// ============================================================================

/**
 * Protocol utility functions
 *
 * PURPOSE:
 *   Helper functions for encoding/decoding primitive types.
 *   Handle endianness conversion (host ↔ network byte order).
 *
 * WHY NEEDED:
 *   - Different computers use different byte orders (little-endian vs big-endian)
 *   - Network protocols must use consistent byte order (network byte order = big-endian)
 *   - These functions handle conversion transparently
 *
 * EXAMPLE:
 *   uint32_t len = 1000;
 *   auto bytes = writeUint32(len);  // Converts to big-endian bytes
 *   // Send bytes over network...
 *   // On receiver:
 *   uint32_t received = readUint32(bytes, 0);  // Converts from big-endian
 */
class ProtocolUtils {
public:
    /**
     * Write 32-bit unsigned integer in network byte order
     *
     * PURPOSE: Serialize a uint32_t to 4 bytes (big-endian)
     *
     * EXAMPLE:
     *   value = 0x12345678
     *   Result: [0x12, 0x34, 0x56, 0x78]
     */
    static std::vector<uint8_t> writeUint32(uint32_t value);

    /**
     * Read 32-bit unsigned integer from network byte order
     *
     * PURPOSE: Deserialize 4 bytes (big-endian) to uint32_t
     *
     * PARAMETERS:
     *   data: Byte array
     *   offset: Starting position in array
     *
     * EXAMPLE:
     *   data = [0x12, 0x34, 0x56, 0x78, ...]
     *   readUint32(data, 0) → 0x12345678
     */
    static uint32_t readUint32(const std::vector<uint8_t>& data, size_t offset);

    /**
     * Write 64-bit signed integer (for keys)
     */
    static std::vector<uint8_t> writeInt64(int64_t value);

    /**
     * Read 64-bit signed integer
     */
    static int64_t readInt64(const std::vector<uint8_t>& data, size_t offset);

    /**
     * Write string (length-prefixed)
     *
     * FORMAT:
     *   [4 bytes: string length] [N bytes: string data]
     */
    static std::vector<uint8_t> writeString(const std::string& str);

    /**
     * Read string (length-prefixed)
     *
     * RETURNS:
     *   Pair of (string, bytes_read)
     *   bytes_read includes length prefix + string data
     */
    static std::pair<std::string, size_t> readString(
        const std::vector<uint8_t>& data, size_t offset);
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * PROTOCOL DESIGN PRINCIPLES:
 *
 * 1. VERSIONING:
 *    - Production protocols include version number in every message
 *    - Allows protocol evolution without breaking compatibility
 *    - Example: [version byte] [message type] [payload]
 *
 * 2. COMPRESSION:
 *    - Large result sets can be compressed (gzip, snappy)
 *    - Trade CPU (compress/decompress) for network bandwidth
 *    - Especially important for wide-area networks
 *
 * 3. ENCRYPTION:
 *    - Production databases use TLS/SSL
 *    - Protects queries and results from eavesdropping
 *    - Critical for sensitive data (passwords, financial info)
 *
 * 4. AUTHENTICATION:
 *    - Protocol should include auth handshake
 *    - Username/password or certificate-based
 *    - Our simple protocol: no auth (for learning)
 *
 * 5. FLOW CONTROL:
 *    - Large queries can overwhelm server
 *    - Large results can overwhelm client
 *    - Need backpressure mechanism
 *    - TCP provides basic flow control
 *
 * 6. BATCHING:
 *    - Send multiple queries in one message
 *    - Reduces network round-trips
 *    - Example: BEGIN; INSERT ...; INSERT ...; COMMIT;
 *
 * 7. STREAMING:
 *    - Start sending results before query completes
 *    - Lower latency for first row
 *    - Client can process results as they arrive
 *
 * REAL-WORLD EXAMPLES:
 *
 * PostgreSQL Protocol:
 *   - Message types: Query, Parse, Bind, Execute, Sync, etc.
 *   - Prepared statements (parse once, execute many times)
 *   - Cursors (fetch results in chunks)
 *   - COPY protocol (bulk data transfer)
 *
 * MongoDB Wire Protocol:
 *   - BSON format (binary JSON)
 *   - OP_QUERY, OP_INSERT, OP_UPDATE, OP_DELETE
 *   - Database name in every message
 *   - Request ID for matching requests to responses
 *
 * Redis Protocol (RESP):
 *   - Very simple: text-based with prefixes
 *   - *3\r\n$3\r\nSET\r\n$5\r\nmykey\r\n$7\r\nmyvalue\r\n
 *   - Easy to implement and debug
 *   - Human-readable
 */

} // namespace minidb
