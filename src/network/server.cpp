/**
 * ============================================================================
 * FILE: server.cpp
 * ============================================================================
 * PURPOSE:
 *   TCP Server implementation - handles network connections and query execution.
 *
 * WHY THIS FILE EXISTS:
 *   - Implements the network layer that makes database accessible remotely
 *   - Bridges network I/O with query processing
 *   - Manages concurrent client connections
 *   - Provides fault isolation (one client error doesn't crash server)
 *
 * KEY IMPLEMENTATION ASPECTS:
 *   - POSIX sockets API for portability (Linux, macOS, BSD)
 *   - Thread-per-connection for simplicity
 *   - Graceful error handling (log and continue)
 *   - Proper resource cleanup (RAII pattern)
 * ============================================================================
 */

#include "network/server.h"
#include "common/logger.h"
#include <sys/socket.h>  // socket(), bind(), listen(), accept()
#include <netinet/in.h>  // sockaddr_in, INADDR_ANY
#include <arpa/inet.h>   // htonl, htons
#include <unistd.h>      // close(), read(), write()
#include <cstring>       // memset
#include <iostream>

namespace minidb {

/**
 * Constructor - initialize server configuration
 *
 * WHY THIS DESIGN:
 *   - Doesn't start server (explicit start() call)
 *   - Allows configuration validation before starting
 *   - Separates construction from execution
 */
TCPServer::TCPServer(uint16_t port, Table* table)
    : port_(port),
      table_(table),
      listen_socket_(-1),
      running_(false) {

    LOG_INFO("TCPServer created on port " + std::to_string(port));
}

/**
 * Destructor - ensure clean shutdown
 *
 * IMPORTANT:
 *   - Must call stop() to clean up resources
 *   - Joins all threads before destruction
 *   - Closes sockets
 */
TCPServer::~TCPServer() {
    stop();
}

/**
 * Start server and begin accepting connections
 *
 * PURPOSE:
 *   Initialize network socket and start background thread to accept clients.
 *
 * SOCKET SETUP STEPS:
 *   1. socket() - Create TCP socket
 *   2. setsockopt() - Set socket options (SO_REUSEADDR)
 *   3. bind() - Bind to port
 *   4. listen() - Start listening for connections
 *   5. Start acceptor thread
 *
 * WHY SO_REUSEADDR:
 *   - Allows immediate restart after crash
 *   - Without it: "Address already in use" error for ~60 seconds
 *   - Essential for development (frequent restarts)
 *
 * ERROR CASES:
 *   - Port already in use → bind() fails
 *   - Permission denied (port < 1024 needs root) → bind() fails
 *   - Too many open files → socket() fails
 */
bool TCPServer::start() {
    // Already running check
    if (running_.load()) {
        LOG_WARN("Server already running");
        return false;
    }

    // Step 1: Create TCP socket
    // AF_INET = IPv4, SOCK_STREAM = TCP, 0 = default protocol
    listen_socket_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_socket_ < 0) {
        LOG_ERROR("Failed to create socket");
        return false;
    }

    // Step 2: Set socket options
    // SO_REUSEADDR allows reusing the port immediately after server stops
    int opt = 1;
    if (setsockopt(listen_socket_, SOL_SOCKET, SO_REUSEADDR,
                   &opt, sizeof(opt)) < 0) {
        LOG_WARN("Failed to set SO_REUSEADDR (not critical)");
    }

    // Step 3: Bind socket to port
    // sockaddr_in structure defines address family, port, and IP
    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;           // IPv4
    address.sin_addr.s_addr = INADDR_ANY;   // Listen on all interfaces (0.0.0.0)
    address.sin_port = htons(port_);        // Port in network byte order

    if (bind(listen_socket_, (struct sockaddr*)&address, sizeof(address)) < 0) {
        LOG_ERROR("Failed to bind to port " + std::to_string(port_));
        close(listen_socket_);
        return false;
    }

    // Step 4: Start listening for connections
    // Backlog of 10 = up to 10 pending connections in queue
    const int BACKLOG = 10;
    if (listen(listen_socket_, BACKLOG) < 0) {
        LOG_ERROR("Failed to listen on socket");
        close(listen_socket_);
        return false;
    }

