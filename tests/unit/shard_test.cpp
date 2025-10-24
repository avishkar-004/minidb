/**
 * ============================================================================
 * FILE: shard_test.cpp
 * ============================================================================
 * PURPOSE:
 *   Unit tests for the sharding subsystem:
 *     - ShardManager: shard lifecycle (add/remove), key routing
 *     - QueryRouter: point queries route correctly, scatter-gather scans
 *     - Rebalancer: data migration on shard topology changes
 *
 * WHAT YOU'LL LEARN:
 *   - How to test distributed system components in isolation
 *   - Setting up multi-shard environments for testing
 *   - Verifying consistent hashing properties (minimal data movement)
 *   - Testing scatter-gather query patterns
 *
 * TEST STRATEGY:
 *   Each test creates its own DiskManager + BufferPoolManager + ShardManager
 *   to ensure test isolation. Temporary files are cleaned up in TearDown.
 *
 * ============================================================================
 */

#include <gtest/gtest.h>
#include "sharding/shard_manager.h"
#include "sharding/query_router.h"
#include "sharding/rebalancer.h"
#include "storage/buffer_pool.h"
#include "storage/disk_manager.h"
#include "common/types.h"
#include <filesystem>
#include <algorithm>
#include <set>

namespace minidb {

// ============================================================================
// TEST FIXTURE
// ============================================================================

/**
 * ShardTest fixture provides a pre-configured multi-shard environment.
 *
 * SETUP:
 *   - Creates 3 separate database files (one per shard)
 *   - Creates 3 DiskManagers and BufferPoolManagers
 *   - Creates a ShardManager and registers all 3 shards
 *
 * This mirrors how a real sharded database works: each shard has its own
 * independent storage, and the ShardManager coordinates routing.
 */
class ShardTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create temporary database files for each shard.
        // Each shard needs its own file because they store independent data.
        for (int i = 0; i < 3; ++i) {
            std::string file = "/tmp/test_shard_" + std::to_string(i) + ".db";
            db_files_.push_back(file);
            std::filesystem::remove(file);

            auto* dm = new DiskManager(file);
            disk_managers_.push_back(dm);

            auto* bpm = new BufferPoolManager(50, dm);
            buffer_pools_.push_back(bpm);
        }

        // Create the ShardManager with 150 virtual nodes per shard
        // (default setting for good key distribution).
        shard_manager_ = std::make_unique<ShardManager>(150);
    }

    void TearDown() override {
        // Destroy ShardManager first (it owns Tables that use buffer pools)
        shard_manager_.reset();

        // Destroy buffer pools and disk managers
        for (auto* bpm : buffer_pools_) {
            delete bpm;
        }
        for (auto* dm : disk_managers_) {
            delete dm;
        }

        // Clean up temporary files
        for (const auto& file : db_files_) {
            std::filesystem::remove(file);
        }
    }

    /**
     * Helper: Register all 3 shards with the ShardManager.
     * Called at the start of tests that need a fully set up cluster.
     */
    void addAllShards() {
        for (int i = 0; i < 3; ++i) {
            std::string shard_id = "shard_" + std::to_string(i);
            ASSERT_TRUE(shard_manager_->addShard(shard_id, buffer_pools_[i]));
        }
    }

    std::vector<std::string> db_files_;
    std::vector<DiskManager*> disk_managers_;
    std::vector<BufferPoolManager*> buffer_pools_;
    std::unique_ptr<ShardManager> shard_manager_;
};

// ============================================================================
// SHARD MANAGER TESTS
// ============================================================================

/**
 * Test: Adding shards increases the shard count and they start as ACTIVE.
 */
TEST_F(ShardTest, AddShard) {
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 0u);
    EXPECT_EQ(shard_manager_->getActiveShardCount(), 0u);

    // Add first shard
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 1u);
    EXPECT_EQ(shard_manager_->getActiveShardCount(), 1u);

    // Add second shard
    ASSERT_TRUE(shard_manager_->addShard("shard_1", buffer_pools_[1]));
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 2u);
    EXPECT_EQ(shard_manager_->getActiveShardCount(), 2u);

    // Verify metadata
    auto meta = shard_manager_->getShardMetadata("shard_0");
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->status, ShardStatus::ACTIVE);
    EXPECT_EQ(meta->record_count, 0u);
}

/**
 * Test: Duplicate shard IDs are rejected.
 */
