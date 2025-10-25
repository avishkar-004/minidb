/**
 * ============================================================================
 * FILE: metrics.h
 * ============================================================================
 * PURPOSE:
 *   Provides a thread-safe metrics collection system for monitoring database
 *   performance. Tracks operations per second, read/write latency, cache hit
 *   rates, active transactions, and other operational metrics.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases instrument internal operations for observability
 *   - Thread-safe counters using std::atomic (lock-free performance)
 *   - Histogram data structures for latency tracking
 *   - Periodic metric snapshots for time-series monitoring
 *
 * KEY CONCEPTS:
 *
 * 1. WHY METRICS MATTER:
 *    Without metrics, a database is a black box. Operators cannot tell if:
 *    - Query latency is increasing (performance regression)
 *    - Cache hit rate is dropping (working set no longer fits in memory)
 *    - Write throughput is bottlenecked (disk I/O saturation)
 *    - Transactions are piling up (lock contention)
 *
 * 2. THREAD-SAFE COUNTERS (std::atomic):
 *    Every database operation runs on a thread. Multiple threads increment
 *    the same counter (e.g., total_reads). Using std::atomic<uint64_t>
 *    guarantees correctness without a mutex, which is critical because
 *    metrics are recorded on every single operation.
 *
 *    PERFORMANCE:
 *      std::atomic::fetch_add is ~5-10ns on x86 (hardware lock-free)
 *      std::mutex lock/unlock is ~25-50ns (kernel involvement possible)
 *      For counters incremented millions of times per second, this matters.
 *
 * 3. HISTOGRAM FOR LATENCY:
 *    Averages hide outliers. A histogram shows the full distribution:
 *    - p50 (median): Half of requests are faster than this
 *    - p95: 95% of requests are faster (5% are worse)
 *    - p99: Only 1% of requests are slower
 *    - p99.9: The "tail latency" that affects user experience
 *
 *    Example histogram:
 *      [0-1ms]:   5000 ops  (fast queries)
 *      [1-5ms]:   3000 ops  (normal queries)
 *      [5-10ms]:   500 ops  (slow queries, maybe cache miss)
 *      [10-50ms]:   50 ops  (very slow, disk I/O)
 *      [>50ms]:      5 ops  (outliers, GC pauses, etc.)
 *
 * 4. METRIC SNAPSHOTS:
 *    Periodic snapshots create a time-series of metrics. This allows:
 *    - Plotting throughput over time
 *    - Detecting trends (e.g., latency slowly increasing)
 *    - Alerting on anomalies (e.g., sudden drop in cache hit rate)
 *
 * PRODUCTION DATABASE COMPARISON:
 *   - PostgreSQL: pg_stat_* views (counters for reads, writes, cache hits)
 *   - MySQL: SHOW STATUS / performance_schema (detailed instrumentation)
 *   - MongoDB: db.serverStatus() (comprehensive metrics document)
 *   - Redis: INFO command (memory, clients, keyspace, stats)
 *
 * ============================================================================
 */

#pragma once

#include <atomic>
#include <chrono>
#include <vector>
#include <string>
#include <mutex>
#include <array>

namespace minidb {

// ============================================================================
// LATENCY HISTOGRAM
// ============================================================================

/**
 * A simple fixed-bucket histogram for tracking latency distributions.
 *
 * DESIGN:
 *   - Pre-defined bucket boundaries (microseconds)
 *   - Each bucket counts how many observations fell into that range
 *   - Thread-safe via atomic counters on each bucket
 *
 * BUCKET BOUNDARIES (in microseconds):
 *   [0, 100), [100, 500), [500, 1000), [1000, 5000),
 *   [5000, 10000), [10000, 50000), [50000, 100000), [100000+)
 *
 *   In human terms:
 *   <0.1ms, 0.1-0.5ms, 0.5-1ms, 1-5ms, 5-10ms, 10-50ms, 50-100ms, >100ms
 *
 * WHY FIXED BUCKETS:
 *   - Simple and fast (no dynamic allocation)
 *   - Atomic increment is O(1)
 *   - Good enough for understanding latency distribution
 *   - Alternative: t-digest or HDR histogram (more precise, more complex)
 */
class LatencyHistogram {
public:
    /** Number of buckets in the histogram. */
    static constexpr size_t NUM_BUCKETS = 8;

    /** Bucket upper bounds in microseconds. */
    static constexpr std::array<uint64_t, NUM_BUCKETS> BUCKET_BOUNDS = {
        100,      // < 0.1ms   (very fast, everything in cache)
        500,      // < 0.5ms   (fast, maybe one disk read)
        1000,     // < 1ms     (normal for cached queries)
        5000,     // < 5ms     (slow, multiple disk reads)
        10000,    // < 10ms    (very slow, disk seek)
        50000,    // < 50ms    (extremely slow, GC pause or contention)
        100000,   // < 100ms   (problematic, investigate)
        UINT64_MAX // >= 100ms (catastrophic outlier)
    };

