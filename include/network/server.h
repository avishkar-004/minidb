/**
 * ============================================================================
 * FILE: server.h
 * ============================================================================
 * PURPOSE:
 *   TCP Server - Accepts network connections and handles client requests.
 *   This is the "front door" of the database - where clients connect.
 *
 * WHY THIS FILE EXISTS:
 *   - Database needs to accept connections from multiple clients
 *   - Must handle concurrent connections efficiently
 *   - Provides network layer abstraction (hides socket details)
 *   - Coordinates request handling and response sending
 *
 * MAIN RESPONSIBILITIES:
 *   1. Listen for incoming TCP connections on a port
 *   2. Accept new client connections
 *   3. Create worker threads to handle each client
 *   4. Parse incoming requests (using protocol.h)
 *   5. Execute queries (using query engine)
 *   6. Send responses back to clients
 *   7. Handle connection errors and disconnects
 *
 * ARCHITECTURE:
 *
 *   Client 1 ──┐
 *   Client 2 ──┼──→ TCP Server ──→ Worker Threads ──→ Query Engine
 *   Client 3 ──┘      (listen)         (execute)         (storage)
 *
 * KEY DESIGN DECISIONS:
 *
 * 1. Threading Model:
 *    Thread-per-connection (simple but effective)
 *    - Each client gets dedicated thread
 *    - Simple to implement and reason about
 *    - Good for moderate connection counts (< 1000)
 *
 *    Alternative: Thread pool
 *    - Fixed number of threads handle all connections
 *    - Better for high connection counts
 *    - More complex (need work queue)
 *
 * 2. Socket Library:
 *    Raw POSIX sockets (portable, no dependencies)
 *    - Works on Linux, macOS, BSD
 *    - Direct control over all options
 *    - Educational value (learn socket programming)
 *
 *    Alternative: Boost.Asio
 *    - Async I/O (better performance)
 *    - Cross-platform (includes Windows)
 *    - Higher-level abstractions
 *
 * 3. Protocol:
 *    Custom binary protocol (see protocol.h)
 *    - Optimized for our use case
 *    - Simple to implement
 *    - Good learning exercise
 *
 * COMPARISON WITH REAL DATABASES:
 *
 * PostgreSQL:
 *   - Accepts connections on port 5432
 *   - Fork model: Each connection gets separate process
 *   - Postmaster process coordinates
 *   - Shared memory for IPC
 *
 * MySQL:
 *   - Thread-per-connection model (like ours)
 *   - Connection pooling in client libraries
 *   - Can handle 1000s of connections
 *
 * MongoDB:
 *   - Async I/O with event loop
 *   - Thread pool for query execution
 *   - Single-threaded network handling
 *
 * Redis:
 *   - Single-threaded event loop (epoll/kqueue)
 *   - Non-blocking I/O
 *   - Extremely fast for simple operations
 * ============================================================================
 */

#pragma once

#include "network/protocol.h"
#include "query/parser.h"
#include "query/optimizer.h"
#include "query/executor.h"
#include "storage/table.h"
#include "common/types.h"
#include <string>
#include <thread>
#include <vector>
#include <atomic>
#include <memory>

namespace minidb {

/**
 * TCPServer - Multi-threaded TCP server for database queries
 *
 * PURPOSE:
 *   Provides network interface to database.
 *   Manages client connections and query execution.
 *
 * USAGE PATTERN:
 *   1. Create server with port and table
 *   2. Call start() to begin accepting connections
 *   3. Server runs in background
 *   4. Call stop() for graceful shutdown
 *
 * EXAMPLE:
 *   Table users("users", buffer_pool);
 *   TCPServer server(5432, &users);
 *   server.start();
 *   // ... server runs ...
 *   server.stop();
 *
 * THREAD SAFETY:
 *   - start() and stop() can be called from any thread
 *   - Internal state protected by atomic flags
 *   - Each client handled in separate thread
 *   - Table operations use internal locking
 *
 * ERROR HANDLING:
 *   - Connection errors logged but don't crash server
 *   - Malformed requests send error response to client
 *   - Server continues running despite individual failures
 */
class TCPServer {
public:
    /**
     * Construct TCP server
     *
     * PARAMETERS:
     *   port: TCP port to listen on (e.g., 5432)
     *   table: Database table to execute queries against
     *
     * WHY TABLE POINTER:
     *   - Server doesn't own table (may be used elsewhere)
     *   - Table lifetime managed externally
     *   - Allows sharing table across components
     *
     * COMMON PORTS:
     *   - 5432: PostgreSQL (we can use same)
     *   - 3306: MySQL
     *   - 27017: MongoDB
     *   - 6379: Redis
     *
     * EXAMPLE:
     *   TCPServer server(5432, &users_table);
     */
    TCPServer(uint16_t port, Table* table);