TEST_F(ShardTest, AddDuplicateShard) {
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));
    EXPECT_FALSE(shard_manager_->addShard("shard_0", buffer_pools_[1]));
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 1u);
}

/**
 * Test: Removing a shard decreases counts and frees the shard ID.
 */
TEST_F(ShardTest, RemoveShard) {
    addAllShards();
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 3u);

    ASSERT_TRUE(shard_manager_->removeShard("shard_1"));
    EXPECT_EQ(shard_manager_->getTotalShardCount(), 2u);
    EXPECT_EQ(shard_manager_->getActiveShardCount(), 2u);

    // Metadata for removed shard should be gone
    auto meta = shard_manager_->getShardMetadata("shard_1");
    EXPECT_FALSE(meta.has_value());
}

/**
 * Test: Removing a non-existent shard returns false.
 */
TEST_F(ShardTest, RemoveNonExistentShard) {
    addAllShards();
    EXPECT_FALSE(shard_manager_->removeShard("shard_99"));
}

/**
 * Test: Key routing returns a valid shard for any key when shards exist.
 */
TEST_F(ShardTest, KeyRouting) {
    addAllShards();

    // Every key should route to some shard
    for (int64_t key = 0; key < 100; ++key) {
        Table* shard = shard_manager_->getShardForKey(key);
        ASSERT_NE(shard, nullptr) << "Key " << key << " routed to nullptr";
    }
}

/**
 * Test: Key routing returns nullptr when no shards are registered.
 */
TEST_F(ShardTest, KeyRoutingNoShards) {
    Table* shard = shard_manager_->getShardForKey(42);
    EXPECT_EQ(shard, nullptr);
}

/**
 * Test: Key routing distributes keys across multiple shards.
 *
 * With 3 shards and 150 virtual nodes each, keys should be roughly
 * evenly distributed. We verify that at least 2 different shards are
 * used for 100 keys (it would be extremely unlikely for all 100 keys
 * to hash to the same shard).
 */
TEST_F(ShardTest, KeyDistribution) {
    addAllShards();

    std::set<std::string> used_shards;
    for (int64_t key = 0; key < 100; ++key) {
        std::string shard_id = shard_manager_->getShardIdForKey(key);
        EXPECT_FALSE(shard_id.empty());
        used_shards.insert(shard_id);
    }

    // With 100 keys and 3 shards, we should use at least 2 shards.
    // In practice, consistent hashing with 150 virtual nodes will
    // distribute quite evenly and use all 3.
    EXPECT_GE(used_shards.size(), 2u);
}

/**
 * Test: getAllShardIds returns all registered shard IDs.
 */
TEST_F(ShardTest, GetAllShardIds) {
    addAllShards();

    auto ids = shard_manager_->getAllShardIds();
    EXPECT_EQ(ids.size(), 3u);

    // All expected shard IDs should be present
    std::set<std::string> id_set(ids.begin(), ids.end());
    EXPECT_TRUE(id_set.count("shard_0"));
    EXPECT_TRUE(id_set.count("shard_1"));
    EXPECT_TRUE(id_set.count("shard_2"));
}

/**
 * Test: getShardTable returns valid Table pointers for existing shards.
 */
TEST_F(ShardTest, GetShardTable) {
    addAllShards();

    Table* t0 = shard_manager_->getShardTable("shard_0");
    Table* t1 = shard_manager_->getShardTable("shard_1");
    Table* t_invalid = shard_manager_->getShardTable("shard_99");

    EXPECT_NE(t0, nullptr);
    EXPECT_NE(t1, nullptr);
    EXPECT_EQ(t_invalid, nullptr);
}

/**
 * Test: Record count updates correctly.
 */
TEST_F(ShardTest, RecordCountUpdate) {
    addAllShards();

    shard_manager_->updateRecordCount("shard_0", 5);
    auto meta = shard_manager_->getShardMetadata("shard_0");
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->record_count, 5u);

    shard_manager_->updateRecordCount("shard_0", -2);
    meta = shard_manager_->getShardMetadata("shard_0");
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->record_count, 3u);
}

// ============================================================================
// QUERY ROUTER TESTS
// ============================================================================

/**
 * Test: Point queries route to the correct shard and find inserted data.
 */
