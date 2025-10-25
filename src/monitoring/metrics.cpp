/**
 * ============================================================================
 * FILE: metrics.cpp
 * ============================================================================
 * PURPOSE:
 *   Implements the MetricsCollector and LatencyHistogram classes for
 *   monitoring database performance. All counters use lock-free atomics
 *   so recording a metric on every operation adds minimal overhead.
 *
 * IMPLEMENTATION NOTES:
 *   - Atomic counters (std::atomic<uint64_t>) are used throughout for
 *     thread-safe, lock-free counter increments. On x86, fetch_add compiles
 *     to a single LOCK XADD instruction (~5-10ns).
 *   - The latency histogram uses fixed buckets with atomic counters per
 *     bucket, so concurrent record() calls never contend on a mutex.
 *   - Snapshot creation reads each atomic independently. This gives a
 *     "good enough" consistent view for monitoring purposes (individual
 *     reads are atomic, but the snapshot as a whole is not a single
 *     atomic snapshot -- acceptable for observability).
 *   - JSON output is hand-built (no dependency on a JSON library) for
 *     simplicity. The format is valid JSON consumable by any monitoring tool.
 *
 * ============================================================================
 */

#include "monitoring/metrics.h"
#include <sstream>
#include <iomanip>

namespace minidb {

// ============================================================================
// LATENCY HISTOGRAM IMPLEMENTATION
// ============================================================================

LatencyHistogram::LatencyHistogram() {
    /**
     * Initialize all bucket counters to zero.
     *
     * WHY EXPLICIT INITIALIZATION:
     *   std::atomic default-initializes to an unspecified value in C++17.
     *   We must explicitly store(0) to guarantee clean counters.
     *   (C++20 changes this, but we target C++17.)
     */
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        buckets_[i].store(0, std::memory_order_relaxed);
    }
}

void LatencyHistogram::record(uint64_t latency_us) {
    /**
     * Find the correct bucket for this latency value and increment it.
     *
     * ALGORITHM:
     *   Walk the bucket boundaries in order. The first bucket whose upper
     *   bound is >= the latency value is the correct bucket.
     *
     * EXAMPLE:
     *   latency_us = 750
     *   Buckets: [100, 500, 1000, ...]
     *   750 < 1000 => bucket index 2 (the [500, 1000) bucket)
     *
     * THREAD SAFETY:
     *   fetch_add with relaxed ordering is sufficient here because we don't
     *   need ordering guarantees between different counters. We just need
     *   the increment itself to be atomic (no lost increments).
     */
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        if (latency_us < BUCKET_BOUNDS[i] || i == NUM_BUCKETS - 1) {
            buckets_[i].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

uint64_t LatencyHistogram::getBucketCount(size_t bucket_index) const {
    if (bucket_index >= NUM_BUCKETS) {
        return 0;
    }
    return buckets_[bucket_index].load(std::memory_order_relaxed);
}

uint64_t LatencyHistogram::getTotalCount() const {
    /**
     * Sum all bucket counts.
     *
     * NOTE: This is not an atomic snapshot of all buckets. Between reading
     * bucket 0 and bucket 7, new observations might arrive. For monitoring
     * purposes, this is acceptable -- we want approximate totals, not exact
     * point-in-time consistency across all buckets.
     */
    uint64_t total = 0;
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        total += buckets_[i].load(std::memory_order_relaxed);
    }
    return total;
}

uint64_t LatencyHistogram::getPercentile(double percentile) const {
    /**
     * Estimate the latency at a given percentile.
     *
     * ALGORITHM:
     *   1. Compute total observations and the target count for the percentile.
     *   2. Walk buckets from lowest to highest, accumulating counts.
     *   3. When cumulative count >= target, return that bucket's upper bound.
     *
     * APPROXIMATION:
     *   Since we only know bucket boundaries (not exact values), the result
     *   is the upper bound of the bucket containing the percentile. This is
     *   an overestimate but is standard for fixed-bucket histograms.
     *
     * EXAMPLE:
     *   100 observations, percentile=95 => target=95
     *   Bucket [0,100): 50 obs, cumulative=50  (50 < 95, continue)
     *   Bucket [100,500): 40 obs, cumulative=90 (90 < 95, continue)
     *   Bucket [500,1000): 8 obs, cumulative=98 (98 >= 95, return 1000)
     *   => p95 ~= 1000 microseconds
     *
     * EDGE CASES:
     *   - Empty histogram: returns 0 (no data to estimate from)
     *   - percentile=0: returns first non-empty bucket's bound
     *   - percentile=100: returns last non-empty bucket's bound
     */
    uint64_t total = getTotalCount();
    if (total == 0) {
        return 0;
    }

    // How many observations must be below the target percentile?
    uint64_t target = static_cast<uint64_t>(
        static_cast<double>(total) * percentile / 100.0);

    // Walk buckets, accumulating counts until we reach the target.
    uint64_t cumulative = 0;
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        cumulative += buckets_[i].load(std::memory_order_relaxed);
        if (cumulative >= target) {
            return BUCKET_BOUNDS[i];
        }
    }

    // Should not reach here, but return the last bucket bound as fallback.
    return BUCKET_BOUNDS[NUM_BUCKETS - 1];
}

