#include <gtest/gtest.h>
#include "storage/page.h"
#include "common/types.h"

namespace minidb {

class PageTest : public ::testing::Test {
protected:
    void SetUp() override {
        page_ = new Page();
    }

    void TearDown() override {
        delete page_;
    }

    Page* page_;
};

TEST_F(PageTest, BasicPageOperations) {
    // Test page ID
    EXPECT_EQ(page_->getPageId(), INVALID_PAGE_ID);
    page_->setPageId(42);
    EXPECT_EQ(page_->getPageId(), 42);

    // Test page type
    EXPECT_EQ(page_->getPageType(), PageType::INVALID);
    page_->setPageType(PageType::TABLE_PAGE);
    EXPECT_EQ(page_->getPageType(), PageType::TABLE_PAGE);

    // Test LSN
    EXPECT_EQ(page_->getLSN(), 0);
    page_->setLSN(100);
    EXPECT_EQ(page_->getLSN(), 100);
}

TEST_F(PageTest, PinCount) {
    EXPECT_EQ(page_->getPinCount(), 0);

    page_->incrementPinCount();
    EXPECT_EQ(page_->getPinCount(), 1);

    page_->incrementPinCount();
    EXPECT_EQ(page_->getPinCount(), 2);

    page_->decrementPinCount();
    EXPECT_EQ(page_->getPinCount(), 1);

    page_->decrementPinCount();
    EXPECT_EQ(page_->getPinCount(), 0);

    // Should not go below 0
    page_->decrementPinCount();
    EXPECT_EQ(page_->getPinCount(), 0);
}

TEST_F(PageTest, DirtyFlag) {
    EXPECT_FALSE(page_->isDirty());

    page_->setDirty(true);
    EXPECT_TRUE(page_->isDirty());

    page_->setDirty(false);
    EXPECT_FALSE(page_->isDirty());
}

TEST_F(PageTest, FreeSpace) {
    // Initial free space should be PAGE_SIZE - header size
    size_t expected_free = PAGE_SIZE - sizeof(PageHeader);
    EXPECT_EQ(page_->getFreeSpaceSize(), expected_free);

    // Test free space check
    EXPECT_TRUE(page_->hasFreeSpace(100));
    EXPECT_TRUE(page_->hasFreeSpace(expected_free));
    EXPECT_FALSE(page_->hasFreeSpace(expected_free + 1));
}

TEST_F(PageTest, RecordCount) {
    EXPECT_EQ(page_->getNumRecords(), 0);

    page_->incrementNumRecords();
    EXPECT_EQ(page_->getNumRecords(), 1);

    page_->incrementNumRecords();
    EXPECT_EQ(page_->getNumRecords(), 2);

    page_->decrementNumRecords();
    EXPECT_EQ(page_->getNumRecords(), 1);
}

TEST_F(PageTest, LinkedPages) {
    EXPECT_EQ(page_->getNextPageId(), INVALID_PAGE_ID);
    EXPECT_EQ(page_->getPrevPageId(), INVALID_PAGE_ID);

    page_->setNextPageId(10);
    page_->setPrevPageId(5);

    EXPECT_EQ(page_->getNextPageId(), 10);
    EXPECT_EQ(page_->getPrevPageId(), 5);
}

TEST_F(PageTest, ResetPage) {
    page_->setPageId(42);
    page_->setDirty(true);
    page_->incrementPinCount();

    page_->reset();

    EXPECT_EQ(page_->getPageId(), INVALID_PAGE_ID);
    EXPECT_FALSE(page_->isDirty());
    EXPECT_EQ(page_->getPinCount(), 0);
}

TEST_F(PageTest, DataArea) {
    char* data_area = page_->getDataArea();
    EXPECT_NE(data_area, nullptr);

    // Write some data
    const char* test_string = "Hello, MiniDB!";
    std::strcpy(data_area, test_string);

    // Read it back
    EXPECT_STREQ(data_area, test_string);
}

} // namespace minidb
