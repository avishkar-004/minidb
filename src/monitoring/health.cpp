/**
 * ============================================================================
 * FILE: health.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the HealthMonitor class, which tracks system resource usage
 *   (memory, disk, connections) and provides an overall health assessment.
 *
 * IMPLEMENTATION NOTES:
 *   - Memory monitoring uses platform-specific APIs:
 *       macOS: mach_task_basic_info via task_info()
 *       Linux: reads /proc/self/status
 *   - Disk monitoring uses C++17 std::filesystem::space()
 *   - Connection tracking uses std::atomic for thread safety
 *   - Health assessment aggregates all signals into worst-case status
 *
 * PLATFORM SUPPORT:
 *   This file includes conditional compilation for macOS and Linux.
 *   On unsupported platforms, memory functions return 0 (graceful degradation).
 *
 * ============================================================================
 */

#include "monitoring/health.h"
#include "common/logger.h"
#include <sstream>
#include <iomanip>
#include <filesystem>

// Platform-specific includes for memory monitoring
#ifdef __APPLE__
    #include <mach/mach.h>
    #include <mach/task_info.h>
    #include <malloc/malloc.h>
#elif __linux__
    #include <fstream>
    #include <unistd.h>
    #include <malloc.h>
#endif

namespace minidb {

// ============================================================================
// HEALTH SNAPSHOT JSON SERIALIZATION
// ============================================================================

std::string HealthSnapshot::toJson() const {
    /**
     * Produce a JSON representation of the health snapshot.
     *
     * FORMAT:
     *   {
     *     "status": "HEALTHY",
     *     "uptime_seconds": 3600.5,
     *     "memory": { "rss_bytes": N, "heap_bytes": N },
     *     "disk": { "data_size_bytes": N, "available_bytes": N },
     *     "connections": { "active": N, "max": N, "utilization_percent": F }
     *   }
     *
     * The status field is the most important -- load balancers and
     * Kubernetes probes typically just check if status == "HEALTHY".
     * The detailed metrics help operators diagnose WHY it's degraded.
     */
    std::ostringstream oss;
    oss << "{\n";

    // Overall status
    oss << "  \"status\": \"" << healthStatusToString(status) << "\",\n";

    // Uptime
    oss << "  \"uptime_seconds\": " << std::fixed << std::setprecision(1)
        << uptime_seconds << ",\n";

    // Memory usage
    oss << "  \"memory\": {\n"
        << "    \"rss_bytes\": " << memory_rss_bytes << ",\n"
        << "    \"heap_bytes\": " << memory_heap_bytes << "\n"
        << "  },\n";

    // Disk usage
    oss << "  \"disk\": {\n"
        << "    \"data_size_bytes\": " << disk_data_size_bytes << ",\n"
        << "    \"available_bytes\": " << disk_available_bytes << "\n"
        << "  },\n";

    // Connection info
    double conn_util = 0.0;
    if (max_connections > 0) {
        conn_util = (static_cast<double>(active_connections) /
                     static_cast<double>(max_connections)) * 100.0;
    }
    oss << "  \"connections\": {\n"
        << "    \"active\": " << active_connections << ",\n"
        << "    \"max\": " << max_connections << ",\n"
        << "    \"utilization_percent\": " << std::fixed << std::setprecision(1)
        << conn_util << "\n"
        << "  }\n";

    oss << "}";
    return oss.str();
}

// ============================================================================
// HEALTH MONITOR CONSTRUCTOR
// ============================================================================

HealthMonitor::HealthMonitor(const std::string& data_directory,
                             uint32_t max_connections)
    : data_directory_(data_directory),
      max_connections_(max_connections),
      start_time_(std::chrono::steady_clock::now()) {

    LOG_INFO("HealthMonitor initialized (data_dir=" + data_directory +
             ", max_conn=" + std::to_string(max_connections) + ")");
}

// ============================================================================
// HEALTH ASSESSMENT
// ============================================================================

HealthSnapshot HealthMonitor::checkHealth() const {
    /**
     * Perform a full health check.
     *
     * ALGORITHM:
     *   1. Gather resource metrics (memory, disk, connections, uptime)
     *   2. Run the assessment function to compute overall status
     *   3. Package everything into an immutable snapshot
     *
     * COST:
     *   getMemoryRSS() is cheap (~1 syscall)
     *   getDataDirectorySize() can be expensive for large data dirs
     *   getAvailableDiskSpace() is cheap (~1 syscall via statvfs)
     *
     * In production, getDataDirectorySize() would be cached and updated
     * periodically rather than computed on every health check.
     */
    HealthSnapshot snapshot;

    // Memory metrics
    snapshot.memory_rss_bytes = getMemoryRSS();
    snapshot.memory_heap_bytes = getHeapUsage();

    // Disk metrics
    snapshot.disk_data_size_bytes = getDataDirectorySize();
    snapshot.disk_available_bytes = getAvailableDiskSpace();

    // Connection metrics
    snapshot.active_connections = active_connections_.load(std::memory_order_relaxed);
    snapshot.max_connections = max_connections_;

    // Uptime
    snapshot.start_time = start_time_;
    auto now = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - start_time_);
    snapshot.uptime_seconds = duration.count() / 1000.0;

