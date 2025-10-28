/**
 * ============================================================================
 * FILE: metrics_test.cpp
 * ============================================================================
 * PURPOSE:
 *   Unit tests for the monitoring subsystem:
 *     - MetricsCollector: counter increments, latency recording
 *     - LatencyHistogram: bucket placement, percentile estimation
 *     - HealthMonitor: health status determination, connection tracking
 *     - MetricSnapshot: JSON output format validation
 *
 * WHAT YOU'LL LEARN:
 *   - Testing thread-safe counters (atomics don't lose increments)
 *   - Testing histogram data structures
 *   - Testing health assessment logic with edge cases
 *   - Validating structured output (JSON format)
 *
 * ============================================================================
 */

#include <gtest/gtest.h>
#include "monitoring/metrics.h"
#include "monitoring/health.h"
#include <thread>
#include <vector>
#include <string>

namespace minidb {

// ============================================================================
// LATENCY HISTOGRAM TESTS
// ============================================================================

class LatencyHistogramTest : public ::testing::Test {
protected:
    LatencyHistogram histogram_;
};

/**
 * Test: Recording a latency places it in the correct bucket.
 *
 * Bucket boundaries: [100, 500, 1000, 5000, 10000, 50000, 100000, UINT64_MAX]
 */
TEST_F(LatencyHistogramTest, RecordPlacesBucketCorrectly) {
    // 50 us -> bucket 0 (< 100)
    histogram_.record(50);
    EXPECT_EQ(histogram_.getBucketCount(0), 1u);
    EXPECT_EQ(histogram_.getBucketCount(1), 0u);

    // 250 us -> bucket 1 (100-500)
    histogram_.record(250);
    EXPECT_EQ(histogram_.getBucketCount(1), 1u);

    // 750 us -> bucket 2 (500-1000)
    histogram_.record(750);
    EXPECT_EQ(histogram_.getBucketCount(2), 1u);

    // 3000 us -> bucket 3 (1000-5000)
    histogram_.record(3000);
    EXPECT_EQ(histogram_.getBucketCount(3), 1u);
}

/**
 * Test: Total count equals sum of all recorded observations.
 */
TEST_F(LatencyHistogramTest, TotalCount) {
    EXPECT_EQ(histogram_.getTotalCount(), 0u);

    histogram_.record(10);
    histogram_.record(200);
    histogram_.record(5000);

    EXPECT_EQ(histogram_.getTotalCount(), 3u);
}

/**
 * Test: Percentile estimation returns reasonable bucket bounds.
 */
TEST_F(LatencyHistogramTest, PercentileEstimation) {
    // Record 100 observations in the first bucket (< 100us)
    for (int i = 0; i < 100; ++i) {
        histogram_.record(50);
    }

    // p50 should be bucket 0's bound (100)
    EXPECT_EQ(histogram_.getPercentile(50.0), 100u);

    // p99 should also be bucket 0's bound since all data is there
    EXPECT_EQ(histogram_.getPercentile(99.0), 100u);
}

/**
 * Test: Percentile with data spread across buckets.
 */
TEST_F(LatencyHistogramTest, PercentileSpreadData) {
    // 90 observations in bucket 0 (< 100us)
    for (int i = 0; i < 90; ++i) {
        histogram_.record(50);
    }
    // 5 observations in bucket 1 (100-500us)
    for (int i = 0; i < 5; ++i) {
        histogram_.record(300);
    }
    // 5 observations in bucket 2 (500-1000us)
    for (int i = 0; i < 5; ++i) {
        histogram_.record(800);
    }

    // p50 = 50th out of 100 -> bucket 0 (cumulative=90 >= 50)
    EXPECT_EQ(histogram_.getPercentile(50.0), 100u);

    // p95 = 95th out of 100 -> bucket 1 (cumulative=95 >= 95)
    EXPECT_EQ(histogram_.getPercentile(95.0), 500u);

    // p99 = 99th out of 100 -> bucket 2 (cumulative=100 >= 99)
    EXPECT_EQ(histogram_.getPercentile(99.0), 1000u);
}

/**
 * Test: Percentile on empty histogram returns 0.
 */
TEST_F(LatencyHistogramTest, PercentileEmptyHistogram) {
    EXPECT_EQ(histogram_.getPercentile(50.0), 0u);
    EXPECT_EQ(histogram_.getPercentile(99.0), 0u);
}

/**
 * Test: Reset clears all buckets.
 */
TEST_F(LatencyHistogramTest, Reset) {
    histogram_.record(50);
    histogram_.record(300);
    histogram_.record(5000);
    EXPECT_EQ(histogram_.getTotalCount(), 3u);

    histogram_.reset();
    EXPECT_EQ(histogram_.getTotalCount(), 0u);
    for (size_t i = 0; i < LatencyHistogram::NUM_BUCKETS; ++i) {
        EXPECT_EQ(histogram_.getBucketCount(i), 0u);
    }
}

/**
 * Test: Invalid bucket index returns 0.
 */
TEST_F(LatencyHistogramTest, InvalidBucketIndex) {
    EXPECT_EQ(histogram_.getBucketCount(999), 0u);
}

// ============================================================================
// METRICS COLLECTOR TESTS
// ============================================================================

class MetricsCollectorTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Use a fresh MetricsCollector for each test (not the singleton)
        // to ensure test isolation.
        collector_ = std::make_unique<MetricsCollector>();
    }

    std::unique_ptr<MetricsCollector> collector_;
};