void LatencyHistogram::reset() {
    /**
     * Reset all buckets to zero.
     *
     * NOTE: This is not atomic across all buckets. Between resetting bucket 0
     * and bucket 7, new observations might increment a bucket we already
     * reset. For periodic snapshot-and-reset patterns, this is acceptable
     * because the next snapshot will capture any stragglers.
     */
    for (size_t i = 0; i < NUM_BUCKETS; ++i) {
        buckets_[i].store(0, std::memory_order_relaxed);
    }
}

// ============================================================================
// METRIC SNAPSHOT JSON SERIALIZATION
// ============================================================================

std::string MetricSnapshot::toJson() const {
    /**
     * Produce a JSON string representation of this snapshot.
     *
     * FORMAT:
     *   {
     *     "throughput": { "reads": N, "writes": N, "deletes": N, "scans": N },
     *     "cache": { "hits": N, "misses": N, "hit_rate_percent": F },
     *     "transactions": { "active": N, "committed": N, "aborted": N },
     *     "latency_us": {
     *       "read": { "p50": N, "p95": N, "p99": N },
     *       "write": { "p50": N, "p95": N, "p99": N }
     *     }
     *   }
     *
     * WHY HAND-BUILT JSON:
     *   - Avoids external library dependency (nlohmann/json, rapidjson)
     *   - This is a simple, flat structure -- no need for a full JSON library
     *   - Educational: shows how JSON is just formatted text
     *
     * PRODUCTION NOTE:
     *   Real monitoring systems would use a structured serializer and possibly
     *   Prometheus exposition format (not JSON) for scraping efficiency.
     */
    std::ostringstream oss;
    oss << "{\n";

    // Throughput counters
    oss << "  \"throughput\": {\n"
        << "    \"total_reads\": " << total_reads << ",\n"
        << "    \"total_writes\": " << total_writes << ",\n"
        << "    \"total_deletes\": " << total_deletes << ",\n"
        << "    \"total_scans\": " << total_scans << "\n"
        << "  },\n";

    // Cache metrics
    oss << "  \"cache\": {\n"
        << "    \"hits\": " << cache_hits << ",\n"
        << "    \"misses\": " << cache_misses << ",\n"
        << "    \"hit_rate_percent\": " << std::fixed << std::setprecision(2)
        << getCacheHitRate() << "\n"
        << "  },\n";

    // Transaction metrics
    oss << "  \"transactions\": {\n"
        << "    \"active\": " << active_transactions << ",\n"
        << "    \"committed\": " << committed_transactions << ",\n"
        << "    \"aborted\": " << aborted_transactions << "\n"
        << "  },\n";

    // Latency percentiles (in microseconds)
    oss << "  \"latency_us\": {\n"
        << "    \"read\": {\n"
        << "      \"p50\": " << read_latency_p50 << ",\n"
        << "      \"p95\": " << read_latency_p95 << ",\n"
        << "      \"p99\": " << read_latency_p99 << "\n"
        << "    },\n"
        << "    \"write\": {\n"
        << "      \"p50\": " << write_latency_p50 << ",\n"
        << "      \"p95\": " << write_latency_p95 << ",\n"
        << "      \"p99\": " << write_latency_p99 << "\n"
        << "    }\n"
        << "  }\n";

    oss << "}";
    return oss.str();
}

// ============================================================================
// METRICS COLLECTOR IMPLEMENTATION
// ============================================================================

