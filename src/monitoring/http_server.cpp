/**
 * ============================================================================
 * FILE: http_server.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the MonitoringHttpServer class, a minimal HTTP/1.1 server
 *   that exposes /health, /metrics, /shards, and /status endpoints.
 *
 * IMPLEMENTATION NOTES:
 *   - Uses POSIX sockets (same approach as the network/server.h TCP server)
 *   - Single-threaded request handling (sequential, not concurrent)
 *   - Parses only the HTTP request line (method + path); ignores headers
 *   - Sends complete HTTP responses with JSON bodies
 *   - Closes connection after each response (no keep-alive)
 *
 * WHY POSIX SOCKETS:
 *   - No external dependencies (no libmicrohttpd, no Boost.Beast)
 *   - Same pattern as the existing network/server.h
 *   - Works on macOS and Linux (our target platforms)
 *   - Educational: shows how HTTP is just text over TCP
 *
 * HTTP PROTOCOL BASICS:
 *   Request:  "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"
 *   Response: "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{...}"
 *
 *   That's it! HTTP is surprisingly simple at its core.
 *
 * ============================================================================
 */

#include "monitoring/http_server.h"
#include "common/logger.h"

// POSIX socket headers
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

#include <sstream>
#include <iomanip>
#include <cstring>
#include <algorithm>

namespace minidb {

// ============================================================================
// CONSTRUCTOR / DESTRUCTOR
// ============================================================================

MonitoringHttpServer::MonitoringHttpServer(MetricsCollector& metrics,
                                           HealthMonitor& health,
                                           ShardManager* shard_manager)
    : metrics_(metrics),
      health_(health),
      shard_manager_(shard_manager) {

    LOG_INFO("MonitoringHttpServer created");
}

MonitoringHttpServer::~MonitoringHttpServer() {
    /**
     * Ensure clean shutdown. If the server is still running when the
     * object is destroyed, stop it to avoid a dangling thread.
     */
    if (running_.load()) {
        stop();
    }
}

// ============================================================================
// SERVER CONTROL
// ============================================================================

bool MonitoringHttpServer::start(uint16_t port) {
    /**
     * Start the HTTP monitoring server.
     *
     * SOCKET SETUP (standard POSIX TCP server pattern):
     *   1. socket()  - Create a TCP socket
     *   2. setsockopt() - Set SO_REUSEADDR for rapid restarts
     *   3. bind()    - Bind to the specified port on all interfaces
     *   4. listen()  - Mark socket as passive (accepting connections)
     *   5. thread()  - Spawn background thread to handle requests
     *
     * SO_REUSEADDR:
     *   Allows the server to bind to a port that was recently used.
     *   Without this, you get "Address already in use" errors for ~60 seconds
     *   after the previous server closes (TIME_WAIT state in TCP).
     *   Essential for development and rapid restarts.
     */
    if (running_.load()) {
        LOG_WARN("MonitoringHttpServer already running");
        return false;
    }

    port_ = port;

    // Step 1: Create TCP socket
    listen_socket_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_socket_ < 0) {
        LOG_ERROR("Failed to create monitoring socket: " +
                  std::string(strerror(errno)));
        return false;
    }

    // Step 2: Set SO_REUSEADDR
    int opt = 1;
    if (setsockopt(listen_socket_, SOL_SOCKET, SO_REUSEADDR,
                   &opt, sizeof(opt)) < 0) {
        LOG_WARN("Failed to set SO_REUSEADDR on monitoring socket");
        // Non-fatal; continue
    }

    // Step 3: Bind to port on all interfaces (0.0.0.0)
    struct sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(port);

    if (bind(listen_socket_, reinterpret_cast<struct sockaddr*>(&server_addr),
             sizeof(server_addr)) < 0) {
        LOG_ERROR("Failed to bind monitoring server to port " +
                  std::to_string(port) + ": " + std::string(strerror(errno)));
        close(listen_socket_);
        listen_socket_ = -1;
        return false;
    }