    LatencyHistogram();

    /**
     * Record a latency observation.
     *
     * ALGORITHM:
     *   1. Find the bucket whose upper bound is >= latency_us
     *   2. Atomically increment that bucket's counter
     *
     * @param latency_us Latency in microseconds
     *
     * THREAD SAFETY: Lock-free (uses atomic increment).
     * TIME COMPLEXITY: O(NUM_BUCKETS) = O(1) since NUM_BUCKETS is constant.
     */
    void record(uint64_t latency_us);

    /**
     * Get the count for a specific bucket.
     *
     * @param bucket_index Index of the bucket (0 to NUM_BUCKETS-1)
     * @return Number of observations in that bucket
     */
    uint64_t getBucketCount(size_t bucket_index) const;

    /**
     * Get the total number of observations recorded.
     *
     * @return Sum of all bucket counts
     */
    uint64_t getTotalCount() const;

    /**
     * Estimate a percentile value from the histogram.
     *
     * ALGORITHM:
     *   1. Compute the target count = total * percentile / 100
     *   2. Walk buckets from lowest to highest
     *   3. When cumulative count >= target, return that bucket's upper bound
     *
     * NOTE: This is an approximation since we don't store exact values.
     *       The returned value is the upper bound of the bucket containing
     *       the requested percentile.
     *
     * @param percentile The percentile to estimate (0-100, e.g., 50, 95, 99)
     * @return Estimated latency in microseconds at the given percentile
     */
    uint64_t getPercentile(double percentile) const;

    /**
     * Reset all bucket counters to zero.
     * Useful when taking periodic snapshots.
     */
    void reset();

private:
    /** Atomic counters for each bucket. */
    std::array<std::atomic<uint64_t>, NUM_BUCKETS> buckets_;
};

// ============================================================================
// METRIC SNAPSHOT
// ============================================================================

/**
 * A point-in-time snapshot of all metrics.
 *
 * PURPOSE:
 *   Captures the current state of all counters and histograms at a specific
 *   moment. Used for:
 *   - Time-series plotting (take a snapshot every N seconds)
 *   - Computing rates (ops/sec = delta between two snapshots / time interval)
 *   - JSON serialization for the monitoring HTTP endpoint
 *
 * DESIGN:
 *   All fields are plain (non-atomic) types since a snapshot is immutable
 *   after creation.
 */
struct MetricSnapshot {
    // Timestamps
    std::chrono::steady_clock::time_point timestamp;

    // Throughput counters (cumulative since server start)
    uint64_t total_reads = 0;           // Total GET operations
    uint64_t total_writes = 0;          // Total INSERT operations
    uint64_t total_deletes = 0;         // Total DELETE operations
    uint64_t total_scans = 0;           // Total range scan operations

    // Cache metrics
    uint64_t cache_hits = 0;            // Buffer pool cache hits
    uint64_t cache_misses = 0;          // Buffer pool cache misses

    // Transaction metrics
    uint64_t active_transactions = 0;   // Currently open transactions
    uint64_t committed_transactions = 0;// Total committed
    uint64_t aborted_transactions = 0;  // Total aborted/rolled back

    // Latency percentiles (in microseconds)
    uint64_t read_latency_p50 = 0;      // Median read latency
    uint64_t read_latency_p95 = 0;      // 95th percentile
    uint64_t read_latency_p99 = 0;      // 99th percentile
    uint64_t write_latency_p50 = 0;     // Median write latency
    uint64_t write_latency_p95 = 0;
    uint64_t write_latency_p99 = 0;

    /**
     * Compute cache hit rate as a percentage.
     *
     * @return Cache hit rate (0.0 to 100.0), or 0.0 if no cache operations
     */
    double getCacheHitRate() const {
        uint64_t total = cache_hits + cache_misses;
        if (total == 0) return 0.0;
        return (static_cast<double>(cache_hits) / total) * 100.0;
    }

