/**
 * ============================================================================
 * FILE: health.h
 * ============================================================================
 * PURPOSE:
 *   Health monitoring system for the MiniDB database. Tracks resource usage
 *   (memory, disk, connections) and provides an overall health assessment
 *   that operators can use to detect problems before they cause outages.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases implement health checks (used by load balancers, k8s)
 *   - System resource monitoring (memory RSS, heap, disk usage)
 *   - Health status aggregation (combining multiple signals into one status)
 *   - Why health endpoints matter for production reliability
 *
 * KEY CONCEPTS:
 *
 * 1. HEALTH STATUS LEVELS:
 *    Databases report health in discrete levels, similar to a traffic light:
 *
 *    HEALTHY:   Everything is normal. All resources within safe limits.
 *               Load balancers route traffic here. Kubernetes keeps pod running.
 *
 *    DEGRADED:  Some resource is approaching its limit. The database still works
 *               but performance may be impacted. Operators should investigate.
 *               Example: Memory usage at 85%, cache hit rate dropping.
 *
 *    CRITICAL:  A resource is at or near exhaustion. Immediate action needed.
 *               Load balancers should stop routing new traffic. Pager goes off.
 *               Example: Disk 95% full, no more write capacity.
 *
 * 2. WHY HEALTH MONITORING:
 *    - Load balancers need to know which instances are healthy
 *    - Kubernetes liveness/readiness probes check health endpoints
 *    - Operators need early warning before outages
 *    - Automated remediation (restart, failover) triggers on health status
 *
 * 3. WHAT TO MONITOR:
 *    - Memory: RSS (physical), heap usage, buffer pool utilization
 *    - Disk: Data directory size, available space, I/O latency
 *    - Connections: Active count, connection pool exhaustion
 *    - Internal state: Transaction backlog, replication lag, shard health
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - PostgreSQL: pg_isready tool, custom health check queries
 *   - MySQL: mysqladmin ping, SELECT 1 for liveness
 *   - MongoDB: db.serverStatus().ok, rs.status() for replica health
 *   - CockroachDB: /_health endpoint (HTTP), _status/vars for metrics
 *   - Redis: PING command, INFO for detailed status
 *
 * ============================================================================
 */

#pragma once

#include <string>
#include <cstdint>
#include <chrono>
#include <mutex>
#include <atomic>

namespace minidb {

// ============================================================================
// HEALTH STATUS ENUMERATION
// ============================================================================

/**
 * Overall system health level.
 *
 * USAGE IN LOAD BALANCING:
 *   - HEALTHY:  Accept new connections and queries
 *   - DEGRADED: Accept queries but log warnings, alert operators
 *   - CRITICAL: Reject new connections, trigger failover if possible
 *
 * MAPPING TO HTTP STATUS CODES (for /health endpoint):
 *   - HEALTHY:  200 OK
 *   - DEGRADED: 200 OK (but body indicates degraded)
 *   - CRITICAL: 503 Service Unavailable
 */
enum class HealthStatus {
    HEALTHY,     // All systems nominal
    DEGRADED,    // Some resource approaching limit
    CRITICAL     // Immediate attention required
};

/**
 * Convert HealthStatus to a human-readable string.
 */
inline std::string healthStatusToString(HealthStatus status) {
    switch (status) {
        case HealthStatus::HEALTHY:  return "HEALTHY";
        case HealthStatus::DEGRADED: return "DEGRADED";
        case HealthStatus::CRITICAL: return "CRITICAL";
        default:                     return "UNKNOWN";
    }
}

// ============================================================================
// HEALTH SNAPSHOT STRUCTURE
// ============================================================================

/**
 * Point-in-time snapshot of system health information.
 *
 * PURPOSE:
 *   Captures all resource usage metrics and the computed overall health
 *   status at a specific moment. Returned by HealthMonitor::checkHealth()
 *   and serialized to JSON for the /health HTTP endpoint.
 *
 * DESIGN:
 *   All fields are plain types (no atomics) because a snapshot is immutable
 *   after creation -- it captures a frozen view of the system state.
 */
struct HealthSnapshot {
    // Overall computed health status
    HealthStatus status = HealthStatus::HEALTHY;