    /**
     * Destructor - ensures clean shutdown
     *
     * GUARANTEES:
     *   - All client threads joined
     *   - Listening socket closed
     *   - No resource leaks
     */
    ~TCPServer();

    /**
     * Start accepting connections
     *
     * PURPOSE:
     *   Begin listening for client connections on configured port.
     *   This is non-blocking - returns immediately after starting listener thread.
     *
     * ALGORITHM:
     *   1. Create TCP socket
     *   2. Bind to port
     *   3. Start listening
     *   4. Spawn acceptor thread
     *   5. Return (server runs in background)
     *
     * THREADING:
     *   - Creates acceptor thread that:
     *     - accept() incoming connections
     *     - Spawns worker thread for each client
     *     - Runs until stop() called
     *
     * ERROR HANDLING:
     *   - Returns false if port already in use
     *   - Returns false if insufficient permissions
     *   - Returns true on success
     *
     * EXAMPLE:
     *   if (server.start()) {
     *       std::cout << "Server started on port 5432\n";
     *   } else {
     *       std::cerr << "Failed to start server\n";
     *   }
     */
    bool start();

    /**
     * Stop server and close all connections
     *
     * PURPOSE:
     *   Gracefully shut down server.
     *   Wait for in-flight queries to complete.
     *
     * ALGORITHM:
     *   1. Set running_ flag to false
     *   2. Close listening socket (breaks accept() loop)
     *   3. Wait for acceptor thread to exit
     *   4. Wait for all client threads to complete
     *   5. Clean up resources
     *
     * GRACEFUL SHUTDOWN:
     *   - Existing connections allowed to finish
     *   - New connections rejected
     *   - May take time if long-running queries
     *
     * EXAMPLE:
     *   server.stop();
     *   std::cout << "Server stopped\n";
     */
    void stop();

    /**
     * Check if server is currently running
     *
     * RETURNS:
     *   true if accepting connections, false otherwise
     */
    bool isRunning() const { return running_.load(); }

private:
    /**
     * Acceptor thread function
     *
     * PURPOSE:
     *   Main loop that accepts incoming connections.
     *   Runs in dedicated thread until server stops.
     *
     * ALGORITHM:
     *   while (running) {
     *     1. accept() - wait for client connection
     *     2. Create new client thread
     *     3. Add thread to tracking list
     *     4. Repeat
     *   }
     *
     * SOCKET OPERATIONS:
     *   - accept() blocks until connection arrives
     *   - Returns new socket for that specific client
     *   - Original listening socket continues accepting
     *
     * ERROR HANDLING:
     *   - accept() errors logged but don't stop server
     *   - Invalid connections rejected
     *   - Server continues even if some accepts fail
     */
    void acceptorThread();

    /**
     * Client handler thread function
     *
     * PURPOSE:
     *   Handle all communication with a single client.
     *   Runs in dedicated thread until client disconnects.
     *
     * PARAMETERS:
     *   client_socket: Socket file descriptor for this client
     *
     * ALGORITHM:
     *   while (client connected) {
     *     1. recv() - read message from client
     *     2. Deserialize to QueryRequest
     *     3. Parse SQL (Parser)
     *     4. Optimize query (Optimizer)
     *     5. Execute plan (Executor)
     *     6. Serialize results to QueryResponse
     *     7. send() - write response to client
     *     8. Repeat until client disconnects
     *   }
     *
     * PROTOCOL HANDLING:
     *   - Read message length prefix first
     *   - Then read exact message bytes
     *   - Parse based on message type
     *   - Send appropriate response
     *
     * ERROR CASES:
     *   - Connection lost: Exit thread
     *   - Parse error: Send error response
     *   - Execution error: Send error response with details
     *   - Protocol error: Log and disconnect
     *
     * RESOURCE CLEANUP:
     *   - close() socket when done
     *   - All local objects automatically destroyed (RAII)
     *   - Thread joins on server shutdown
     */
    void handleClient(int client_socket);

