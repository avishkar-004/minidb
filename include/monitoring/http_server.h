/**
 * ============================================================================
 * FILE: http_server.h
 * ============================================================================
 * PURPOSE:
 *   Minimal HTTP/1.1 server that exposes monitoring endpoints for MiniDB.
 *   Provides JSON health checks, metrics, and shard topology information
 *   via standard HTTP GET requests.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases expose monitoring data over HTTP
 *   - Minimal HTTP/1.1 protocol implementation (request parsing, response)
 *   - POSIX socket programming for a simple server
 *   - Background thread architecture for non-blocking monitoring
 *
 * KEY CONCEPTS:
 *
 * 1. WHY AN HTTP MONITORING SERVER:
 *    Modern databases expose an HTTP endpoint for monitoring tools to scrape.
 *    This enables integration with:
 *      - Prometheus (scrapes /metrics every 15 seconds)
 *      - Kubernetes (hits /health for liveness/readiness probes)
 *      - Grafana dashboards (visualizes metrics over time)
 *      - Load balancers (checks /health to route traffic)
 *      - curl/wget (operators can quickly check status from terminal)
 *
 * 2. SUPPORTED ENDPOINTS:
 *
 *    GET /health   -> JSON health status (memory, disk, connections)
 *                     HTTP 200 if healthy, 503 if critical
 *
 *    GET /metrics  -> JSON metrics dump (ops/sec, latency, cache rates)
 *                     Always HTTP 200
 *
 *    GET /shards   -> JSON shard topology (shard IDs, status, record counts)
 *                     Always HTTP 200
 *
 *    GET /status   -> JSON overall database status (combines health + metrics)
 *                     HTTP 200 if healthy, 503 if critical
 *
 *    Other paths   -> HTTP 404 Not Found
 *
 * 3. MINIMAL HTTP IMPLEMENTATION:
 *    We only implement the bare minimum of HTTP/1.1:
 *      - Parse the first line: "GET /path HTTP/1.1\r\n"
 *      - Ignore all headers (we don't need them for GET requests)
 *      - Send response: "HTTP/1.1 200 OK\r\n..." with JSON body
 *      - Close connection after response (no keep-alive)
 *
 *    This is intentionally simple. A production system would use a real
 *    HTTP library (libmicrohttpd, Boost.Beast, cpp-httplib).
 *
 * 4. THREADING MODEL:
 *    The HTTP server runs in a single background thread:
 *      - Main thread calls start() -> spawns listener thread
 *      - Listener thread: accept() -> parse request -> send response -> close
 *      - One connection at a time (sequential, not concurrent)
 *      - Acceptable for monitoring (low traffic, short-lived connections)
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - CockroachDB: Full HTTP server with /_status/vars, /_health, debug UI
 *   - Prometheus: Built for HTTP scraping (native exposition format)
 *   - PostgreSQL: No built-in HTTP; uses pg_stat views + external exporters
 *   - MySQL: Performance Schema + mysqld_exporter for Prometheus
 *   - MongoDB: serverStatus() exposed via mongod HTTP interface
 *
 * ============================================================================
 */

#pragma once

#include "monitoring/metrics.h"
#include "monitoring/health.h"
#include "sharding/shard_manager.h"
#include <string>
#include <thread>
#include <atomic>

namespace minidb {

// ============================================================================
// HTTP MONITORING SERVER CLASS
// ============================================================================

/**
 * MonitoringHttpServer exposes database monitoring data over HTTP.
 *
 * ARCHITECTURE:
 *
 *   curl/Prometheus/k8s
 *         |
 *         v (HTTP GET)
 *   MonitoringHttpServer (background thread)
 *     |-- /health  -> HealthMonitor::checkHealth()  -> JSON
 *     |-- /metrics -> MetricsCollector::takeSnapshot() -> JSON
 *     |-- /shards  -> ShardManager::getAllShardMetadata() -> JSON
 *     +-- /status  -> Combined health + metrics summary -> JSON
 *
 * LIFECYCLE:
 *   1. Construct with references to monitoring components
 *   2. Call start(port) to begin listening
 *   3. Server runs in background thread
 *   4. Call stop() for graceful shutdown
 *
 * EXAMPLE USAGE:
 *   MetricsCollector metrics;
 *   HealthMonitor health;
 *   ShardManager shards;
 *
 *   MonitoringHttpServer http(metrics, health, &shards);
 *   http.start(8080);
 *
 *   // Server now responds to:
 *   //   curl http://localhost:8080/health
 *   //   curl http://localhost:8080/metrics
 *   //   curl http://localhost:8080/shards
 *
 *   http.stop();
 *
 * THREAD SAFETY:
 *   - start() and stop() can be called from any thread
 *   - Internal state protected by atomic running_ flag
 *   - MetricsCollector and HealthMonitor are thread-safe
 *   - ShardManager uses internal mutex
 */
class MonitoringHttpServer {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct a monitoring HTTP server.
     *
     * @param metrics Reference to the MetricsCollector for /metrics endpoint
     * @param health Reference to the HealthMonitor for /health endpoint
     * @param shard_manager Optional pointer to ShardManager for /shards endpoint.
     *        If nullptr, /shards returns an empty shard list.
     */
    MonitoringHttpServer(MetricsCollector& metrics,
                         HealthMonitor& health,
                         ShardManager* shard_manager = nullptr);

    /**
     * Destructor. Calls stop() if the server is still running.
     */
    ~MonitoringHttpServer();