    // Memory usage (in bytes)
    uint64_t memory_rss_bytes = 0;         // Resident Set Size (physical RAM used)
    uint64_t memory_heap_bytes = 0;        // Heap allocation from malloc/new

    // Disk usage (in bytes)
    uint64_t disk_data_size_bytes = 0;     // Total size of data directory
    uint64_t disk_available_bytes = 0;     // Free space on data partition

    // Connection tracking
    uint32_t active_connections = 0;       // Currently open client connections
    uint32_t max_connections = 0;          // Configured connection limit

    // Uptime
    std::chrono::steady_clock::time_point start_time;
    double uptime_seconds = 0.0;           // Seconds since server start

    /**
     * Serialize this health snapshot to a JSON string.
     *
     * Produces human-readable JSON for the /health HTTP endpoint.
     * Includes all resource metrics and the overall status.
     */
    std::string toJson() const;
};

// ============================================================================
// HEALTH MONITOR CLASS
// ============================================================================

/**
 * HealthMonitor tracks system resource usage and computes an overall
 * health assessment for the database.
 *
 * ARCHITECTURE:
 *
 *   HealthMonitor
 *     |-- Memory checker (RSS, heap via platform APIs)
 *     |-- Disk checker (data directory size, free space)
 *     |-- Connection tracker (active count vs max)
 *     +-- Health assessor (combines all signals into one status)
 *
 * THRESHOLDS:
 *   The health assessment uses configurable thresholds:
 *     - Memory usage > 80% of system RAM => DEGRADED
 *     - Memory usage > 95% => CRITICAL
 *     - Disk usage > 80% of partition => DEGRADED
 *     - Disk usage > 95% => CRITICAL
 *     - Connections > 80% of max => DEGRADED
 *     - Connections > 95% of max => CRITICAL
 *
 *   The overall status is the WORST of all individual checks.
 *   (If memory is HEALTHY but disk is DEGRADED, overall is DEGRADED.)
 *
 * THREAD SAFETY:
 *   - Connection count uses atomic counter (updated from network threads)
 *   - Memory/disk checks use platform APIs (thread-safe)
 *   - checkHealth() can be called from any thread
 *
 * EXAMPLE USAGE:
 *   HealthMonitor monitor("/var/data/minidb", 100);
 *   monitor.incrementConnections();  // New client connected
 *
 *   auto health = monitor.checkHealth();
 *   if (health.status == HealthStatus::CRITICAL) {
 *       LOG_FATAL("System critical! Disk: " + to_string(health.disk_available_bytes));
 *   }
 *
 *   std::cout << health.toJson() << std::endl;
 */
class HealthMonitor {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct a HealthMonitor.
     *
     * @param data_directory Path to the database data directory (for disk
     *        usage monitoring). If empty, disk checks are skipped.
     * @param max_connections Maximum allowed client connections. Used to
     *        compute connection utilization percentage.
     */
    explicit HealthMonitor(const std::string& data_directory = "",
                           uint32_t max_connections = 100);

    ~HealthMonitor() = default;

    // ========================================================================
    // HEALTH ASSESSMENT
    // ========================================================================

    /**
     * Perform a full health check and return a snapshot.
     *
     * ALGORITHM:
     *   1. Check memory usage (RSS and heap)
     *   2. Check disk usage (data directory size, free space)
     *   3. Check connection utilization
     *   4. Compute uptime
     *   5. Aggregate into overall status (worst of all checks)
     *
     * @return HealthSnapshot with all resource metrics and overall status
     *
     * THREAD SAFETY: Safe to call from any thread.
     * COST: Involves system calls (getrusage, statvfs), so ~1ms typical.
     *        Don't call on every query; call periodically (every 5-30 seconds).
     */
    HealthSnapshot checkHealth() const;