MetricsCollector& MetricsCollector::getInstance() {
    /**
     * Meyers Singleton: The static local variable is guaranteed by C++11
     * to be initialized exactly once, even when called concurrently from
     * multiple threads. The compiler inserts a hidden flag + mutex to
     * ensure thread-safe initialization.
     *
     * WHY SINGLETON:
     *   Metrics need to be recorded from every layer of the database
     *   (storage, query engine, buffer pool, network). A single global
     *   instance avoids passing a MetricsCollector* through every function.
     *
     * TRADE-OFF:
     *   Singletons make testing harder (global state). That's why we also
     *   allow direct construction for per-test MetricsCollector instances.
     */
    static MetricsCollector instance;
    return instance;
}

MetricsCollector::MetricsCollector() {
    /**
     * All atomic counters are value-initialized to 0 in the class definition
     * (via {0} initializers). The histograms initialize themselves in their
     * own constructors. No additional setup needed here.
     */
}

// ============================================================================
// OPERATION RECORDING
// ============================================================================

void MetricsCollector::recordRead(uint64_t latency_us) {
    /**
     * Record a completed read operation.
     *
     * Two things happen:
     *   1. Increment the total reads counter (for throughput tracking)
     *   2. Record the latency in the read histogram (for percentile tracking)
     *
     * PERFORMANCE:
     *   fetch_add is a single atomic instruction on x86 (~5ns).
     *   The histogram record is also lock-free (~10ns for bucket search).
     *   Total overhead: ~15ns per read -- negligible compared to the
     *   actual read operation (typically 100-10000 microseconds).
     */
    total_reads_.fetch_add(1, std::memory_order_relaxed);
    read_latency_histogram_.record(latency_us);
}

void MetricsCollector::recordWrite(uint64_t latency_us) {
    /**
     * Record a completed write operation with its latency.
     * Same pattern as recordRead: counter + histogram.
     */
    total_writes_.fetch_add(1, std::memory_order_relaxed);
    write_latency_histogram_.record(latency_us);
}

void MetricsCollector::recordDelete() {
    /**
     * Record a delete operation.
     *
     * NOTE: We don't track delete latency separately because deletes in
     * a B+ Tree have similar performance characteristics to writes.
     * The total_deletes counter is sufficient for monitoring delete activity.
     */
    total_deletes_.fetch_add(1, std::memory_order_relaxed);
}

void MetricsCollector::recordScan() {
    /**
     * Record a range scan operation.
     *
     * NOTE: Scan latency varies enormously depending on the range size
     * (1 key vs 1 million keys), so a histogram would be less useful.
     * We track scan count for throughput monitoring.
     */
    total_scans_.fetch_add(1, std::memory_order_relaxed);
}

// ============================================================================
// CACHE METRICS
// ============================================================================

void MetricsCollector::recordCacheHit() {
    /**
     * Increment cache hit counter.
     *
     * Called by the BufferPoolManager when a requested page is already
     * in the buffer pool (no disk I/O needed). Cache hit rate is one of
     * the most important database metrics -- a drop in hit rate often
     * signals that the working set has outgrown available memory.
     */
    cache_hits_.fetch_add(1, std::memory_order_relaxed);
}

void MetricsCollector::recordCacheMiss() {
    /**
     * Increment cache miss counter.
     *
     * Called when a page must be read from disk. Each cache miss costs
     * roughly 10ms (HDD) or 0.1ms (SSD) -- orders of magnitude slower
     * than a cache hit (~100ns). Tracking misses helps diagnose when
     * the buffer pool is too small for the workload.
     */
    cache_misses_.fetch_add(1, std::memory_order_relaxed);
}

// ============================================================================
// TRANSACTION METRICS
// ============================================================================

void MetricsCollector::recordTransactionBegin() {
    /**
     * Increment active transaction count.
     *
     * Called when a transaction starts (BEGIN). The active count helps
     * detect issues like transaction leaks (connections that start a
     * transaction but never commit or rollback).
     */
    active_transactions_.fetch_add(1, std::memory_order_relaxed);
}

void MetricsCollector::recordTransactionCommit() {
    /**
     * Record a successful transaction commit.
     *
     * OPERATIONS:
     *   1. Decrement active transactions (one fewer in-flight)
     *   2. Increment committed count (total successful commits)
     *
     * The committed count compared to aborted count gives a measure of
     * transaction success rate. A high abort rate may indicate contention.
     */
    active_transactions_.fetch_sub(1, std::memory_order_relaxed);
    committed_transactions_.fetch_add(1, std::memory_order_relaxed);
}

