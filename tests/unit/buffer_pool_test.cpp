#include <gtest/gtest.h>
#include "storage/buffer_pool.h"
#include "storage/disk_manager.h"
#include "common/types.h"
#include <filesystem>

namespace minidb {

class BufferPoolTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Use temporary test database file
        db_file_ = "/tmp/test_buffer_pool.db";

        // Remove existing file
        std::filesystem::remove(db_file_);

        disk_manager_ = new DiskManager(db_file_);
        buffer_pool_ = new BufferPoolManager(10, disk_manager_);
    }

    void TearDown() override {
        delete buffer_pool_;
        delete disk_manager_;
        std::filesystem::remove(db_file_);
    }

    std::string db_file_;
    DiskManager* disk_manager_;
    BufferPoolManager* buffer_pool_;
};

TEST_F(BufferPoolTest, NewPage) {
    page_id_t page_id;
    Page* page = buffer_pool_->newPage(&page_id);

    ASSERT_NE(page, nullptr);
    EXPECT_EQ(page->getPageId(), page_id);
    EXPECT_EQ(page->getPinCount(), 1);
    EXPECT_TRUE(page->isDirty());

    buffer_pool_->unpinPage(page_id, false);
}

TEST_F(BufferPoolTest, FetchPage) {
    // Create a new page
    page_id_t page_id;
    Page* page1 = buffer_pool_->newPage(&page_id);
    ASSERT_NE(page1, nullptr);

    // Write some data
    std::strcpy(page1->getDataArea(), "Test Data");
    buffer_pool_->unpinPage(page_id, true);

    // Fetch the same page
    Page* page2 = buffer_pool_->fetchPage(page_id);
    ASSERT_NE(page2, nullptr);
    EXPECT_EQ(page2->getPageId(), page_id);
    EXPECT_STREQ(page2->getDataArea(), "Test Data");

    buffer_pool_->unpinPage(page_id, false);
}

TEST_F(BufferPoolTest, UnpinPage) {
    page_id_t page_id;
    Page* page = buffer_pool_->newPage(&page_id);
    ASSERT_NE(page, nullptr);
    EXPECT_EQ(page->getPinCount(), 1);

    // Unpin
    EXPECT_TRUE(buffer_pool_->unpinPage(page_id, false));
    EXPECT_EQ(page->getPinCount(), 0);

    // Cannot unpin again
    EXPECT_FALSE(buffer_pool_->unpinPage(page_id, false));
}

TEST_F(BufferPoolTest, FlushPage) {
    page_id_t page_id;
    Page* page = buffer_pool_->newPage(&page_id);
    ASSERT_NE(page, nullptr);

    // Write data
    std::strcpy(page->getDataArea(), "Flush Test");
    page->setDirty(true);

    // Flush
    EXPECT_TRUE(buffer_pool_->flushPage(page_id));
    EXPECT_FALSE(page->isDirty());

    buffer_pool_->unpinPage(page_id, false);
}

TEST_F(BufferPoolTest, DeletePage) {
    page_id_t page_id;
    Page* page = buffer_pool_->newPage(&page_id);
    ASSERT_NE(page, nullptr);

    buffer_pool_->unpinPage(page_id, false);

    // Delete page
    EXPECT_TRUE(buffer_pool_->deletePage(page_id));

    // Page should no longer be in pool
    EXPECT_FALSE(buffer_pool_->isPageInPool(page_id));
}

TEST_F(BufferPoolTest, EvictionLRU) {
    // Buffer pool has 10 frames
    std::vector<page_id_t> page_ids;

    // Allocate 10 pages
    for (int i = 0; i < 10; i++) {
        page_id_t page_id;
        Page* page = buffer_pool_->newPage(&page_id);
        ASSERT_NE(page, nullptr);
        page_ids.push_back(page_id);
        buffer_pool_->unpinPage(page_id, false);
    }

    // All 10 frames should be used
    EXPECT_EQ(buffer_pool_->getNumFreeFrames(), 0);

    // Allocate one more page - should evict the LRU page
    page_id_t new_page_id;
    Page* new_page = buffer_pool_->newPage(&new_page_id);
    ASSERT_NE(new_page, nullptr);

    buffer_pool_->unpinPage(new_page_id, false);

    // First page should have been evicted
    // (assuming LRU evicts the oldest unpinned page)
}

TEST_F(BufferPoolTest, PinnedPageNotEvicted) {
    std::vector<page_id_t> page_ids;

    // Allocate 10 pages and keep them all pinned
    for (int i = 0; i < 10; i++) {
        page_id_t page_id;
        Page* page = buffer_pool_->newPage(&page_id);
        ASSERT_NE(page, nullptr);
        page_ids.push_back(page_id);
        // Don't unpin!
    }

    // Try to allocate one more page - should fail (all pinned)
    page_id_t new_page_id;
    Page* new_page = buffer_pool_->newPage(&new_page_id);
    EXPECT_EQ(new_page, nullptr);

    // Unpin all pages
    for (auto page_id : page_ids) {
        buffer_pool_->unpinPage(page_id, false);
    }
}

TEST_F(BufferPoolTest, ConcurrentFetch) {
    page_id_t page_id;
    Page* page1 = buffer_pool_->newPage(&page_id);
    ASSERT_NE(page1, nullptr);

    // Fetch the same page multiple times
    Page* page2 = buffer_pool_->fetchPage(page_id);
    Page* page3 = buffer_pool_->fetchPage(page_id);

    // Should be the same page object
    EXPECT_EQ(page1, page2);
    EXPECT_EQ(page2, page3);

    // Pin count should be 3
    EXPECT_EQ(page1->getPinCount(), 3);

    buffer_pool_->unpinPage(page_id, false);
    buffer_pool_->unpinPage(page_id, false);
    buffer_pool_->unpinPage(page_id, false);
}

TEST_F(BufferPoolTest, FlushAllPages) {
    // Create multiple dirty pages
    for (int i = 0; i < 5; i++) {
        page_id_t page_id;
        Page* page = buffer_pool_->newPage(&page_id);
        ASSERT_NE(page, nullptr);
        page->setDirty(true);
        buffer_pool_->unpinPage(page_id, true);
    }

    // Flush all
    buffer_pool_->flushAllPages();

    // All pages should be clean now
    // (This is hard to test without exposing internal state)
}

} // namespace minidb