/**
 * Test: Counter increments register correctly.
 */
TEST_F(MetricsCollectorTest, CounterIncrements) {
    EXPECT_EQ(collector_->getTotalReads(), 0u);
    EXPECT_EQ(collector_->getTotalWrites(), 0u);
    EXPECT_EQ(collector_->getTotalDeletes(), 0u);
    EXPECT_EQ(collector_->getTotalScans(), 0u);

    collector_->recordRead(100);
    collector_->recordRead(200);
    collector_->recordWrite(300);
    collector_->recordDelete();
    collector_->recordScan();
    collector_->recordScan();

    EXPECT_EQ(collector_->getTotalReads(), 2u);
    EXPECT_EQ(collector_->getTotalWrites(), 1u);
    EXPECT_EQ(collector_->getTotalDeletes(), 1u);
    EXPECT_EQ(collector_->getTotalScans(), 2u);
}

/**
 * Test: Cache hit/miss tracking works correctly.
 */
TEST_F(MetricsCollectorTest, CacheMetrics) {
    EXPECT_EQ(collector_->getCacheHits(), 0u);
    EXPECT_EQ(collector_->getCacheMisses(), 0u);

    collector_->recordCacheHit();
    collector_->recordCacheHit();
    collector_->recordCacheHit();
    collector_->recordCacheMiss();

    EXPECT_EQ(collector_->getCacheHits(), 3u);
    EXPECT_EQ(collector_->getCacheMisses(), 1u);
}

/**
 * Test: Transaction lifecycle tracking (begin, commit, abort).
 */
TEST_F(MetricsCollectorTest, TransactionMetrics) {
    EXPECT_EQ(collector_->getActiveTransactions(), 0u);

    // Begin 3 transactions
    collector_->recordTransactionBegin();
    collector_->recordTransactionBegin();
    collector_->recordTransactionBegin();
    EXPECT_EQ(collector_->getActiveTransactions(), 3u);

    // Commit 1
    collector_->recordTransactionCommit();
    EXPECT_EQ(collector_->getActiveTransactions(), 2u);

    // Abort 1
    collector_->recordTransactionAbort();
    EXPECT_EQ(collector_->getActiveTransactions(), 1u);
}

/**
 * Test: Thread-safe counter increments from multiple threads.
 *
 * This verifies that atomic counters don't lose increments under
 * concurrent access. Each thread increments the counter 1000 times,
 * so the total should be num_threads * 1000.
 */