    // Step 4: Start listening (backlog of 5 pending connections)
    if (listen(listen_socket_, 5) < 0) {
        LOG_ERROR("Failed to listen on monitoring socket: " +
                  std::string(strerror(errno)));
        close(listen_socket_);
        listen_socket_ = -1;
        return false;
    }

    // Step 5: Spawn background thread
    running_.store(true);
    server_thread_ = std::thread(&MonitoringHttpServer::serverLoop, this);

    LOG_INFO("MonitoringHttpServer started on port " + std::to_string(port));
    return true;
}

void MonitoringHttpServer::stop() {
    /**
     * Graceful shutdown sequence:
     *   1. Set running_ = false (tells serverLoop to exit)
     *   2. Close the listening socket (breaks accept() if it's blocking)
     *   3. Join the server thread (wait for it to finish)
     *
     * WHY CLOSE THE SOCKET:
     *   accept() is a blocking call. Setting running_=false alone won't
     *   wake it up. Closing the socket causes accept() to return with
     *   EBADF, which the server loop detects and exits.
     */
    if (!running_.load()) {
        return;
    }

    running_.store(false);

    // Close the listening socket to unblock accept()
    if (listen_socket_ >= 0) {
        close(listen_socket_);
        listen_socket_ = -1;
    }

    // Wait for the server thread to finish
    if (server_thread_.joinable()) {
        server_thread_.join();
    }

    LOG_INFO("MonitoringHttpServer stopped");
}

// ============================================================================
// SERVER LOOP
// ============================================================================

void MonitoringHttpServer::serverLoop() {
    /**
     * Main server loop: accept connections and handle them sequentially.
     *
     * SEQUENTIAL MODEL:
     *   We handle one request at a time. This is fine for monitoring because:
     *   - Monitoring requests are infrequent (every 15-30 seconds from Prometheus)
     *   - Each request takes < 1ms to process
     *   - No need for concurrent request handling
     *
     * The loop exits when running_ becomes false (triggered by stop()).
     */
    LOG_INFO("MonitoringHttpServer listening on port " + std::to_string(port_));

    while (running_.load()) {
        // Accept an incoming connection.
        // This blocks until a client connects or the socket is closed.
        struct sockaddr_in client_addr{};
        socklen_t client_len = sizeof(client_addr);

        int client_socket = accept(listen_socket_,
                                    reinterpret_cast<struct sockaddr*>(&client_addr),
                                    &client_len);

        if (client_socket < 0) {
            // accept() failed. If we're shutting down, this is expected
            // (we closed the listen socket). Otherwise, it's an error.
            if (running_.load()) {
                LOG_WARN("MonitoringHttpServer accept() failed: " +
                         std::string(strerror(errno)));
            }
            continue;
        }

        // Handle this connection (parse request, send response, close)
        handleConnection(client_socket);
    }
}

// ============================================================================
// REQUEST HANDLING
// ============================================================================