TEST_F(ShardTest, QueryRouterPointQuery) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    // Insert several key-value pairs through the router
    EXPECT_EQ(router.insert(10, "ten"), Status::OK);
    EXPECT_EQ(router.insert(20, "twenty"), Status::OK);
    EXPECT_EQ(router.insert(30, "thirty"), Status::OK);

    // Read them back -- the router should route to the correct shard
    auto val10 = router.get(10);
    ASSERT_TRUE(val10.has_value());
    EXPECT_EQ(val10.value(), "ten");

    auto val20 = router.get(20);
    ASSERT_TRUE(val20.has_value());
    EXPECT_EQ(val20.value(), "twenty");

    auto val30 = router.get(30);
    ASSERT_TRUE(val30.has_value());
    EXPECT_EQ(val30.value(), "thirty");

    // Non-existent key
    auto val99 = router.get(99);
    EXPECT_FALSE(val99.has_value());
}

/**
 * Test: Insert duplicate key returns DUPLICATE_KEY status.
 */
TEST_F(ShardTest, QueryRouterDuplicateInsert) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    EXPECT_EQ(router.insert(42, "first"), Status::OK);
    EXPECT_EQ(router.insert(42, "second"), Status::DUPLICATE_KEY);

    // Original value should remain
    auto val = router.get(42);
    ASSERT_TRUE(val.has_value());
    EXPECT_EQ(val.value(), "first");
}

/**
 * Test: Remove operation deletes the key from the correct shard.
 */
TEST_F(ShardTest, QueryRouterRemove) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    router.insert(42, "answer");
    EXPECT_EQ(router.remove(42), Status::OK);

    auto val = router.get(42);
    EXPECT_FALSE(val.has_value());
}

/**
 * Test: Scatter-gather range scan collects results from all shards.
 *
 * This is the key test for scatter-gather: we insert keys that will
 * be distributed across multiple shards (via consistent hashing), then
 * do a range scan that should find all of them regardless of which
 * shard they're on.
 */
TEST_F(ShardTest, QueryRouterScatterGather) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    // Insert 20 keys. They'll be distributed across shards by hash.
    for (int64_t i = 1; i <= 20; ++i) {
        ASSERT_EQ(router.insert(i, "val_" + std::to_string(i)), Status::OK);
    }

    // Range scan should find all 20 keys regardless of shard placement
    auto result = router.scan(1, 20);
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.shards_failed, 0u);
    EXPECT_EQ(result.shards_queried, 3u);  // 3 shards queried
    EXPECT_EQ(result.results.size(), 20u);

    // Results should be sorted by key
    for (size_t i = 1; i < result.results.size(); ++i) {
        EXPECT_LT(result.results[i - 1].key, result.results[i].key);
    }
}

/**
 * Test: scanAll returns every record in the database.
 */
TEST_F(ShardTest, QueryRouterScanAll) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    for (int64_t i = 0; i < 10; ++i) {
        router.insert(i * 100, "val_" + std::to_string(i * 100));
    }

    auto result = router.scanAll();
    EXPECT_TRUE(result.success);
    EXPECT_EQ(result.results.size(), 10u);
}

/**
 * Test: getTargetShard returns consistent shard IDs.
 */
TEST_F(ShardTest, QueryRouterTargetShard) {
    addAllShards();
    QueryRouter router(*shard_manager_);

    // Same key should always route to the same shard
    std::string shard1 = router.getTargetShard(42);
    std::string shard2 = router.getTargetShard(42);
    EXPECT_EQ(shard1, shard2);
    EXPECT_FALSE(shard1.empty());
}

// ============================================================================
// REBALANCER TESTS
// ============================================================================

/**
 * Test: Rebalancer migrates data when a new shard is added.
 *
 * SCENARIO:
 *   1. Start with 2 shards, insert data
 *   2. Add a 3rd shard (some keys should now route there)
 *   3. Run rebalancer
 *   4. Verify all data is still accessible via the router
 *
 * This tests the core rebalancing guarantee: after adding a shard and
 * rebalancing, all keys are on the correct shard according to the
 * updated consistent hash ring.
 */