TEST_F(MetricsCollectorTest, ThreadSafeCounterIncrements) {
    const int num_threads = 4;
    const int ops_per_thread = 1000;

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([this, ops_per_thread]() {
            for (int i = 0; i < ops_per_thread; ++i) {
                collector_->recordRead(100);
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    // All increments should be accounted for (no lost updates)
    EXPECT_EQ(collector_->getTotalReads(),
              static_cast<uint64_t>(num_threads * ops_per_thread));
}

/**
 * Test: Thread-safe mixed operations from multiple threads.
 */
TEST_F(MetricsCollectorTest, ThreadSafeMixedOperations) {
    const int num_threads = 4;
    const int ops_per_thread = 500;

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([this, ops_per_thread]() {
            for (int i = 0; i < ops_per_thread; ++i) {
                collector_->recordRead(100);
                collector_->recordWrite(200);
                collector_->recordCacheHit();
                collector_->recordCacheMiss();
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    uint64_t expected = static_cast<uint64_t>(num_threads * ops_per_thread);
    EXPECT_EQ(collector_->getTotalReads(), expected);
    EXPECT_EQ(collector_->getTotalWrites(), expected);
    EXPECT_EQ(collector_->getCacheHits(), expected);
    EXPECT_EQ(collector_->getCacheMisses(), expected);
}

/**
 * Test: Snapshot captures current counter values.
 */
TEST_F(MetricsCollectorTest, SnapshotCapture) {
    collector_->recordRead(100);
    collector_->recordRead(200);
    collector_->recordWrite(300);
    collector_->recordCacheHit();
    collector_->recordCacheHit();
    collector_->recordCacheMiss();
    collector_->recordTransactionBegin();

    auto snapshot = collector_->takeSnapshot();

    EXPECT_EQ(snapshot.total_reads, 2u);
    EXPECT_EQ(snapshot.total_writes, 1u);
    EXPECT_EQ(snapshot.cache_hits, 2u);
    EXPECT_EQ(snapshot.cache_misses, 1u);
    EXPECT_EQ(snapshot.active_transactions, 1u);
}

/**
 * Test: Snapshot includes latency percentiles.
 */
TEST_F(MetricsCollectorTest, SnapshotLatencyPercentiles) {
    // Record 100 reads at 50us (all in first bucket)
    for (int i = 0; i < 100; ++i) {
        collector_->recordRead(50);
    }

    auto snapshot = collector_->takeSnapshot();

    // All reads are < 100us, so all percentiles should be bucket 0 bound (100)
    EXPECT_EQ(snapshot.read_latency_p50, 100u);
    EXPECT_EQ(snapshot.read_latency_p95, 100u);
    EXPECT_EQ(snapshot.read_latency_p99, 100u);
}

/**
 * Test: Cache hit rate calculation in snapshot.
 */
TEST_F(MetricsCollectorTest, CacheHitRateCalculation) {
    // 75% hit rate: 3 hits, 1 miss
    collector_->recordCacheHit();
    collector_->recordCacheHit();
    collector_->recordCacheHit();
    collector_->recordCacheMiss();

    auto snapshot = collector_->takeSnapshot();
    double hit_rate = snapshot.getCacheHitRate();

    EXPECT_NEAR(hit_rate, 75.0, 0.01);
}

/**
 * Test: Cache hit rate is 0 when no cache operations occurred.
 */
TEST_F(MetricsCollectorTest, CacheHitRateNoOps) {
    auto snapshot = collector_->takeSnapshot();
    EXPECT_DOUBLE_EQ(snapshot.getCacheHitRate(), 0.0);
}

/**
 * Test: Reset clears all counters.
 */
TEST_F(MetricsCollectorTest, Reset) {
    collector_->recordRead(100);
    collector_->recordWrite(200);
    collector_->recordCacheHit();
    collector_->recordTransactionBegin();

    collector_->reset();

    EXPECT_EQ(collector_->getTotalReads(), 0u);
    EXPECT_EQ(collector_->getTotalWrites(), 0u);
    EXPECT_EQ(collector_->getCacheHits(), 0u);
    EXPECT_EQ(collector_->getActiveTransactions(), 0u);
}

/**
 * Test: Snapshot JSON output contains expected fields.
 */
TEST_F(MetricsCollectorTest, JsonOutputFormat) {
    collector_->recordRead(100);
    collector_->recordWrite(200);
    collector_->recordCacheHit();

    auto snapshot = collector_->takeSnapshot();
    std::string json = snapshot.toJson();

    // Verify key fields are present in the JSON output
    EXPECT_NE(json.find("\"throughput\""), std::string::npos);
    EXPECT_NE(json.find("\"total_reads\": 1"), std::string::npos);
    EXPECT_NE(json.find("\"total_writes\": 1"), std::string::npos);
    EXPECT_NE(json.find("\"cache\""), std::string::npos);
    EXPECT_NE(json.find("\"hits\": 1"), std::string::npos);
    EXPECT_NE(json.find("\"transactions\""), std::string::npos);
    EXPECT_NE(json.find("\"latency_us\""), std::string::npos);
    EXPECT_NE(json.find("\"p50\""), std::string::npos);
    EXPECT_NE(json.find("\"p95\""), std::string::npos);
    EXPECT_NE(json.find("\"p99\""), std::string::npos);
}

// ============================================================================
// HEALTH MONITOR TESTS
// ============================================================================

class HealthMonitorTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create health monitor with a dummy data directory and 100 max connections
        monitor_ = std::make_unique<HealthMonitor>("", 100);
    }

    std::unique_ptr<HealthMonitor> monitor_;
};

/**
 * Test: Fresh health monitor reports HEALTHY status.
 */
TEST_F(HealthMonitorTest, InitiallyHealthy) {
    auto health = monitor_->checkHealth();
    EXPECT_EQ(health.status, HealthStatus::HEALTHY);
}

/**
 * Test: Connection increment and decrement work correctly.
 */
TEST_F(HealthMonitorTest, ConnectionTracking) {
    EXPECT_EQ(monitor_->getActiveConnections(), 0u);

    monitor_->incrementConnections();
    monitor_->incrementConnections();
    monitor_->incrementConnections();
    EXPECT_EQ(monitor_->getActiveConnections(), 3u);

    monitor_->decrementConnections();
    EXPECT_EQ(monitor_->getActiveConnections(), 2u);
}

/**
 * Test: Decrementing connections below 0 is safe (no underflow).
 */
TEST_F(HealthMonitorTest, ConnectionDecrementUnderflow) {
    EXPECT_EQ(monitor_->getActiveConnections(), 0u);

    // Should not underflow (stays at 0)
    monitor_->decrementConnections();
    EXPECT_EQ(monitor_->getActiveConnections(), 0u);
}

/**
 * Test: High connection count triggers DEGRADED status.
 */
TEST_F(HealthMonitorTest, DegradedOnHighConnections) {
    // With max_connections = 100 and degraded threshold = 80%,
    // 80 connections should trigger DEGRADED
    for (uint32_t i = 0; i < 85; ++i) {
        monitor_->incrementConnections();
    }

    auto health = monitor_->checkHealth();
    EXPECT_EQ(health.status, HealthStatus::DEGRADED);
    EXPECT_EQ(health.active_connections, 85u);
}

/**
 * Test: Very high connection count triggers CRITICAL status.
 */
TEST_F(HealthMonitorTest, CriticalOnVeryHighConnections) {
    // With max_connections = 100 and critical threshold = 95%,
    // 96 connections should trigger CRITICAL
    for (uint32_t i = 0; i < 96; ++i) {
        monitor_->incrementConnections();
    }

    auto health = monitor_->checkHealth();
    EXPECT_EQ(health.status, HealthStatus::CRITICAL);
}

/**
 * Test: Uptime increases over time.
 */
TEST_F(HealthMonitorTest, UptimeTracking) {
    auto health = monitor_->checkHealth();
    EXPECT_GE(health.uptime_seconds, 0.0);
    // Uptime should be very small since we just created the monitor
    EXPECT_LT(health.uptime_seconds, 5.0);
}

/**
 * Test: Health snapshot JSON output contains expected fields.
 */
TEST_F(HealthMonitorTest, JsonOutputFormat) {
    monitor_->incrementConnections();

    auto health = monitor_->checkHealth();
    std::string json = health.toJson();

    // Verify key fields present
    EXPECT_NE(json.find("\"status\""), std::string::npos);
    EXPECT_NE(json.find("\"HEALTHY\""), std::string::npos);
    EXPECT_NE(json.find("\"uptime_seconds\""), std::string::npos);
    EXPECT_NE(json.find("\"memory\""), std::string::npos);
    EXPECT_NE(json.find("\"rss_bytes\""), std::string::npos);
    EXPECT_NE(json.find("\"disk\""), std::string::npos);
    EXPECT_NE(json.find("\"connections\""), std::string::npos);
    EXPECT_NE(json.find("\"active\": 1"), std::string::npos);
    EXPECT_NE(json.find("\"max\": 100"), std::string::npos);
}

/**
 * Test: Memory RSS is reported (non-zero on supported platforms).
 *
 * On macOS and Linux, getMemoryRSS() should return a positive value.
 * On other platforms, it returns 0 (graceful degradation).
 */
TEST_F(HealthMonitorTest, MemoryRSSReported) {
    auto health = monitor_->checkHealth();

    // On macOS/Linux, RSS should be non-zero (our test process uses memory!)
#if defined(__APPLE__) || defined(__linux__)
    EXPECT_GT(health.memory_rss_bytes, 0u);
#endif
}

/**
 * Test: Thread-safe connection tracking under concurrent access.
 */
TEST_F(HealthMonitorTest, ThreadSafeConnectionTracking) {
    const int num_threads = 4;
    const int ops_per_thread = 100;

    std::vector<std::thread> threads;
    for (int t = 0; t < num_threads; ++t) {
        threads.emplace_back([this, ops_per_thread]() {
            for (int i = 0; i < ops_per_thread; ++i) {
                monitor_->incrementConnections();
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    uint32_t expected = static_cast<uint32_t>(num_threads * ops_per_thread);
    EXPECT_EQ(monitor_->getActiveConnections(), expected);
}

/**
 * Test: healthStatusToString returns correct strings.
 */
TEST(HealthStatusTest, StatusToString) {
    EXPECT_EQ(healthStatusToString(HealthStatus::HEALTHY), "HEALTHY");
    EXPECT_EQ(healthStatusToString(HealthStatus::DEGRADED), "DEGRADED");
    EXPECT_EQ(healthStatusToString(HealthStatus::CRITICAL), "CRITICAL");
}

/**
 * Test: setMaxConnections changes the threshold calculation.
 */
TEST_F(HealthMonitorTest, ChangeMaxConnections) {
    // Set max connections to 10
    monitor_->setMaxConnections(10);

    // 9 connections with max=10 => 90% => DEGRADED (>= 80%)
    for (uint32_t i = 0; i < 9; ++i) {
        monitor_->incrementConnections();
    }

    auto health = monitor_->checkHealth();
    EXPECT_EQ(health.status, HealthStatus::DEGRADED);
    EXPECT_EQ(health.max_connections, 10u);
}

} // namespace minidb