void MonitoringHttpServer::handleConnection(int client_socket) {
    /**
     * Handle a single HTTP connection.
     *
     * ALGORITHM:
     *   1. Read raw bytes from socket
     *   2. Parse the HTTP request line (method + path)
     *   3. Route to the appropriate handler based on path
     *   4. Send HTTP response with JSON body
     *   5. Close connection
     *
     * TIMEOUT:
     *   We set a read timeout of 5 seconds to prevent a slow/malicious
     *   client from holding the server thread indefinitely.
     */

    // Set a read timeout to prevent hanging on slow clients
    struct timeval timeout;
    timeout.tv_sec = 5;
    timeout.tv_usec = 0;
    setsockopt(client_socket, SOL_SOCKET, SO_RCVTIMEO,
               &timeout, sizeof(timeout));

    // Read the HTTP request (we only need the first line)
    char buffer[4096];
    ssize_t bytes_read = recv(client_socket, buffer, sizeof(buffer) - 1, 0);

    if (bytes_read <= 0) {
        // Client disconnected or timeout
        close(client_socket);
        return;
    }
    buffer[bytes_read] = '\0';

    // Parse the HTTP request line
    std::string request(buffer, static_cast<size_t>(bytes_read));
    std::string method;
    std::string path;

    if (!parseRequest(request, method, path)) {
        // Malformed request -- send 400 Bad Request
        sendResponse(client_socket, 400, "Bad Request",
                     "{\"error\": \"Malformed HTTP request\"}");
        close(client_socket);
        return;
    }

    // Only support GET requests (monitoring endpoints are read-only)
    if (method != "GET") {
        sendResponse(client_socket, 405, "Method Not Allowed",
                     "{\"error\": \"Only GET method is supported\"}");
        close(client_socket);
        return;
    }

    // Route to the appropriate handler based on path
    int status_code = 200;
    std::string body;

    if (path == "/health") {
        body = handleHealth(status_code);
    } else if (path == "/metrics") {
        body = handleMetrics();
    } else if (path == "/shards") {
        body = handleShards();
    } else if (path == "/status") {
        body = handleStatus(status_code);
    } else {
        // Unknown path -- 404 Not Found
        status_code = 404;
        body = "{\"error\": \"Not Found\", \"available_endpoints\": "
               "[\"/health\", \"/metrics\", \"/shards\", \"/status\"]}";
    }

    // Determine status text from code
    std::string status_text;
    switch (status_code) {
        case 200: status_text = "OK"; break;
        case 404: status_text = "Not Found"; break;
        case 503: status_text = "Service Unavailable"; break;
        default:  status_text = "OK"; break;
    }

    sendResponse(client_socket, status_code, status_text, body);
    close(client_socket);
}

bool MonitoringHttpServer::parseRequest(const std::string& request,
                                         std::string& method,
                                         std::string& path) {
    /**
     * Parse the first line of an HTTP request.
     *
     * EXPECTED FORMAT:
     *   "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n"
     *
     * We extract:
     *   method = "GET"
     *   path   = "/health"
     *
     * We ignore:
     *   - HTTP version (we respond with HTTP/1.1 regardless)
     *   - All headers (we don't need them for monitoring endpoints)
     *   - Request body (monitoring endpoints don't accept POST data)
     */
    // Find the first line (up to \r\n or \n)
    size_t line_end = request.find('\n');
    std::string first_line = request.substr(0, line_end);

    // Remove trailing \r if present
    if (!first_line.empty() && first_line.back() == '\r') {
        first_line.pop_back();
    }

    // Split by spaces: "GET /path HTTP/1.1"
    std::istringstream iss(first_line);
    std::string version;
    iss >> method >> path >> version;

    // Validate we got at least method and path
    return !method.empty() && !path.empty();
}

void MonitoringHttpServer::sendResponse(int client_socket,
                                         int status_code,
                                         const std::string& status_text,
                                         const std::string& body) {
    /**
     * Send a complete HTTP/1.1 response.
     *
     * HTTP RESPONSE FORMAT:
     *   HTTP/1.1 200 OK\r\n
     *   Content-Type: application/json\r\n
     *   Content-Length: 42\r\n
     *   Connection: close\r\n
     *   \r\n
     *   {"status": "HEALTHY", ...}
     *
     * KEY HEADERS:
     *   - Content-Type: application/json -- tells clients this is JSON
     *   - Content-Length: exact byte count of body -- clients know when
     *     the response is complete
     *   - Connection: close -- we close after each response (no keep-alive)
     *   - Access-Control-Allow-Origin: * -- allows browser-based dashboards
     *     to fetch metrics from any origin (CORS)
     */
    std::ostringstream response;
    response << "HTTP/1.1 " << status_code << " " << status_text << "\r\n";
    response << "Content-Type: application/json\r\n";
    response << "Content-Length: " << body.size() << "\r\n";
    response << "Connection: close\r\n";
    response << "Access-Control-Allow-Origin: *\r\n";
    response << "\r\n";
    response << body;

    std::string response_str = response.str();

    // Send the response. Use a loop because send() may not send all bytes
    // at once (though for small monitoring responses, it almost always will).
    size_t total_sent = 0;
    while (total_sent < response_str.size()) {
        ssize_t sent = send(client_socket,
                            response_str.c_str() + total_sent,
                            response_str.size() - total_sent,
                            0);
        if (sent <= 0) {
            // Send failed (client disconnected or error)
            break;
        }
        total_sent += static_cast<size_t>(sent);
    }
}