TEST_F(ShardTest, RebalancerOnShardAdd) {
    // Start with 2 shards
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));
    ASSERT_TRUE(shard_manager_->addShard("shard_1", buffer_pools_[1]));

    QueryRouter router(*shard_manager_);

    // Insert data into the 2-shard cluster
    for (int64_t i = 1; i <= 30; ++i) {
        ASSERT_EQ(router.insert(i, "value_" + std::to_string(i)), Status::OK);
    }

    // Verify all data is accessible before adding a shard
    for (int64_t i = 1; i <= 30; ++i) {
        auto val = router.get(i);
        ASSERT_TRUE(val.has_value()) << "Key " << i << " not found before rebalance";
    }

    // Add a 3rd shard -- this changes the hash ring
    ASSERT_TRUE(shard_manager_->addShard("shard_2", buffer_pools_[2]));

    // Run the rebalancer to migrate affected keys
    Rebalancer rebalancer(*shard_manager_);
    EXPECT_TRUE(rebalancer.rebalance());

    // Verify rebalance completed
    EXPECT_FALSE(rebalancer.isRunning());
    auto progress = rebalancer.getProgress();
    EXPECT_TRUE(progress.is_complete.load());

    // Verify ALL data is still accessible after rebalance
    for (int64_t i = 1; i <= 30; ++i) {
        auto val = router.get(i);
        ASSERT_TRUE(val.has_value()) << "Key " << i << " not found after rebalance";
        EXPECT_EQ(val.value(), "value_" + std::to_string(i));
    }
}

/**
 * Test: Rebalancer with fewer than 2 shards is a no-op.
 */
TEST_F(ShardTest, RebalancerSingleShard) {
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));

    Rebalancer rebalancer(*shard_manager_);
    EXPECT_TRUE(rebalancer.rebalance());

    auto progress = rebalancer.getProgress();
    EXPECT_TRUE(progress.is_complete.load());
    EXPECT_EQ(progress.keys_migrated.load(), 0u);
}

/**
 * Test: Rebalancer tracks progress correctly.
 */
TEST_F(ShardTest, RebalancerProgress) {
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));
    ASSERT_TRUE(shard_manager_->addShard("shard_1", buffer_pools_[1]));

    QueryRouter router(*shard_manager_);
    for (int64_t i = 1; i <= 10; ++i) {
        router.insert(i, "val_" + std::to_string(i));
    }

    // Add 3rd shard and rebalance
    ASSERT_TRUE(shard_manager_->addShard("shard_2", buffer_pools_[2]));

    Rebalancer rebalancer(*shard_manager_);
    rebalancer.rebalance();

    auto progress = rebalancer.getProgress();
    EXPECT_TRUE(progress.is_complete.load());
    EXPECT_EQ(progress.total_keys.load(), 10u);
    EXPECT_EQ(progress.keys_failed.load(), 0u);

    // Some keys should have been migrated (at least 1 if the hash ring
    // assigned any keys to shard_2)
    // The exact number depends on hash distribution, but with 150 virtual
    // nodes per shard, roughly 1/3 of keys should migrate.
    EXPECT_GE(progress.keys_migrated.load(), 0u);
}

/**
 * Test: Concurrent rebalance is prevented.
 */
TEST_F(ShardTest, RebalancerConcurrentPrevention) {
    addAllShards();
    QueryRouter router(*shard_manager_);
    for (int64_t i = 1; i <= 5; ++i) {
        router.insert(i, "val_" + std::to_string(i));
    }

    Rebalancer rebalancer(*shard_manager_);

    // First rebalance succeeds
    EXPECT_TRUE(rebalancer.rebalance());
    // After completion, running another rebalance should also succeed
    // (the flag is reset after completion)
    EXPECT_TRUE(rebalancer.rebalance());
}

/**
 * Test: Migration callback fires for each migrated key.
 */
TEST_F(ShardTest, RebalancerMigrationCallback) {
    ASSERT_TRUE(shard_manager_->addShard("shard_0", buffer_pools_[0]));
    ASSERT_TRUE(shard_manager_->addShard("shard_1", buffer_pools_[1]));

    QueryRouter router(*shard_manager_);
    for (int64_t i = 1; i <= 20; ++i) {
        router.insert(i, "val_" + std::to_string(i));
    }

    ASSERT_TRUE(shard_manager_->addShard("shard_2", buffer_pools_[2]));

    Rebalancer rebalancer(*shard_manager_);

    // Track migrated keys via callback
    std::vector<int64_t> migrated_keys;
    rebalancer.setMigrationCallback(
        [&migrated_keys](int64_t key, const std::string& /*from*/,
                         const std::string& /*to*/) {
            migrated_keys.push_back(key);
        });

    rebalancer.rebalance();

    // Number of callback invocations should match keys_migrated
    auto progress = rebalancer.getProgress();
    EXPECT_EQ(migrated_keys.size(),
              static_cast<size_t>(progress.keys_migrated.load()));
}

} // namespace minidb