    // ========================================================================
    // CONNECTION TRACKING
    // ========================================================================

    /**
     * Increment active connection count (called when client connects).
     */
    void incrementConnections();

    /**
     * Decrement active connection count (called when client disconnects).
     */
    void decrementConnections();

    /**
     * Get current active connection count.
     */
    uint32_t getActiveConnections() const;

    // ========================================================================
    // CONFIGURATION
    // ========================================================================

    /**
     * Set the data directory path for disk monitoring.
     *
     * @param path Path to the data directory
     */
    void setDataDirectory(const std::string& path);

    /**
     * Set the maximum connection limit.
     *
     * @param max_conn Maximum number of connections
     */
    void setMaxConnections(uint32_t max_conn);

private:
    // ========================================================================
    // INTERNAL HELPERS
    // ========================================================================

    /**
     * Get current process memory usage (RSS) in bytes.
     *
     * PLATFORM-SPECIFIC:
     *   - macOS: Uses mach_task_basic_info via task_info()
     *   - Linux: Reads /proc/self/status for VmRSS
     *   - Fallback: Returns 0 on unsupported platforms
     *
     * RSS (Resident Set Size) measures physical RAM pages currently
     * mapped to this process. It includes:
     *   - Code pages (shared with other processes)
     *   - Stack and heap
     *   - Memory-mapped files
     *   - Shared libraries
     */
    uint64_t getMemoryRSS() const;

    /**
     * Get approximate heap usage in bytes.
     *
     * Uses a rough estimate based on sbrk() or platform-specific APIs.
     * Not perfectly accurate, but useful for trend monitoring.
     */
    uint64_t getHeapUsage() const;

    /**
     * Get the total size of the data directory in bytes.
     *
     * Walks the directory tree and sums file sizes.
     * Can be expensive for large directories; cache if needed.
     */
    uint64_t getDataDirectorySize() const;

    /**
     * Get available disk space on the partition containing data_directory_.
     *
     * Uses std::filesystem::space() for portable space checking.
     */
    uint64_t getAvailableDiskSpace() const;

    /**
     * Compute the overall health status from individual resource checks.
     *
     * ALGORITHM:
     *   - Check each resource against its threshold
     *   - Overall status = worst individual status
     *   - Any CRITICAL => overall CRITICAL
     *   - Any DEGRADED (and no CRITICAL) => overall DEGRADED
     *   - All HEALTHY => overall HEALTHY
     *
     * @param snapshot The health snapshot with all metrics filled in
     * @return Computed overall HealthStatus
     */
    HealthStatus assessOverallHealth(const HealthSnapshot& snapshot) const;

    // ========================================================================
    // THRESHOLDS
    // ========================================================================

    /**
     * Resource usage thresholds for health assessment.
     *
     * These are expressed as fractions (0.0 to 1.0) of the maximum
     * capacity. Crossing the DEGRADED threshold triggers a warning;
     * crossing the CRITICAL threshold triggers an alert.
     *
     * EXAMPLE:
     *   If max_connections = 100 and connection_degraded_threshold = 0.80:
     *   - 79 connections => HEALTHY
     *   - 80 connections => DEGRADED
     *   - 95 connections => CRITICAL
     */
    static constexpr double DEGRADED_THRESHOLD = 0.80;   // 80% usage
    static constexpr double CRITICAL_THRESHOLD = 0.95;    // 95% usage

    // ========================================================================
    // INTERNAL STATE
    // ========================================================================

    /** Path to the database data directory for disk monitoring. */
    std::string data_directory_;

    /** Maximum allowed connections. */
    uint32_t max_connections_;

    /** Current active connection count (atomic for thread safety). */
    std::atomic<uint32_t> active_connections_{0};

    /** Server start time for uptime calculation. */
    std::chrono::steady_clock::time_point start_time_;
};

} // namespace minidb