    // Compute overall health status
    snapshot.status = assessOverallHealth(snapshot);

    return snapshot;
}

// ============================================================================
// CONNECTION TRACKING
// ============================================================================

void HealthMonitor::incrementConnections() {
    active_connections_.fetch_add(1, std::memory_order_relaxed);
}

void HealthMonitor::decrementConnections() {
    /**
     * Decrement the active connection count.
     *
     * SAFETY: We guard against underflow. If the count is already 0
     * (which shouldn't happen in correct code, but defensive programming),
     * we don't decrement further.
     */
    uint32_t current = active_connections_.load(std::memory_order_relaxed);
    while (current > 0) {
        if (active_connections_.compare_exchange_weak(
                current, current - 1, std::memory_order_relaxed)) {
            return;
        }
        // current was updated by compare_exchange_weak on failure
    }
}

uint32_t HealthMonitor::getActiveConnections() const {
    return active_connections_.load(std::memory_order_relaxed);
}

// ============================================================================
// CONFIGURATION
// ============================================================================

void HealthMonitor::setDataDirectory(const std::string& path) {
    data_directory_ = path;
}

void HealthMonitor::setMaxConnections(uint32_t max_conn) {
    max_connections_ = max_conn;
}

// ============================================================================
// PLATFORM-SPECIFIC MEMORY MONITORING
// ============================================================================

uint64_t HealthMonitor::getMemoryRSS() const {
    /**
     * Get the Resident Set Size (RSS) of this process.
     *
     * RSS = the amount of physical RAM currently used by the process.
     * This is the most meaningful memory metric because:
     *   - Virtual memory (VIRT/VSZ) includes mapped but untouched pages
     *   - RSS tells you actual physical memory pressure
     *   - The OS may kill processes based on RSS (OOM killer)
     *
     * PLATFORM IMPLEMENTATIONS:
     *   macOS:  task_info() with MACH_TASK_BASIC_INFO
     *   Linux:  /proc/self/status → VmRSS field
     *   Other:  Returns 0 (no monitoring, but no crash)
     */
#ifdef __APPLE__
    // macOS: Use Mach kernel API for process info
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    kern_return_t result = task_info(mach_task_self(),
                                     MACH_TASK_BASIC_INFO,
                                     reinterpret_cast<task_info_t>(&info),
                                     &count);
    if (result == KERN_SUCCESS) {
        return info.resident_size;
    }
    return 0;
#elif __linux__
    // Linux: Parse /proc/self/status for VmRSS
    std::ifstream status_file("/proc/self/status");
    std::string line;
    while (std::getline(status_file, line)) {
        if (line.substr(0, 6) == "VmRSS:") {
            // Format: "VmRSS:    12345 kB"
            uint64_t rss_kb = 0;
            std::istringstream iss(line.substr(6));
            iss >> rss_kb;
            return rss_kb * 1024;  // Convert kB to bytes
        }
    }
    return 0;
#else
    return 0;  // Unsupported platform
#endif
}

uint64_t HealthMonitor::getHeapUsage() const {
    /**
     * Get approximate heap usage.
     *
     * CAVEATS:
     *   - This is an approximation; exact heap tracking requires an allocator
     *     with instrumentation (jemalloc, tcmalloc).
     *   - On macOS, malloc_get_all_zones gives per-zone stats.
     *   - On Linux, mallinfo2() gives aggregate stats (but can be slow
     *     with glibc's per-thread arenas).
     *   - Useful for trend monitoring, not exact accounting.
     */
#ifdef __APPLE__
    // macOS: Use malloc_default_zone to get heap stats
    malloc_statistics_t stats;
    malloc_zone_statistics(malloc_default_zone(), &stats);
    return stats.size_in_use;
#elif __linux__
    // Linux: Use mallinfo2 for heap stats (glibc)
    struct mallinfo2 mi = mallinfo2();
    return mi.uordblks;  // Total allocated space (bytes)
#else
    return 0;
#endif
}

// ============================================================================
// DISK MONITORING
// ============================================================================

