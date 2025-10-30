# MiniDB Wire Protocol Specification

**Version**: 1.0
**Status**: Stable
**Date**: March 15, 2026

## Table of Contents

1. [Overview](#overview)
2. [Protocol Basics](#protocol-basics)
3. [Message Format](#message-format)
4. [Message Types](#message-types)
5. [Data Types](#data-types)
6. [Error Handling](#error-handling)
7. [Connection Lifecycle](#connection-lifecycle)
8. [Implementation Guide](#implementation-guide)
9. [Security Considerations](#security-considerations)

## Overview

The MiniDB wire protocol defines how clients and servers communicate over TCP/IP. It is a binary protocol optimized for simplicity and efficiency.

### Design Goals

- **Simple**: Easy to implement in any language
- **Efficient**: Minimal overhead, binary encoding
- **Robust**: Clear error handling and validation
- **Extensible**: Version field for future enhancements

### Key Features

- Length-prefixed messages (no delimiters)
- Network byte order (big-endian)
- Type-safe message encoding
- Support for variable-length data

## Protocol Basics

### Transport

- **Protocol**: TCP/IP
- **Default Port**: 5432
- **Connection**: One TCP connection per client
- **Encoding**: Binary (not text-based)

### Byte Order

All multi-byte integers use **network byte order** (big-endian):
- Most significant byte first
- Standard for network protocols (RFC 1700)
- Use `htonl()` / `ntohl()` for conversion

**Example**:
```
Value: 0x12345678
Bytes: [0x12, 0x34, 0x56, 0x78]
        ^^^^  MSB (most significant byte)
```

### Message Structure

Every message has the same basic structure:

```
+----------------+----------------+-----------------+
|  Length (4B)   |   Type (1B)    |  Payload (N)    |
+----------------+----------------+-----------------+
```

- **Length**: Total message size (excluding length field itself)
- **Type**: Message type identifier
- **Payload**: Message-specific data

## Message Format

### General Message Layout

```
Offset  Size  Field        Description
------  ----  -----------  -----------------------
0       4     length       Total message length (uint32, big-endian)
4       1     type         Message type (uint8)
5       N     payload      Message-specific payload
```

### Field Details

#### Length Field
- **Type**: `uint32` (4 bytes)
- **Byte Order**: Big-endian
- **Value**: Size of (type + payload), NOT including length field
- **Example**: If type (1 byte) + payload (24 bytes) = 25, length = 25

#### Type Field
- **Type**: `uint8` (1 byte)
- **Values**: See [Message Types](#message-types)

#### Payload Field
- **Type**: Variable, depends on message type
- **Size**: Determined by message type and content

## Message Types

### Type Identifiers

```c
enum MessageType : uint8_t {
    QUERY_REQUEST  = 0x01,    // Client → Server
    QUERY_RESPONSE = 0x02,    // Server → Client
    ERROR_RESPONSE = 0x03     // Server → Client
};
```

### 1. QUERY_REQUEST (0x01)

**Direction**: Client → Server
**Purpose**: Execute a SQL query

#### Format

```
+--------+-----------+---------------+
| Type   | SQL Len   | SQL String    |
| (1B)   | (4B)      | (variable)    |
+--------+-----------+---------------+
| 0x01   | N         | "SELECT..."   |
+--------+-----------+---------------+
```

#### Fields

| Offset | Size | Field      | Type   | Description                  |
|--------|------|------------|--------|------------------------------|
| 0      | 1    | type       | uint8  | 0x01 (QUERY_REQUEST)        |
| 1      | 4    | sql_length | uint32 | Length of SQL string        |
| 5      | N    | sql        | string | SQL query to execute        |

#### Example

SQL Query: `"SELECT * FROM users WHERE key = 42"`

```
Hex dump:
00 00 00 27    # Length: 39 bytes (1 + 4 + 34)
01             # Type: QUERY_REQUEST
00 00 00 22    # SQL Length: 34 bytes
53 45 4C ...   # "SELECT * FROM users WHERE key = 42"
```

Breakdown:
- Total length: 1 (type) + 4 (sql_len) + 34 (sql) = 39 bytes
- SQL length: 34 bytes
- SQL content: 34-byte UTF-8 string

### 2. QUERY_RESPONSE (0x02)

**Direction**: Server → Client
**Purpose**: Return query results

#### Format

```
+--------+---------+--------------+------------+-----------+
| Type   | Success | Rows Affected| Row Count | Rows...   |
| (1B)   | (1B)    | (4B)         | (4B)      | (var)     |
+--------+---------+--------------+------------+-----------+
| 0x02   | 1/0     | N            | M         | ...       |
+--------+---------+--------------+------------+-----------+
```

#### Fields

| Offset | Size | Field          | Type   | Description                    |
|--------|------|----------------|--------|--------------------------------|
| 0      | 1    | type           | uint8  | 0x02 (QUERY_RESPONSE)         |
| 1      | 1    | success        | uint8  | 1 = success, 0 = failure      |
| 2      | 4    | rows_affected  | uint32 | For INSERT/UPDATE/DELETE      |
| 6      | 4    | row_count      | uint32 | Number of rows in result      |
| 10     | var  | rows           | array  | Array of rows (see below)     |
| ...    | var  | error_message  | string | If success=0 (optional)       |

#### Row Format

Each row contains:
```
+--------+-------------+-------------+
| Key    | Value Len   | Value       |
| (8B)   | (4B)        | (variable)  |
+--------+-------------+-------------+
```

| Field       | Type   | Size | Description           |
|-------------|--------|------|-----------------------|
| key         | int64  | 8    | Row key               |
| value_len   | uint32 | 4    | Length of value       |
| value       | string | N    | Value string          |

#### Example: SELECT Result

Query: `SELECT * FROM users WHERE key = 42`
Result: One row: {key: 42, value: "Alice"}

```
Hex dump:
00 00 00 1A    # Length: 26 bytes
02             # Type: QUERY_RESPONSE
01             # Success: true
00 00 00 00    # Rows affected: 0 (SELECT doesn't affect rows)
00 00 00 01    # Row count: 1

# Row 1:
00 00 00 00 00 00 00 2A    # Key: 42 (int64)
00 00 00 05                # Value length: 5
41 6C 69 63 65             # "Alice"
```

#### Example: INSERT Result

Query: `INSERT INTO users VALUES (1, 'Bob')`

```
Hex dump:
00 00 00 0A    # Length: 10 bytes
02             # Type: QUERY_RESPONSE
01             # Success: true
00 00 00 01    # Rows affected: 1
00 00 00 00    # Row count: 0 (no rows returned)
```

### 3. ERROR_RESPONSE (0x03)

**Direction**: Server → Client
**Purpose**: Report error

#### Format

```
+--------+-----------+---------------+---------------+
| Type   | Error Code| Message Len   | Error Message |
| (1B)   | (4B)      | (4B)          | (variable)    |
+--------+-----------+---------------+---------------+
| 0x03   | code      | N             | "Error..."    |
+--------+-----------+---------------+---------------+
```

#### Fields

| Offset | Size | Field         | Type   | Description               |
|--------|------|---------------|--------|---------------------------|
| 0      | 1    | type          | uint8  | 0x03 (ERROR_RESPONSE)    |
| 1      | 4    | error_code    | uint32 | Error code (see below)   |
| 5      | 4    | message_len   | uint32 | Length of error message  |
| 9      | N    | error_message | string | Human-readable error     |

#### Error Codes

| Code | Name                | Description                    |
|------|---------------------|--------------------------------|
| 1000 | PARSE_ERROR         | SQL syntax error              |
| 1001 | EXECUTION_ERROR     | Query execution failed        |
| 1002 | DUPLICATE_KEY       | Key already exists            |
| 1003 | KEY_NOT_FOUND       | Key doesn't exist             |
| 1004 | PROTOCOL_ERROR      | Malformed message             |
| 1005 | INTERNAL_ERROR      | Server internal error         |

#### Example

Error: Parse error on malformed SQL

```
Hex dump:
00 00 00 25    # Length: 37 bytes
03             # Type: ERROR_RESPONSE
00 00 03 E8    # Error code: 1000 (PARSE_ERROR)
00 00 00 1C    # Message length: 28
50 61 72 ...   # "Parse error: invalid syntax"
```

## Data Types

### Primitive Types

#### uint32 (4 bytes, big-endian)

```c
uint32_t value = 0x12345678;

// Serialize:
bytes[0] = (value >> 24) & 0xFF;  // 0x12
bytes[1] = (value >> 16) & 0xFF;  // 0x34
bytes[2] = (value >> 8) & 0xFF;   // 0x56
bytes[3] = value & 0xFF;          // 0x78

// Deserialize:
uint32_t value =
    (bytes[0] << 24) |
    (bytes[1] << 16) |
    (bytes[2] << 8) |
    bytes[3];
```

#### int64 (8 bytes, big-endian)

```c
int64_t value = 42;

// Serialize:
for (int i = 0; i < 8; i++) {
    bytes[i] = (value >> (56 - i*8)) & 0xFF;
}

// Deserialize:
int64_t value = 0;
for (int i = 0; i < 8; i++) {
    value |= (int64_t)bytes[i] << (56 - i*8);
}
```

#### string (length-prefixed UTF-8)

```c
// Format: [4 bytes length][N bytes data]

// Serialize:
uint32_t len = strlen(str);
write_uint32(len);
write_bytes(str, len);

// Deserialize:
uint32_t len = read_uint32();
char* str = read_bytes(len);
```

### Composite Types

#### Array of Rows

```c
// Format: [row count][row 1][row 2]...[row N]

// Row format:
struct Row {
    int64_t key;       // 8 bytes
    string value;      // 4 + N bytes
};
```

## Error Handling

### Client-Side Errors

**Malformed Request**:
- Server responds with ERROR_RESPONSE (code 1004)
- Connection remains open
- Client can send another request

**Protocol Version Mismatch** (future):
- Server sends ERROR_RESPONSE
- Server may close connection
- Client should reconnect with correct version

### Server-Side Errors

**Parse Error**:
- SQL syntax invalid
- ERROR_RESPONSE with code 1000
- Includes specific error message

**Execution Error**:
- Query failed (duplicate key, key not found, etc.)
- ERROR_RESPONSE with code 1001-1003
- Includes context in error message

**Internal Error**:
- Unexpected server failure
- ERROR_RESPONSE with code 1005
- Connection may be closed

### Network Errors

**Connection Lost**:
- TCP connection drops
- Client should reconnect and retry
- In-flight queries may be lost

**Timeout** (implementation-specific):
- Long-running queries
- Client should set appropriate timeout
- Server may kill long queries (future)

## Connection Lifecycle

### Connection Establishment

```
Client                          Server
  |                               |
  |------- TCP SYN ------------->|
  |<------ TCP SYN-ACK ----------|
  |------- TCP ACK ------------->|
  |                               |
  | TCP connection established    |
```

No authentication handshake (in current version).

### Query Execution

```
Client                          Server
  |                               |
  |--- QUERY_REQUEST ----------->|
  |                               | (parse SQL)
  |                               | (execute query)
  |<-- QUERY_RESPONSE ------------|
  |                               |
```

### Multiple Queries

```
Client                          Server
  |                               |
  |--- QUERY_REQUEST (1) -------->|
  |<-- QUERY_RESPONSE (1) --------|
  |                               |
  |--- QUERY_REQUEST (2) -------->|
  |<-- QUERY_RESPONSE (2) --------|
  |                               |
```

Queries are **sequential** (not pipelined).
Each request waits for response before sending next.

### Connection Termination

```
Client                          Server
  |                               |
  |------- TCP FIN ------------->|
  |<------ TCP ACK --------------|
  |<------ TCP FIN --------------|
  |------- TCP ACK ------------->|
  |                               |
  | Connection closed             |
```

Clean shutdown:
- Client calls `close(socket)`
- Server detects disconnect
- Server cleans up resources

## Implementation Guide

### C++ Client Example

```cpp
#include "network/protocol.h"
#include <sys/socket.h>
#include <netinet/in.h>

using namespace minidb;

// 1. Connect
int sock = socket(AF_INET, SOCK_STREAM, 0);
struct sockaddr_in server;
server.sin_family = AF_INET;
server.sin_port = htons(5432);
inet_pton(AF_INET, "127.0.0.1", &server.sin_addr);
connect(sock, (struct sockaddr*)&server, sizeof(server));

// 2. Send query
QueryRequest req;
req.sql = "SELECT * FROM users WHERE key = 42";
std::vector<uint8_t> req_bytes = req.serialize();
send(sock, req_bytes.data(), req_bytes.size(), 0);

// 3. Receive response
uint8_t len_buf[4];
recv(sock, len_buf, 4, 0);
uint32_t msg_len = ProtocolUtils::readUint32(
    std::vector<uint8_t>(len_buf, len_buf + 4), 0);

std::vector<uint8_t> resp_buf(msg_len);
recv(sock, resp_buf.data(), msg_len, 0);

// 4. Parse response
QueryResponse resp = QueryResponse::deserialize(resp_buf);
for (const auto& row : resp.rows) {
    std::cout << row.key << " -> " << row.value << "\n";
}

// 5. Close
close(sock);
```

### Python Client Example

```python
import struct
import socket

# 1. Connect
sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
sock.connect(('localhost', 5432))

# 2. Build query request
sql = "SELECT * FROM users WHERE key = 42"
sql_bytes = sql.encode('utf-8')

# Message: [length][type][sql_len][sql]
msg = struct.pack('!I', 1 + 4 + len(sql_bytes))  # length
msg += struct.pack('!B', 1)                       # type
msg += struct.pack('!I', len(sql_bytes))          # sql length
msg += sql_bytes                                  # sql

# 3. Send
sock.sendall(msg)

# 4. Receive length
resp_len = struct.unpack('!I', sock.recv(4))[0]

# 5. Receive payload
resp_data = sock.recv(resp_len)

# 6. Parse response
offset = 0
msg_type = struct.unpack('!B', resp_data[offset:offset+1])[0]
offset += 1

if msg_type == 2:  # QUERY_RESPONSE
    success = struct.unpack('!B', resp_data[offset:offset+1])[0]
    offset += 1
    rows_affected = struct.unpack('!I', resp_data[offset:offset+4])[0]
    offset += 4
    row_count = struct.unpack('!I', resp_data[offset:offset+4])[0]
    offset += 4

    for _ in range(row_count):
        key = struct.unpack('!q', resp_data[offset:offset+8])[0]
        offset += 8
        val_len = struct.unpack('!I', resp_data[offset:offset+4])[0]
        offset += 4
        value = resp_data[offset:offset+val_len].decode('utf-8')
        offset += val_len
        print(f"{key} -> {value}")

# 7. Close
sock.close()
```

## Security Considerations

### Current Version

**No Authentication**: Anyone can connect and execute queries.

**No Encryption**: All data sent in plaintext.

**No Authorization**: No user/permission system.

### Recommendations for Production

1. **Add TLS/SSL**:
   - Encrypt all network traffic
   - Prevent eavesdropping
   - Verify server identity

2. **Implement Authentication**:
   - Add handshake with username/password
   - Or use certificate-based auth

3. **Add Authorization**:
   - Per-user permissions
   - Per-table access control

4. **Rate Limiting**:
   - Prevent DoS attacks
   - Limit queries per second

5. **Input Validation**:
   - Already done (protocol validation)
   - Add SQL injection prevention

### Future Protocol Versions

Version 2.0 might include:
- Protocol version field
- Authentication handshake
- Encrypted payloads
- Compression support
- Batch operations

## Appendix: Complete Example Session

```
# Client connects
TCP handshake...

# Client sends: SELECT * FROM users WHERE key = 1
→ 00 00 00 27                    # Length: 39
→ 01                              # Type: QUERY_REQUEST
→ 00 00 00 22                    # SQL length: 34
→ 53 45 4C 45 43 54 20 2A 20 ... # "SELECT * FROM users WHERE key = 1"

# Server responds: 1 row found
← 00 00 00 1A                    # Length: 26
← 02                              # Type: QUERY_RESPONSE
← 01                              # Success: true
← 00 00 00 00                    # Rows affected: 0
← 00 00 00 01                    # Row count: 1
← 00 00 00 00 00 00 00 01        # Key: 1
← 00 00 00 05                    # Value length: 5
← 41 6C 69 63 65                 # "Alice"

# Client disconnects
TCP teardown...
```

---

**For implementation details**: See `include/network/protocol.h` and `src/network/protocol.cpp`
**For server implementation**: See `include/network/server.h` and `src/network/server.cpp`