// ============================================================================
// ENDPOINT HANDLERS
// ============================================================================

std::string MonitoringHttpServer::handleHealth(int& status_code) {
    /**
     * GET /health handler.
     *
     * Returns health status from the HealthMonitor. If the system is in
     * CRITICAL state, we return HTTP 503 (Service Unavailable) so that
     * load balancers and Kubernetes can detect unhealthy instances.
     *
     * HTTP STATUS CODE MAPPING:
     *   HEALTHY/DEGRADED -> 200 OK (instance can still serve traffic)
     *   CRITICAL -> 503 Service Unavailable (remove from load balancer)
     */
    auto health = health_.checkHealth();
    status_code = (health.status == HealthStatus::CRITICAL) ? 503 : 200;
    return health.toJson();
}

std::string MonitoringHttpServer::handleMetrics() {
    /**
     * GET /metrics handler.
     *
     * Returns a snapshot of all performance metrics (throughput, latency,
     * cache rates, transaction counts). Always returns HTTP 200 because
     * the metrics themselves are always available even if the database
     * is unhealthy.
     */
    auto snapshot = metrics_.takeSnapshot();
    return snapshot.toJson();
}

std::string MonitoringHttpServer::handleShards() {
    /**
     * GET /shards handler.
     *
     * Returns shard topology information: how many shards, their status,
     * and record counts. Useful for operators monitoring data distribution
     * and rebalancing progress.
     *
     * If no ShardManager is configured, returns an empty shard list.
     */
    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"shards\": [";

    if (shard_manager_) {
        auto all_metadata = shard_manager_->getAllShardMetadata();
        for (size_t i = 0; i < all_metadata.size(); ++i) {
            const auto& meta = all_metadata[i];
            if (i > 0) oss << ",";
            oss << "\n    {\n"
                << "      \"shard_id\": \"" << meta.shard_id << "\",\n"
                << "      \"status\": \"" << shardStatusToString(meta.status) << "\",\n"
                << "      \"record_count\": " << meta.record_count << "\n"
                << "    }";
        }
        if (!all_metadata.empty()) oss << "\n  ";
    }

    oss << "],\n";
    oss << "  \"total_shards\": "
        << (shard_manager_ ? shard_manager_->getTotalShardCount() : 0) << ",\n";
    oss << "  \"active_shards\": "
        << (shard_manager_ ? shard_manager_->getActiveShardCount() : 0) << "\n";
    oss << "}";

    return oss.str();
}

std::string MonitoringHttpServer::handleStatus(int& status_code) {
    /**
     * GET /status handler.
     *
     * Returns a combined overview: health status + key metrics.
     * This is the "one endpoint to rule them all" for quick status checks.
     *
     * Operators can curl /status to get a complete picture of the database
     * in a single request.
     */
    auto health = health_.checkHealth();
    auto metrics = metrics_.takeSnapshot();

    status_code = (health.status == HealthStatus::CRITICAL) ? 503 : 200;

    std::ostringstream oss;
    oss << "{\n";
    oss << "  \"health\": \"" << healthStatusToString(health.status) << "\",\n";
    oss << "  \"uptime_seconds\": " << std::fixed << std::setprecision(1)
        << health.uptime_seconds << ",\n";
    oss << "  \"total_operations\": "
        << (metrics.total_reads + metrics.total_writes +
            metrics.total_deletes + metrics.total_scans) << ",\n";
    oss << "  \"cache_hit_rate_percent\": " << std::fixed << std::setprecision(2)
        << metrics.getCacheHitRate() << ",\n";
    oss << "  \"active_transactions\": " << metrics.active_transactions << ",\n";
    oss << "  \"active_connections\": " << health.active_connections << ",\n";
    oss << "  \"memory_rss_bytes\": " << health.memory_rss_bytes << ",\n";
    oss << "  \"total_shards\": "
        << (shard_manager_ ? shard_manager_->getTotalShardCount() : 0) << "\n";
    oss << "}";

    return oss.str();
}

} // namespace minidb