uint64_t HealthMonitor::getDataDirectorySize() const {
    /**
     * Calculate the total size of all files in the data directory.
     *
     * ALGORITHM:
     *   Recursively walk the directory tree, summing regular file sizes.
     *   Skips symlinks and special files.
     *
     * PERFORMANCE:
     *   O(number of files) -- can be slow for millions of small files.
     *   In production, this would be cached and updated periodically
     *   (e.g., every 60 seconds) rather than computed on each health check.
     *
     * ERROR HANDLING:
     *   If the directory doesn't exist or can't be read, returns 0.
     *   This is graceful degradation -- health check still works for
     *   other metrics even if disk monitoring is unavailable.
     */
    if (data_directory_.empty()) {
        return 0;
    }

    uint64_t total_size = 0;
    try {
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(
                 data_directory_,
                 std::filesystem::directory_options::skip_permission_denied)) {
            if (entry.is_regular_file()) {
                total_size += entry.file_size();
            }
        }
    } catch (const std::filesystem::filesystem_error& e) {
        // Directory might not exist yet or lack permissions
        // This is fine -- return 0 and let health assessment handle it
        LOG_WARN("Could not read data directory: " + std::string(e.what()));
    }

    return total_size;
}

uint64_t HealthMonitor::getAvailableDiskSpace() const {
    /**
     * Get the available (free) space on the filesystem containing the
     * data directory.
     *
     * Uses C++17 std::filesystem::space(), which wraps the platform's
     * statvfs (POSIX) or GetDiskFreeSpaceEx (Windows) system call.
     *
     * The "available" field is the space available to non-privileged users,
     * which may be less than "free" due to reserved blocks (ext4 reserves
     * 5% by default for root).
     */
    if (data_directory_.empty()) {
        return 0;
    }

    try {
        auto space_info = std::filesystem::space(data_directory_);
        return space_info.available;
    } catch (const std::filesystem::filesystem_error& e) {
        LOG_WARN("Could not check disk space: " + std::string(e.what()));
        return 0;
    }
}

// ============================================================================
// HEALTH ASSESSMENT LOGIC
// ============================================================================

HealthStatus HealthMonitor::assessOverallHealth(
        const HealthSnapshot& snapshot) const {
    /**
     * Aggregate all resource checks into a single health status.
     *
     * STRATEGY: "Worst wins"
     *   The overall status is the worst (most severe) of all individual
     *   checks. This is conservative but safe -- one critical resource
     *   makes the entire system critical.
     *
     * CHECKS PERFORMED:
     *   1. Connection utilization: active / max
     *   2. Disk space availability: compare available vs data size
     *
     * CHECKS NOT PERFORMED (but could be added):
     *   - Memory pressure (hard to define universal thresholds)
     *   - Transaction backlog
     *   - Replication lag
     *   - Query latency percentiles
     *
     * WHY WE DON'T CHECK ABSOLUTE MEMORY:
     *   Memory thresholds are system-specific and hard to generalize.
     *   A process using 4GB on a 128GB machine is fine; the same usage
     *   on a 4GB machine is critical. We'd need to know total system
     *   memory, which varies. Connection and disk utilization are easier
     *   to reason about because we know the limits (max_connections,
     *   partition size).
     */
    HealthStatus worst = HealthStatus::HEALTHY;

    // Check 1: Connection utilization
    if (max_connections_ > 0) {
        double conn_util = static_cast<double>(snapshot.active_connections) /
                           static_cast<double>(max_connections_);

        if (conn_util >= CRITICAL_THRESHOLD) {
            worst = HealthStatus::CRITICAL;
        } else if (conn_util >= DEGRADED_THRESHOLD) {
            if (worst != HealthStatus::CRITICAL) {
                worst = HealthStatus::DEGRADED;
            }
        }
    }

    // Check 2: Disk space
    // If we know the data directory size, check that available space
    // is not dangerously low relative to the data size.
    if (snapshot.disk_data_size_bytes > 0 && snapshot.disk_available_bytes > 0) {
        uint64_t total_relevant = snapshot.disk_data_size_bytes +
                                  snapshot.disk_available_bytes;
        double disk_used_ratio = static_cast<double>(snapshot.disk_data_size_bytes) /
                                 static_cast<double>(total_relevant);

        if (disk_used_ratio >= CRITICAL_THRESHOLD) {
            worst = HealthStatus::CRITICAL;
        } else if (disk_used_ratio >= DEGRADED_THRESHOLD) {
            if (worst != HealthStatus::CRITICAL) {
                worst = HealthStatus::DEGRADED;
            }
        }
    }

    // If available disk space is critically low in absolute terms (< 100MB),
    // escalate regardless of ratio.
    if (snapshot.disk_available_bytes > 0 &&
        snapshot.disk_available_bytes < 100 * 1024 * 1024) {
        worst = HealthStatus::CRITICAL;
    }

    return worst;
}

} // namespace minidb