    // Disable copy/move (owns a socket and thread)
    MonitoringHttpServer(const MonitoringHttpServer&) = delete;
    MonitoringHttpServer& operator=(const MonitoringHttpServer&) = delete;

    // ========================================================================
    // SERVER CONTROL
    // ========================================================================

    /**
     * Start the HTTP server on the specified port.
     *
     * ALGORITHM:
     *   1. Create TCP socket
     *   2. Set SO_REUSEADDR (allow rapid restart during development)
     *   3. Bind to 0.0.0.0:port (accept connections from any interface)
     *   4. Start listening (backlog of 5)
     *   5. Spawn background thread to accept and handle connections
     *
     * @param port TCP port to listen on (default: 8080)
     * @return true if server started successfully, false on error
     *
     * ERROR CASES:
     *   - Port already in use (another process or previous instance)
     *   - Insufficient permissions (ports < 1024 need root on Unix)
     *   - Socket creation failure (resource exhaustion)
     */
    bool start(uint16_t port = 8080);

    /**
     * Stop the HTTP server gracefully.
     *
     * ALGORITHM:
     *   1. Set running_ flag to false
     *   2. Close the listening socket (breaks accept() loop)
     *   3. Join the server thread
     *
     * After stop() returns, no more requests will be accepted.
     */
    void stop();

    /**
     * Check if the server is currently running.
     */
    bool isRunning() const { return running_.load(); }

    /**
     * Get the port the server is listening on.
     */
    uint16_t getPort() const { return port_; }

private:
    // ========================================================================
    // INTERNAL METHODS
    // ========================================================================

    /**
     * Main server loop (runs in background thread).
     *
     * ALGORITHM:
     *   while (running_):
     *     1. accept() incoming connection
     *     2. Read HTTP request (just the first line)
     *     3. Parse method and path
     *     4. Route to appropriate handler
     *     5. Send HTTP response
     *     6. Close connection
     *
     * CONNECTION MODEL:
     *   Sequential (one connection at a time). Monitoring endpoints are
     *   lightweight (< 1ms to compute), so concurrent handling isn't needed.
     *   Each connection is short-lived (no keep-alive).
     */
    void serverLoop();

    /**
     * Handle a single HTTP connection.
     *
     * Reads the HTTP request, routes to the correct handler, and sends
     * the response. Closes the connection when done.
     *
     * @param client_socket File descriptor for the accepted connection
     */
    void handleConnection(int client_socket);

    /**
     * Parse the HTTP request line to extract method and path.
     *
     * EXPECTED FORMAT: "GET /path HTTP/1.1\r\n..."
     *
     * We only care about the first line. All headers are ignored because
     * our endpoints don't need them (no authentication, no content-type
     * negotiation, no cookies).
     *
     * @param request Raw request string
     * @param method Output: HTTP method (e.g., "GET")
     * @param path Output: Request path (e.g., "/health")
     * @return true if parsing succeeded, false for malformed requests
     */
    bool parseRequest(const std::string& request,
                      std::string& method,
                      std::string& path);

    /**
     * Send an HTTP response on the given socket.
     *
     * Constructs a complete HTTP/1.1 response with:
     *   - Status line (e.g., "HTTP/1.1 200 OK")
     *   - Content-Type: application/json
     *   - Content-Length header
     *   - Connection: close
     *   - Empty line separator
     *   - JSON body
     *
     * @param client_socket Socket to send on
     * @param status_code HTTP status code (200, 404, 503)
     * @param status_text HTTP status text ("OK", "Not Found", etc.)
     * @param body Response body (JSON string)
     */
    void sendResponse(int client_socket,
                      int status_code,
                      const std::string& status_text,
                      const std::string& body);

    // ========================================================================
    // ENDPOINT HANDLERS
    // ========================================================================

    /**
     * Handle GET /health
     *
     * Returns JSON health status from HealthMonitor.
     * HTTP 200 if healthy/degraded, 503 if critical.
     *
     * @return JSON string with health information
     */
    std::string handleHealth(int& status_code);

    /**
     * Handle GET /metrics
     *
     * Returns JSON metrics snapshot from MetricsCollector.
     * Always HTTP 200.
     *
     * @return JSON string with all metrics
     */
    std::string handleMetrics();

    /**
     * Handle GET /shards
     *
     * Returns JSON shard topology from ShardManager.
     * Always HTTP 200.
     *
     * @return JSON string with shard information
     */
    std::string handleShards();

    /**
     * Handle GET /status
     *
     * Returns a combined status overview (health + key metrics).
     * HTTP 200 if healthy, 503 if critical.
     *
     * @return JSON string with combined status
     */
    std::string handleStatus(int& status_code);

    // ========================================================================
    // INTERNAL STATE
    // ========================================================================

    /** Reference to metrics collector for /metrics endpoint. */
    MetricsCollector& metrics_;

    /** Reference to health monitor for /health endpoint. */
    HealthMonitor& health_;

    /** Optional pointer to shard manager for /shards endpoint. */
    ShardManager* shard_manager_;

    /** TCP port the server is listening on. */
    uint16_t port_ = 0;

    /** Listening socket file descriptor. */
    int listen_socket_ = -1;

    /** Flag indicating whether the server is running. */
    std::atomic<bool> running_{false};

    /** Background thread running the server loop. */
    std::thread server_thread_;
};

} // namespace minidb