    /**
     * Serialize this snapshot to a JSON string.
     *
     * Produces human-readable JSON for the /metrics HTTP endpoint.
     */
    std::string toJson() const;
};

// ============================================================================
// METRICS COLLECTOR CLASS
// ============================================================================

/**
 * MetricsCollector is the central metrics aggregation point for MiniDB.
 *
 * USAGE PATTERN:
 *   Every database operation calls the appropriate record* method:
 *
 *   // In query executor:
 *   auto start = std::chrono::steady_clock::now();
 *   auto result = table->get(key);
 *   auto end = std::chrono::steady_clock::now();
 *   metrics.recordRead(duration_cast<microseconds>(end - start).count());
 *
 *   // In buffer pool:
 *   if (page_in_cache) metrics.recordCacheHit();
 *   else               metrics.recordCacheMiss();
 *
 * THREAD SAFETY:
 *   All public methods are thread-safe. Counters use atomic operations
 *   (lock-free). Histogram operations are atomic per-bucket.
 *   Snapshot creation acquires no locks (reads atomic values).
 *
 * SINGLETON:
 *   Accessible via MetricsCollector::getInstance() for global metrics.
 *   Individual components can also create local MetricsCollector instances.
 *
 * EXAMPLE:
 *   auto& metrics = MetricsCollector::getInstance();
 *   metrics.recordRead(150);  // 150 microsecond read
 *   metrics.recordWrite(500); // 500 microsecond write
 *   metrics.recordCacheHit();
 *
 *   auto snapshot = metrics.takeSnapshot();
 *   std::cout << "Cache hit rate: " << snapshot.getCacheHitRate() << "%\n";
 *   std::cout << "Read p99: " << snapshot.read_latency_p99 << " us\n";
 */
class MetricsCollector {
public:
    // ========================================================================
    // SINGLETON ACCESS
    // ========================================================================

    /**
     * Get the global MetricsCollector instance.
     *
     * Uses the "Meyers Singleton" pattern: the static local variable is
     * initialized exactly once, even if called from multiple threads
     * (guaranteed by C++11).
     */
    static MetricsCollector& getInstance();

    // Allow construction for testing or per-component metrics.
    MetricsCollector();
    ~MetricsCollector() = default;

    // ========================================================================
    // OPERATION RECORDING
    // ========================================================================

    /**
     * Record a read operation with its latency.
     *
     * @param latency_us Latency in microseconds
     */
    void recordRead(uint64_t latency_us);

    /**
     * Record a write operation with its latency.
     *
     * @param latency_us Latency in microseconds
     */
    void recordWrite(uint64_t latency_us);

    /**
     * Record a delete operation.
     */
    void recordDelete();

    /**
     * Record a range scan operation.
     */
    void recordScan();

    // ========================================================================
    // CACHE METRICS
    // ========================================================================

    /** Record a buffer pool cache hit. */
    void recordCacheHit();

    /** Record a buffer pool cache miss. */
    void recordCacheMiss();

    // ========================================================================
    // TRANSACTION METRICS
    // ========================================================================

    /** Increment active transaction count (called on BEGIN). */
    void recordTransactionBegin();

    /** Decrement active transactions, increment committed (called on COMMIT). */
    void recordTransactionCommit();

    /** Decrement active transactions, increment aborted (called on ROLLBACK). */
    void recordTransactionAbort();

    // ========================================================================
    // SNAPSHOT & QUERY
    // ========================================================================

    /**
     * Take a point-in-time snapshot of all metrics.
     *
     * The snapshot is a consistent read of all atomic counters and includes
     * computed percentiles from the latency histograms.
     *
     * @return MetricSnapshot with current metric values
     */
    MetricSnapshot takeSnapshot() const;

    /**
     * Reset all counters and histograms to zero.
     *
     * Useful after taking a snapshot for delta-based rate computation,
     * or during testing.
     */
    void reset();

    // ========================================================================
    // DIRECT COUNTER ACCESS (for testing/debugging)
    // ========================================================================

    uint64_t getTotalReads() const { return total_reads_.load(); }
    uint64_t getTotalWrites() const { return total_writes_.load(); }
    uint64_t getTotalDeletes() const { return total_deletes_.load(); }
    uint64_t getTotalScans() const { return total_scans_.load(); }
    uint64_t getCacheHits() const { return cache_hits_.load(); }
    uint64_t getCacheMisses() const { return cache_misses_.load(); }
    uint64_t getActiveTransactions() const { return active_transactions_.load(); }

private:
    // ========================================================================
    // ATOMIC COUNTERS
    // ========================================================================

    // Operation counters (monotonically increasing).
    // Using std::atomic for lock-free thread safety.
    std::atomic<uint64_t> total_reads_{0};
    std::atomic<uint64_t> total_writes_{0};
    std::atomic<uint64_t> total_deletes_{0};
    std::atomic<uint64_t> total_scans_{0};

    // Cache counters.
    std::atomic<uint64_t> cache_hits_{0};
    std::atomic<uint64_t> cache_misses_{0};

    // Transaction counters.
    std::atomic<uint64_t> active_transactions_{0};
    std::atomic<uint64_t> committed_transactions_{0};
    std::atomic<uint64_t> aborted_transactions_{0};

    // ========================================================================
    // LATENCY HISTOGRAMS
    // ========================================================================

    /** Histogram for read operation latencies. */
    LatencyHistogram read_latency_histogram_;

    /** Histogram for write operation latencies. */
    LatencyHistogram write_latency_histogram_;
};

} // namespace minidb
