#include <gtest/gtest.h>
#include "storage/bplustree.h"
#include "storage/buffer_pool.h"
#include "storage/disk_manager.h"
#include "common/types.h"
#include <filesystem>

namespace minidb {

class BPlusTreeTest : public ::testing::Test {
protected:
    void SetUp() override {
        db_file_ = "/tmp/test_bplustree.db";
        std::filesystem::remove(db_file_);

        disk_manager_ = new DiskManager(db_file_);
        buffer_pool_ = new BufferPoolManager(50, disk_manager_);
        tree_ = new BPlusTree(buffer_pool_);
    }

    void TearDown() override {
        delete tree_;
        delete buffer_pool_;
        delete disk_manager_;
        std::filesystem::remove(db_file_);
    }

    std::string db_file_;
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_;
    BPlusTree* tree_;
};

TEST_F(BPlusTreeTest, InsertAndSearch) {
    // Insert key-value pairs
    EXPECT_EQ(tree_->insert(10, "value10"), Status::OK);
    EXPECT_EQ(tree_->insert(20, "value20"), Status::OK);
    EXPECT_EQ(tree_->insert(5, "value5"), Status::OK);

    // Search for keys
    auto result1 = tree_->search(10);
    ASSERT_TRUE(result1.has_value());
    EXPECT_EQ(result1.value(), "value10");

    auto result2 = tree_->search(20);
    ASSERT_TRUE(result2.has_value());
    EXPECT_EQ(result2.value(), "value20");

    auto result3 = tree_->search(5);
    ASSERT_TRUE(result3.has_value());
    EXPECT_EQ(result3.value(), "value5");

    // Search for non-existent key
    auto result4 = tree_->search(100);
    EXPECT_FALSE(result4.has_value());
}

TEST_F(BPlusTreeTest, DuplicateKey) {
    EXPECT_EQ(tree_->insert(10, "value1"), Status::OK);
    EXPECT_EQ(tree_->insert(10, "value2"), Status::DUPLICATE_KEY);

    // Original value should remain
    auto result = tree_->search(10);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value(), "value1");
}

TEST_F(BPlusTreeTest, MultipleInserts) {
    // Insert 100 key-value pairs
    for (int i = 0; i < 100; i++) {
        std::string value = "value" + std::to_string(i);
        EXPECT_EQ(tree_->insert(i, value), Status::OK);
    }

    // Verify all insertions
    for (int i = 0; i < 100; i++) {
        auto result = tree_->search(i);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), "value" + std::to_string(i));
    }
}

TEST_F(BPlusTreeTest, RangeScan) {
    // Insert values
    for (int i = 0; i < 20; i++) {
        tree_->insert(i * 10, "value" + std::to_string(i * 10));
    }

    // Range scan [50, 150]
    auto results = tree_->rangeScan(50, 150);

    // Should get keys: 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150
    EXPECT_EQ(results.size(), 11);

    // Verify keys are in order
    for (size_t i = 0; i < results.size(); i++) {
        int64_t expected_key = 50 + (i * 10);
        EXPECT_EQ(results[i].key, expected_key);
        EXPECT_EQ(results[i].value, "value" + std::to_string(expected_key));
    }
}

TEST_F(BPlusTreeTest, RangeScanEmpty) {
    tree_->insert(10, "value10");
    tree_->insert(50, "value50");

    // Range with no matching keys
    auto results = tree_->rangeScan(20, 40);
    EXPECT_EQ(results.size(), 0);
}

TEST_F(BPlusTreeTest, RangeScanSingleKey) {
    tree_->insert(10, "value10");
    tree_->insert(20, "value20");
    tree_->insert(30, "value30");

    // Range scan for single key
    auto results = tree_->rangeScan(20, 20);
    EXPECT_EQ(results.size(), 1);
    EXPECT_EQ(results[0].key, 20);
    EXPECT_EQ(results[0].value, "value20");
}

TEST_F(BPlusTreeTest, UnorderedInserts) {
    // Insert in random order
    std::vector<int> keys = {50, 10, 90, 30, 70, 20, 60, 40, 80, 100};

    for (int key : keys) {
        tree_->insert(key, "value" + std::to_string(key));
    }

    // Verify all keys
    for (int key : keys) {
        auto result = tree_->search(key);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), "value" + std::to_string(key));
    }

    // Range scan should return sorted
    auto results = tree_->rangeScan(0, 200);
    EXPECT_EQ(results.size(), keys.size());

    for (size_t i = 1; i < results.size(); i++) {
        EXPECT_LT(results[i-1].key, results[i].key);
    }
}

TEST_F(BPlusTreeTest, LargeValues) {
    // Insert with large string values
    std::string large_value(1000, 'X');

    for (int i = 0; i < 10; i++) {
        tree_->insert(i, large_value + std::to_string(i));
    }

    // Verify
    for (int i = 0; i < 10; i++) {
        auto result = tree_->search(i);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), large_value + std::to_string(i));
    }
}

TEST_F(BPlusTreeTest, EmptyTree) {
    // Search in empty tree
    auto result = tree_->search(10);
    EXPECT_FALSE(result.has_value());

    // Range scan in empty tree
    auto results = tree_->rangeScan(0, 100);
    EXPECT_EQ(results.size(), 0);

    EXPECT_TRUE(tree_->isEmpty());
}

TEST_F(BPlusTreeTest, SplitTest) {
    // Insert enough values to cause splits
    // This will test the split logic
    for (int i = 0; i < 200; i++) {
        Status status = tree_->insert(i, "value" + std::to_string(i));
        EXPECT_EQ(status, Status::OK);
    }

    // Verify all values
    for (int i = 0; i < 200; i++) {
        auto result = tree_->search(i);
        ASSERT_TRUE(result.has_value()) << "Key " << i << " not found";
        EXPECT_EQ(result.value(), "value" + std::to_string(i));
    }
}

} // namespace minidb