    // Step 5: Start acceptor thread
    running_.store(true);
    acceptor_thread_ = std::thread(&TCPServer::acceptorThread, this);

    LOG_INFO("Server started successfully on port " + std::to_string(port_));
    return true;
}

/**
 * Stop server gracefully
 *
 * SHUTDOWN SEQUENCE:
 *   1. Set running flag to false
 *   2. Close listening socket (unblocks accept())
 *   3. Wait for acceptor thread to exit
 *   4. Wait for all client threads to finish
 *   5. Clean up resources
 *
 * GRACEFUL vs FORCED:
 *   - Graceful: Allow in-progress queries to complete
 *   - Forced: Kill immediately (we use graceful)
 *
 * TIME TO SHUTDOWN:
 *   - Depends on longest-running query
 *   - Usually < 1 second for simple queries
 *   - Could be longer for complex queries
 */
void TCPServer::stop() {
    // Check if already stopped
    if (!running_.load()) {
        return;
    }

    LOG_INFO("Stopping server...");

    // Step 1: Signal shutdown
    running_.store(false);

    // Step 2: Close listening socket (breaks accept() loop)
    if (listen_socket_ >= 0) {
        close(listen_socket_);
        listen_socket_ = -1;
    }

    // Step 3: Wait for acceptor thread
    if (acceptor_thread_.joinable()) {
        acceptor_thread_.join();
    }

    // Step 4: Wait for all client threads to complete
    for (auto& thread : client_threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    client_threads_.clear();

    LOG_INFO("Server stopped");
}

/**
 * Acceptor thread - continuously accepts incoming connections
 *
 * MAIN LOOP:
 *   while (running) {
 *     client_socket = accept()  // Blocks until connection arrives
 *     spawn thread to handle client
 *   }
 *
 * WHY SEPARATE THREAD:
 *   - accept() is blocking call
 *   - Dedicated thread can wait without blocking main thread
 *   - Allows server to stop cleanly (close socket to unblock)
 *
 * THREAD MANAGEMENT:
 *   - One thread per client (simple but effective)
 *   - Threads auto-clean when client disconnects
 *   - All threads joined on shutdown
 *
 * ERROR HANDLING:
 *   - accept() can fail for various reasons
 *   - Log error but continue (don't crash server)
 *   - If running_ becomes false, exit loop gracefully
 */
void TCPServer::acceptorThread() {
    LOG_INFO("Acceptor thread started");

    while (running_.load()) {
        // Accept incoming connection
        // This blocks until a client connects
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_socket = accept(listen_socket_,
                                   (struct sockaddr*)&client_addr,
                                   &client_len);

        // Check if accept was successful
        if (client_socket < 0) {
            if (running_.load()) {
                // Only log if we're still supposed to be running
                // (if stopped, accept() fails by design)
                LOG_ERROR("accept() failed");
            }
            continue;  // Try again
        }

        LOG_INFO("New client connected, socket fd=" + std::to_string(client_socket));

        // Spawn thread to handle this client
        // Thread will clean itself up when client disconnects
        client_threads_.emplace_back(&TCPServer::handleClient, this, client_socket);
    }

    LOG_INFO("Acceptor thread exiting");
}

/**
 * Handle single client connection
 *
 * PURPOSE:
 *   Process all requests from one client until they disconnect.
 *
 * PROTOCOL FLOW:
 *   1. Read message length (4 bytes)
 *   2. Read message payload (length bytes)
 *   3. Deserialize to QueryRequest
 *   4. Execute SQL query
 *   5. Serialize result to QueryResponse
 *   6. Send response to client
 *   7. Repeat until client disconnects
 *
 * MESSAGE FORMAT (from protocol.h):
 *   [4 bytes: length] [1 byte: type] [payload...]
 *
 * ERROR HANDLING:
 *   - recv() returns 0 → client disconnected cleanly
 *   - recv() returns < 0 → network error
 *   - Parse error → send error response to client
 *   - Any error → log and continue (don't crash server)
 *
 * RESOURCE MANAGEMENT:
 *   - close() socket when done
 *   - Thread exits automatically
 *   - All local objects cleaned up (RAII)
 */
void TCPServer::handleClient(int client_socket) {
    LOG_INFO("Client handler thread started for socket " +
             std::to_string(client_socket));

    // Main client loop - process requests until disconnect
    while (running_.load()) {
        // Step 1: Read message length prefix (4 bytes)
        uint8_t length_bytes[4];
        ssize_t bytes_read = recv(client_socket, length_bytes, 4, 0);

        if (bytes_read == 0) {
            // Client disconnected cleanly
            LOG_INFO("Client disconnected (socket " +
                    std::to_string(client_socket) + ")");
            break;
        } else if (bytes_read < 0) {
            // Network error
            LOG_ERROR("recv() failed for client " +
                     std::to_string(client_socket));
            break;
        } else if (bytes_read < 4) {
            // Incomplete length prefix
            LOG_WARN("Incomplete message length from client");
            break;
        }

        // Parse length (network byte order = big-endian)
        uint32_t message_len = ProtocolUtils::readUint32(
            std::vector<uint8_t>(length_bytes, length_bytes + 4), 0);

        // Sanity check (prevent huge allocations)
        const uint32_t MAX_MESSAGE_SIZE = 10 * 1024 * 1024;  // 10 MB
        if (message_len > MAX_MESSAGE_SIZE) {
            LOG_ERROR("Message too large: " + std::to_string(message_len));
            break;
        }

        // Step 2: Read message payload
        std::vector<uint8_t> message_data(message_len);
        bytes_read = recv(client_socket, message_data.data(), message_len, 0);

        if (bytes_read != static_cast<ssize_t>(message_len)) {
            LOG_ERROR("Failed to read complete message");
            break;
        }

        // Step 3: Deserialize request
        QueryRequest request = QueryRequest::deserialize(message_data);
        if (request.sql.empty()) {
            LOG_ERROR("Failed to deserialize request");
            continue;  // Try next message
        }

        LOG_INFO("Received query: " + request.sql);

        // Step 4: Execute query
        ResultSet result = executeQuery(request.sql);

        // Step 5: Serialize response
        QueryResponse response;
        response.success = result.success;
        response.rows_affected = result.rows_affected;
        response.rows = result.rows;
        response.error_message = result.error_message;

        std::vector<uint8_t> response_bytes = response.serialize();

        // Step 6: Send response to client
        ssize_t bytes_sent = send(client_socket,
                                 response_bytes.data(),
                                 response_bytes.size(),
                                 0);

        if (bytes_sent < 0) {
            LOG_ERROR("Failed to send response");
            break;
        }

        LOG_INFO("Response sent (" + std::to_string(bytes_sent) + " bytes)");
    }

    // Cleanup
    close(client_socket);
    LOG_INFO("Client handler thread exiting for socket " +
             std::to_string(client_socket));
}

/**
 * Execute SQL query using full query processing pipeline
 *
 * PIPELINE:
 *   SQL String → Parser → AST → Optimizer → Plan → Executor → ResultSet
 *
 * WHY THIS ABSTRACTION:
 *   - Separates networking from query processing
 *   - Can be reused for other interfaces (command line, HTTP, etc.)
 *   - Makes testing easier (test without network)
 *
 * ERROR HANDLING:
 *   - Parse errors → ResultSet with success=false, error message
 *   - Optimization errors → same
 *   - Execution errors → same
 *   - Never throws exceptions (always returns ResultSet)
 */
ResultSet TCPServer::executeQuery(const std::string& sql) {
    ResultSet result;

    // Step 1: Parse SQL
    ParsedStatement stmt = parser_.parse(sql);
    if (stmt.type == StatementType::INVALID) {
        result.success = false;
        result.error_message = "Parse error: invalid SQL syntax";
        return result;
    }

    // Step 2: Optimize (generate execution plan)
    auto plan = optimizer_.optimize(stmt);
    if (!plan) {
        result.success = false;
        result.error_message = "Optimization error: could not generate plan";
        return result;
    }

    // Step 3: Execute plan
    Executor executor(table_);
    result = executor.execute(plan);

    return result;
}

} // namespace minidb
