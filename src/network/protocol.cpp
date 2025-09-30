/**
 * ============================================================================
 * FILE: protocol.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of network protocol serialization/deserialization.
 *   Converts between C++ objects and network byte streams.
 *
 * WHY THIS FILE EXISTS:
 *   - Implements the "marshalling" logic defined in protocol.h
 *   - Handles byte-level details of message encoding
 *   - Ensures correct endianness for cross-platform compatibility
 *   - Provides robust error handling for malformed messages
 *
 * KEY IMPLEMENTATION DETAILS:
 *   - Uses big-endian (network byte order) for all multi-byte integers
 *   - Length-prefixed strings to handle any content (including nulls)
 *   - Conservative bounds checking to prevent buffer overruns
 *   - Clear error paths for debugging protocol issues
 * ============================================================================
 */

#include "network/protocol.h"
#include "common/logger.h"
#include <cstring>  // For memcpy
#include <arpa/inet.h>  // For htonl, ntohl, htonll, ntohll

namespace minidb {

// ============================================================================
// PROTOCOL UTILITIES IMPLEMENTATION
// ============================================================================

/**
 * Write uint32_t in network byte order (big-endian)
 *
 * WHY BIG-ENDIAN:
 *   - Network byte order standard (RFC 1700)
 *   - Consistent across all platforms
 *   - Most significant byte first (readable in hex dumps)
 *
 * ALGORITHM:
 *   1. Convert host byte order → network byte order (htonl)
 *   2. Extract each byte (4 bytes for uint32)
 *   3. Append to result vector
 */
std::vector<uint8_t> ProtocolUtils::writeUint32(uint32_t value) {
    // Convert to network byte order
    uint32_t net_value = htonl(value);

    std::vector<uint8_t> result(4);
    // Extract bytes (big-endian: most significant byte first)
    result[0] = (net_value >> 24) & 0xFF;
    result[1] = (net_value >> 16) & 0xFF;
    result[2] = (net_value >> 8) & 0xFF;
    result[3] = net_value & 0xFF;

    return result;
}

/**
 * Read uint32_t from network byte order
 *
 * ALGORITHM:
 *   1. Extract 4 bytes from data starting at offset
 *   2. Combine bytes into uint32 (big-endian)
 *   3. Convert network byte order → host byte order (ntohl)
 */
uint32_t ProtocolUtils::readUint32(const std::vector<uint8_t>& data, size_t offset) {
    // Bounds check
    if (offset + 4 > data.size()) {
        LOG_ERROR("Protocol error: insufficient bytes for uint32");
        return 0;
    }

    // Reconstruct uint32 from bytes (big-endian)
    uint32_t net_value =
        (static_cast<uint32_t>(data[offset]) << 24) |
        (static_cast<uint32_t>(data[offset + 1]) << 16) |
        (static_cast<uint32_t>(data[offset + 2]) << 8) |
        static_cast<uint32_t>(data[offset + 3]);

    // Convert to host byte order
    return ntohl(net_value);
}

/**
 * Write int64_t in network byte order
 *
 * NOTE: int64_t for database keys (can be negative)
 */
std::vector<uint8_t> ProtocolUtils::writeInt64(int64_t value) {
    std::vector<uint8_t> result(8);

    // Extract each byte (big-endian)
    for (int i = 0; i < 8; ++i) {
        result[i] = (value >> (56 - i * 8)) & 0xFF;
    }

    return result;
}

/**
 * Read int64_t from network byte order
 */
int64_t ProtocolUtils::readInt64(const std::vector<uint8_t>& data, size_t offset) {
    if (offset + 8 > data.size()) {
        LOG_ERROR("Protocol error: insufficient bytes for int64");
        return 0;
    }

    int64_t result = 0;
    for (int i = 0; i < 8; ++i) {
        result |= (static_cast<int64_t>(data[offset + i]) << (56 - i * 8));
    }

    return result;
}

/**
 * Write length-prefixed string
 *
 * FORMAT:
 *   [4 bytes: length] [N bytes: string data]
 *
 * WHY LENGTH-PREFIX:
 *   - Allows strings to contain any bytes (including null)
 *   - Receiver knows exactly how many bytes to read
 *   - No need to scan for delimiter
 */
std::vector<uint8_t> ProtocolUtils::writeString(const std::string& str) {
    std::vector<uint8_t> result;

    // Write length prefix
    uint32_t len = static_cast<uint32_t>(str.size());
    auto len_bytes = writeUint32(len);
    result.insert(result.end(), len_bytes.begin(), len_bytes.end());

    // Write string bytes
    result.insert(result.end(), str.begin(), str.end());

    return result;
}

/**
 * Read length-prefixed string
 *
 * RETURNS:
 *   pair<string, bytes_consumed>
 *   bytes_consumed = 4 (length) + actual string length
 */
std::pair<std::string, size_t> ProtocolUtils::readString(
    const std::vector<uint8_t>& data, size_t offset) {

    // Read length prefix
    uint32_t len = readUint32(data, offset);
    offset += 4;

    // Bounds check
    if (offset + len > data.size()) {
        LOG_ERROR("Protocol error: string length exceeds data size");
        return {"", 4};
    }

    // Extract string
    std::string str(data.begin() + offset, data.begin() + offset + len);

    return {str, 4 + len};
}

// ============================================================================
// QUERY REQUEST IMPLEMENTATION
// ============================================================================

/**
 * Serialize QueryRequest to bytes
 *
 * WIRE FORMAT:
 *   [4 bytes: total message length]
 *   [1 byte: message type = QUERY_REQUEST]
 *   [4 bytes: SQL length]
 *   [N bytes: SQL string]
 *
 * EXAMPLE:
 *   sql = "SELECT * FROM users"  (20 bytes)
 *   Total length = 1 (type) + 4 (sql length) + 20 (sql) = 25 bytes
 *   Result: [0x00,0x00,0x00,0x19] [0x01] [0x00,0x00,0x00,0x14] "SELECT..."
 */
std::vector<uint8_t> QueryRequest::serialize() const {
    std::vector<uint8_t> result;

    // Calculate payload size
    // 1 (type) + 4 (sql length) + sql.size()
    uint32_t payload_size = 1 + 4 + static_cast<uint32_t>(sql.size());

    // Write total message length (excluding this length field)
    auto len_bytes = ProtocolUtils::writeUint32(payload_size);
    result.insert(result.end(), len_bytes.begin(), len_bytes.end());

    // Write message type
    result.push_back(static_cast<uint8_t>(MessageType::QUERY_REQUEST));

    // Write SQL string (length-prefixed)
    auto sql_bytes = ProtocolUtils::writeString(sql);
    result.insert(result.end(), sql_bytes.begin(), sql_bytes.end());

    return result;
}

/**
 * Deserialize QueryRequest from bytes
 *
 * ALGORITHM:
 *   1. Skip length prefix (already read by caller)
 *   2. Read and verify message type
 *   3. Read SQL string
 *   4. Populate QueryRequest object
 */
QueryRequest QueryRequest::deserialize(const std::vector<uint8_t>& data) {
    QueryRequest req;
    size_t offset = 0;

    // Verify message type (first byte after length prefix)
    if (data.empty() || data[0] != static_cast<uint8_t>(MessageType::QUERY_REQUEST)) {
        LOG_ERROR("Protocol error: expected QUERY_REQUEST message type");
        return req;
    }
    offset += 1;

    // Read SQL string
    auto [sql_str, bytes_read] = ProtocolUtils::readString(data, offset);
    req.sql = sql_str;

    LOG_INFO("Deserialized QueryRequest: " + sql_str);
    return req;
}

// ============================================================================
// QUERY RESPONSE IMPLEMENTATION
// ============================================================================

/**
 * Serialize QueryResponse to bytes
 *
 * WIRE FORMAT:
 *   [4 bytes: total length]
 *   [1 byte: type = QUERY_RESPONSE]
 *   [1 byte: success (1=true, 0=false)]
 *   [4 bytes: rows_affected]
 *   [4 bytes: row count]
 *   For each row:
 *     [8 bytes: key]
 *     [4 bytes: value length]
 *     [N bytes: value string]
 *   If !success:
 *     [4 bytes: error message length]
 *     [N bytes: error message]
 */
std::vector<uint8_t> QueryResponse::serialize() const {
    std::vector<uint8_t> result;
    std::vector<uint8_t> payload;

    // Message type
    payload.push_back(static_cast<uint8_t>(MessageType::QUERY_RESPONSE));

    // Success flag
    payload.push_back(success ? 1 : 0);

    // Rows affected
    auto rows_affected_bytes = ProtocolUtils::writeUint32(
        static_cast<uint32_t>(rows_affected));
    payload.insert(payload.end(), rows_affected_bytes.begin(),
                   rows_affected_bytes.end());

    // Row count
    auto row_count_bytes = ProtocolUtils::writeUint32(
        static_cast<uint32_t>(rows.size()));
    payload.insert(payload.end(), row_count_bytes.begin(), row_count_bytes.end());

    // Each row: key + value
    for (const auto& row : rows) {
        // Write key (8 bytes)
        auto key_bytes = ProtocolUtils::writeInt64(row.key);
        payload.insert(payload.end(), key_bytes.begin(), key_bytes.end());

        // Write value (length-prefixed string)
        auto value_bytes = ProtocolUtils::writeString(row.value);
        payload.insert(payload.end(), value_bytes.begin(), value_bytes.end());
    }

    // If error, include error message
    if (!success && !error_message.empty()) {
        auto error_bytes = ProtocolUtils::writeString(error_message);
        payload.insert(payload.end(), error_bytes.begin(), error_bytes.end());
    }

    // Write total length prefix
    auto len_bytes = ProtocolUtils::writeUint32(
        static_cast<uint32_t>(payload.size()));
    result.insert(result.end(), len_bytes.begin(), len_bytes.end());

    // Append payload
    result.insert(result.end(), payload.begin(), payload.end());

    return result;
}

/**
 * Deserialize QueryResponse from bytes
 */
QueryResponse QueryResponse::deserialize(const std::vector<uint8_t>& data) {
    QueryResponse resp;
    size_t offset = 0;

    // Verify message type
    if (data.empty() || data[0] != static_cast<uint8_t>(MessageType::QUERY_RESPONSE)) {
        LOG_ERROR("Protocol error: expected QUERY_RESPONSE");
        resp.success = false;
        return resp;
    }
    offset += 1;

    // Read success flag
    if (offset >= data.size()) return resp;
    resp.success = (data[offset] == 1);
    offset += 1;

    // Read rows_affected
    resp.rows_affected = ProtocolUtils::readUint32(data, offset);
    offset += 4;

    // Read row count
    uint32_t row_count = ProtocolUtils::readUint32(data, offset);
    offset += 4;

    // Read each row
    for (uint32_t i = 0; i < row_count; ++i) {
        KeyValuePair row;

        // Read key
        row.key = ProtocolUtils::readInt64(data, offset);
        offset += 8;

        // Read value
        auto [value_str, bytes_read] = ProtocolUtils::readString(data, offset);
        row.value = value_str;
        offset += bytes_read;
    }

    // If error, read error message
    if (!resp.success && offset < data.size()) {
        auto [err_msg, bytes_read] = ProtocolUtils::readString(data, offset);
        resp.error_message = err_msg;
    }

    return resp;
}

// ============================================================================
// ERROR RESPONSE IMPLEMENTATION
// ============================================================================

/**
 * Serialize ErrorResponse to bytes
 */
std::vector<uint8_t> ErrorResponse::serialize() const {
    std::vector<uint8_t> result;
    std::vector<uint8_t> payload;

    // Message type
    payload.push_back(static_cast<uint8_t>(MessageType::ERROR_RESPONSE));

    // Error code
    auto code_bytes = ProtocolUtils::writeUint32(static_cast<uint32_t>(code));
    payload.insert(payload.end(), code_bytes.begin(), code_bytes.end());

    // Error message
    auto msg_bytes = ProtocolUtils::writeString(message);
    payload.insert(payload.end(), msg_bytes.begin(), msg_bytes.end());

    // Write length prefix
    auto len_bytes = ProtocolUtils::writeUint32(
        static_cast<uint32_t>(payload.size()));
    result.insert(result.end(), len_bytes.begin(), len_bytes.end());

    // Append payload
    result.insert(result.end(), payload.begin(), payload.end());

    return result;
}

/**
 * Deserialize ErrorResponse from bytes
 */
ErrorResponse ErrorResponse::deserialize(const std::vector<uint8_t>& data) {
    ErrorResponse err;
    size_t offset = 0;

    // Verify message type
    if (data.empty() || data[0] != static_cast<uint8_t>(MessageType::ERROR_RESPONSE)) {
        LOG_ERROR("Protocol error: expected ERROR_RESPONSE");
        return err;
    }
    offset += 1;

    // Read error code
    err.code = static_cast<int32_t>(ProtocolUtils::readUint32(data, offset));
    offset += 4;

    // Read error message
    auto [msg, bytes_read] = ProtocolUtils::readString(data, offset);
    err.message = msg;

    return err;
}

} // namespace minidb