void MetricsCollector::recordTransactionAbort() {
    /**
     * Record a transaction abort (rollback).
     *
     * OPERATIONS:
     *   1. Decrement active transactions
     *   2. Increment aborted count
     *
     * A spike in aborts often indicates deadlocks, lock contention, or
     * application-level retry storms.
     */
    active_transactions_.fetch_sub(1, std::memory_order_relaxed);
    aborted_transactions_.fetch_add(1, std::memory_order_relaxed);
}

// ============================================================================
// SNAPSHOT & QUERY
// ============================================================================

MetricSnapshot MetricsCollector::takeSnapshot() const {
    /**
     * Capture a point-in-time snapshot of all metrics.
     *
     * DESIGN:
     *   Each atomic load is individually consistent, but the snapshot as a
     *   whole is not a single atomic operation. Between reading total_reads
     *   and total_writes, new operations might complete. This is acceptable
     *   for monitoring because:
     *     - Metrics are approximate by nature (sampling, timing uncertainty)
     *     - Exact point-in-time consistency requires stopping all threads
     *     - The cost of global synchronization far exceeds the benefit
     *
     * PRODUCTION NOTE:
     *   Prometheus and other monitoring systems explicitly design for
     *   approximate, eventually-consistent metrics. Exact consistency is
     *   neither needed nor desirable for observability.
     */
    MetricSnapshot snapshot;

    // Capture the current time for this snapshot.
    snapshot.timestamp = std::chrono::steady_clock::now();

    // Read throughput counters.
    snapshot.total_reads = total_reads_.load(std::memory_order_relaxed);
    snapshot.total_writes = total_writes_.load(std::memory_order_relaxed);
    snapshot.total_deletes = total_deletes_.load(std::memory_order_relaxed);
    snapshot.total_scans = total_scans_.load(std::memory_order_relaxed);

    // Read cache counters.
    snapshot.cache_hits = cache_hits_.load(std::memory_order_relaxed);
    snapshot.cache_misses = cache_misses_.load(std::memory_order_relaxed);

    // Read transaction counters.
    snapshot.active_transactions = active_transactions_.load(std::memory_order_relaxed);
    snapshot.committed_transactions = committed_transactions_.load(std::memory_order_relaxed);
    snapshot.aborted_transactions = aborted_transactions_.load(std::memory_order_relaxed);

    // Compute latency percentiles from histograms.
    // These are approximations based on fixed-bucket boundaries.
    snapshot.read_latency_p50 = read_latency_histogram_.getPercentile(50.0);
    snapshot.read_latency_p95 = read_latency_histogram_.getPercentile(95.0);
    snapshot.read_latency_p99 = read_latency_histogram_.getPercentile(99.0);
    snapshot.write_latency_p50 = write_latency_histogram_.getPercentile(50.0);
    snapshot.write_latency_p95 = write_latency_histogram_.getPercentile(95.0);
    snapshot.write_latency_p99 = write_latency_histogram_.getPercentile(99.0);

    return snapshot;
}

void MetricsCollector::reset() {
    /**
     * Reset all counters and histograms to zero.
     *
     * USE CASES:
     *   - Testing: Start each test with clean counters
     *   - Delta-based monitoring: Take snapshot, reset, next snapshot gives
     *     the delta (ops since last snapshot)
     *
     * NOTE: Not atomic across all counters. If you need delta-based rates,
     * prefer computing deltas between two snapshots rather than using reset().
     * Two-snapshot delta is race-free; snapshot-reset-snapshot may lose a few
     * increments that happen between snapshot and reset.
     */
    total_reads_.store(0, std::memory_order_relaxed);
    total_writes_.store(0, std::memory_order_relaxed);
    total_deletes_.store(0, std::memory_order_relaxed);
    total_scans_.store(0, std::memory_order_relaxed);

    cache_hits_.store(0, std::memory_order_relaxed);
    cache_misses_.store(0, std::memory_order_relaxed);

    active_transactions_.store(0, std::memory_order_relaxed);
    committed_transactions_.store(0, std::memory_order_relaxed);
    aborted_transactions_.store(0, std::memory_order_relaxed);

    read_latency_histogram_.reset();
    write_latency_histogram_.reset();
}

} // namespace minidb