    /**
     * Execute query and return result
     *
     * PURPOSE:
     *   Complete query execution pipeline.
     *   Combines Parser → Optimizer → Executor.
     *
     * PARAMETERS:
     *   sql: SQL query string from client
     *
     * RETURNS:
     *   ResultSet with query results or error
     *
     * ALGORITHM:
     *   1. Parse SQL to AST
     *   2. Optimize AST to Plan
     *   3. Execute Plan
     *   4. Return ResultSet
     *
     * ERROR HANDLING:
     *   - Parse errors → ResultSet with success=false
     *   - Execution errors → ResultSet with error message
     *   - All errors caught and converted to ResultSet
     */
    ResultSet executeQuery(const std::string& sql);

    // ========================================================================
    // STATE
    // ========================================================================

    /**
     * Server configuration
     */
    uint16_t port_;                     // TCP port to listen on
    Table* table_;                      // Database table for queries

    /**
     * Socket file descriptors
     */
    int listen_socket_;                 // Listening socket (for accept())

    /**
     * Threading
     */
    std::atomic<bool> running_;         // Is server running?
    std::thread acceptor_thread_;       // Thread that accepts connections
    std::vector<std::thread> client_threads_;  // One thread per client

    /**
     * Query processing components
     */
    Parser parser_;                     // SQL parser
    Optimizer optimizer_;               // Query optimizer
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/**
 * SOCKET PROGRAMMING BASICS:
 *
 * 1. Server Setup:
 *    socket()  - Create socket
 *    bind()    - Bind to port
 *    listen()  - Start listening for connections
 *    accept()  - Accept incoming connection
 *
 * 2. Communication:
 *    send()    - Send data
 *    recv()    - Receive data
 *    close()   - Close connection
 *
 * 3. Socket Options:
 *    SO_REUSEADDR - Allow port reuse (important for development)
 *    TCP_NODELAY  - Disable Nagle's algorithm (lower latency)
 *    SO_KEEPALIVE - Keep connections alive
 *
 * THREAD-PER-CONNECTION MODEL:
 *
 * Advantages:
 *   ✓ Simple to implement and understand
 *   ✓ Isolation (one client can't block another)
 *   ✓ Straightforward state management
 *   ✓ Good for moderate concurrency (< 1000 connections)
 *
 * Disadvantages:
 *   ✗ High memory usage (1 MB stack per thread)
 *   ✗ Thread creation/destruction overhead
 *   ✗ Context switching overhead with many threads
 *   ✗ Doesn't scale to 10,000s of connections (C10K problem)
 *
 * PRODUCTION IMPROVEMENTS:
 *
 * 1. Thread Pool:
 *    - Pre-created threads (avoid creation overhead)
 *    - Work queue for pending requests
 *    - Bounded resource usage
 *
 * 2. Async I/O (epoll/kqueue):
 *    - Single thread handles many connections
 *    - Non-blocking sockets
 *    - Event-driven architecture
 *    - Used by Redis, nginx, Node.js
 *
 * 3. Connection Pooling:
 *    - Keep connections open (avoid handshake overhead)
 *    - Reuse connections for multiple queries
 *    - Client-side feature (not server)
 *
 * 4. Authentication:
 *    - Verify client identity
 *    - Check permissions
 *    - Encrypt connection (TLS/SSL)
 *
 * 5. Rate Limiting:
 *    - Limit queries per second per client
 *    - Prevent abuse
 *    - Protect server resources
 *
 * 6. Metrics:
 *    - Track active connections
 *    - Monitor query latency
 *    - Log slow queries
 *    - Prometheus/Grafana integration
 */

} // namespace minidb
