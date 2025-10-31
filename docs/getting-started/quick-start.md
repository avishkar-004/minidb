# Quick Start Guide

Get MiniDB up and running in 5 minutes!

## Prerequisites

- **Operating System**: Linux, macOS, or BSD
- **Compiler**: GCC 7+ or Clang 5+ (C++17 support)
- **Build Tool**: CMake 3.15+
- **Memory**: At least 1 GB RAM

## Step 1: Build MiniDB (2 minutes)

```bash
# Navigate to project directory
cd minidb

# Create build directory
mkdir build && cd build

# Configure with CMake
cmake ..

# Build (using 4 parallel jobs for speed)
make -j4
```

**Expected output:**
```
[ 25%] Building CXX object CMakeFiles/minidb.dir/src/storage/page.cpp.o
[ 50%] Building CXX object CMakeFiles/minidb.dir/src/storage/bplustree.cpp.o
[ 75%] Building CXX object CMakeFiles/minidb.dir/src/query/executor.cpp.o
[100%] Linking CXX executable minidb
```

## Step 2: Run the Database Server (30 seconds)

```bash
# Start server on default port 5432
./minidb

# Or specify custom port
./minidb --port 6000
```

**Expected output:**
```
[INFO] MiniDB starting...
[INFO] Buffer pool initialized (1000 pages)
[INFO] Table 'default' created
[INFO] TCPServer created on port 5432
[INFO] Server started successfully on port 5432
[INFO] Acceptor thread started
```

## Step 3: Run Your First Query (2 minutes)

### Option A: Using the Built-in CLI

```bash
# In another terminal, connect to the server
./minidb_client --host localhost --port 5432
```

Then run queries:
```sql
-- Insert some data
INSERT INTO users VALUES (1, 'Alice')
INSERT INTO users VALUES (2, 'Bob')
INSERT INTO users VALUES (3, 'Charlie')

-- Query the data
SELECT * FROM users WHERE key = 1
-- Returns: 1 -> Alice

SELECT * FROM users WHERE key = 2
-- Returns: 2 -> Bob

-- Full table scan
SELECT * FROM users
-- Returns:
--   1 -> Alice
--   2 -> Bob
--   3 -> Charlie

-- Update a value
UPDATE users SET value = 'Alice Smith' WHERE key = 1

-- Verify update
SELECT * FROM users WHERE key = 1
-- Returns: 1 -> Alice Smith

-- Delete a row
DELETE FROM users WHERE key = 3

-- Verify deletion
SELECT * FROM users
-- Returns:
--   1 -> Alice Smith
--   2 -> Bob
```

### Option B: Using netcat (for testing)

```bash
# Send a query using netcat
echo -e '\x00\x00\x00\x19\x01SELECT * FROM users' | nc localhost 5432
```

### Option C: Programmatically (C++)

```cpp
#include "network/protocol.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

using namespace minidb;

int main() {
    // Connect to server
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server;
    server.sin_family = AF_INET;
    server.sin_port = htons(5432);
    inet_pton(AF_INET, "127.0.0.1", &server.sin_addr);
    connect(sock, (struct sockaddr*)&server, sizeof(server));

    // Create query
    QueryRequest req;
    req.sql = "SELECT * FROM users WHERE key = 1";
    auto bytes = req.serialize();

    // Send query
    send(sock, bytes.data(), bytes.size(), 0);

    // Receive response
    uint8_t len_buf[4];
    recv(sock, len_buf, 4, 0);
    uint32_t msg_len = ProtocolUtils::readUint32(
        std::vector<uint8_t>(len_buf, len_buf + 4), 0);

    std::vector<uint8_t> response_buf(msg_len);
    recv(sock, response_buf.data(), msg_len, 0);

    // Parse response
    QueryResponse resp = QueryResponse::deserialize(response_buf);

    // Display results
    if (resp.success) {
        for (const auto& row : resp.rows) {
            std::cout << row.key << " -> " << row.value << "\n";
        }
    } else {
        std::cerr << "Error: " << resp.error_message << "\n";
    }

    close(sock);
    return 0;
}
```

## Step 4: Verify Everything Works

Run the test suite:

```bash
# Run all tests
./run_tests

# Run specific test suite
./run_tests --gtest_filter=BPlusTreeTest.*
```

**Expected output:**
```
[==========] Running 28 tests from 3 test suites.
[----------] Global test environment set-up.
[----------] 11 tests from BPlusTreeTest
[ RUN      ] BPlusTreeTest.InsertAndSearch
[       OK ] BPlusTreeTest.InsertAndSearch (2 ms)
...
[==========] 28 tests from 3 test suites ran. (145 ms total)
[  PASSED  ] 28 tests.
```

## Common Operations

### Starting the Server

```bash
# Default configuration (port 5432)
./minidb

# Custom port
./minidb --port 6000

# Custom data directory
./minidb --data-dir /path/to/data

# With verbose logging
./minidb --log-level DEBUG
```

### Stopping the Server

```bash
# Graceful shutdown (Ctrl+C)
^C

# Or send SIGTERM
kill -TERM <pid>
```

### Checking Server Status

```bash
# Check if server is listening
netstat -an | grep 5432

# Or using lsof
lsof -i :5432
```

## Next Steps

Now that you have MiniDB running:

1. **Learn SQL Syntax**: See [SQL Reference](../user-guide/sql-reference.md)
2. **Understand Architecture**: Read [Architecture Overview](../architecture/overview.md)
3. **Build a Client**: Check [Protocol Specification](../protocol/protocol-spec.md)
4. **Explore Features**: Try [Examples](../examples/basic-usage.md)
5. **Performance Tuning**: Read [Performance Guide](../performance/tuning.md)

## Troubleshooting

### Build Errors

**Error: "CMake not found"**
```bash
# macOS
brew install cmake

# Ubuntu/Debian
sudo apt-get install cmake

# CentOS/RHEL
sudo yum install cmake
```

**Error: "C++ compiler too old"**
- Requires GCC 7+ or Clang 5+ for C++17 support
- Update your compiler or specify newer one:
```bash
cmake -DCMAKE_CXX_COMPILER=g++-9 ..
```

### Runtime Errors

**Error: "Address already in use"**
- Port 5432 is already taken
- Use different port: `./minidb --port 6000`
- Or kill existing process: `lsof -ti:5432 | xargs kill`

**Error: "Permission denied" (port < 1024)**
- Ports below 1024 require root privileges
- Use port >= 1024, or run with sudo (not recommended)

**Error: "Cannot allocate memory"**
- Insufficient RAM
- Reduce buffer pool size in config
- Or add more RAM/swap

## Performance Tips

For best performance during testing:

```bash
# Build in Release mode (optimizations enabled)
cmake -DCMAKE_BUILD_TYPE=Release ..
make -j4

# Run with larger buffer pool
./minidb --buffer-size 10000  # 10000 pages = ~40 MB
```

## Learning Resources

- **Tutorial**: [First Steps with MiniDB](first-steps.md)
- **Examples**: [Code Examples](../examples/)
- **Architecture**: [System Design](../architecture/)
- **API Reference**: [Complete API](../api-reference/)

## Getting Help

- **Documentation**: You're reading it! Check other docs in this directory
- **Issues**: Report bugs on GitHub issues
- **Questions**: Use GitHub Discussions

---

**Congratulations!** 🎉 You're now running MiniDB. Happy querying!
