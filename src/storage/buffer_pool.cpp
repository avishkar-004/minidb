/*
 * ============================================================================
 * FILE: buffer_pool.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of BufferPoolManager - the caching layer that minimizes
 *   disk I/O by keeping frequently accessed pages in memory.
 *
 * IMPLEMENTATION DETAILS:
 *   - LRU eviction using linked list + hash map for O(1) operations
 *   - Thread-safe operations with single global latch
 *   - Lazy eviction: only flush dirty pages when evicting
 *   - Pin/unpin reference counting to prevent use-after-free
 *
 * KEY ALGORITHMS:
 *   1. fetchPage(): Cache hit O(1), cache miss O(1) + disk I/O
 *   2. findVictim(): O(n) worst case (scan for unpinned page)
 *   3. updateLRU(): O(1) using hash map + list iterators
 *
 * PERFORMANCE NOTES:
 *   - Buffer pool hit rate is critical (99% vs 90% = 10x difference)
 *   - Single latch can be bottleneck under high concurrency
 *   - Flush on eviction can cause latency spikes
 * ============================================================================
 */

#include "storage/buffer_pool.h"
#include "common/logger.h"
#include <stdexcept>

namespace minidb {

// ============================================================================
// CONSTRUCTOR - Initialize buffer pool with empty frames
// ============================================================================

/**
 * CONSTRUCTOR IMPLEMENTATION:
 *
 * Step 1: Validate disk_manager pointer
 *   - Critical dependency, cannot function without it
 *   - Fail fast with exception if null
 *
 * Step 2: Allocate page array
 *   - new Page[pool_size] allocates contiguous memory
 *   - Each Page is ~4KB + metadata
 *   - Memory usage: pool_size * ~4096 bytes
 *
 * Step 3: Initialize free list
 *   - All frames start as free (no pages loaded yet)
 *   - free_list_ = [0, 1, 2, ..., pool_size-1]
 *   - As pages loaded, frames removed from free_list_
 *
 * Step 4: Leave other structures empty
 *   - page_table_ empty (no pages mapped yet)
 *   - lru_list_ empty (no pages to track yet)
 *   - lru_map_ empty
 *
 * MEMORY LAYOUT:
 *   pages_[0]: [ Page object #0 (4KB + metadata) ]
 *   pages_[1]: [ Page object #1 (4KB + metadata) ]
 *   ...
 *   pages_[pool_size-1]: [ Page object #N ]
 */
BufferPoolManager::BufferPoolManager(size_t pool_size, DiskManager* disk_manager)
    : pool_size_(pool_size), disk_manager_(disk_manager) {

    // Step 1: Validate disk_manager pointer
    // WHY: Buffer pool cannot read/write pages without disk manager
    // Fail early with clear error message
    if (disk_manager == nullptr) {
        throw std::invalid_argument("DiskManager cannot be null");
    }

    // Step 2: Allocate contiguous array of Page objects
    // Each Page is initialized with default constructor:
    //   - page_id = INVALID_PAGE_ID
    //   - pin_count = 0
    //   - is_dirty = false
    //   - data initialized to zeros
    pages_ = new Page[pool_size_];

    // Step 3: Populate free list with all frame IDs
    // Initially, all frames are available (buffer pool is empty)
    // As fetchPage() is called, frames move from free_list_ to lru_list_
    for (size_t i = 0; i < pool_size_; i++) {
        free_list_.push_back(static_cast<frame_id_t>(i));
    }

    LOG_INFO("BufferPoolManager initialized with " +
             std::to_string(pool_size_) + " frames");
}

BufferPoolManager::~BufferPoolManager() {
    // Flush all dirty pages before destruction
    flushAllPages();
    delete[] pages_;
    LOG_INFO("BufferPoolManager destroyed");
}

Page* BufferPoolManager::fetchPage(page_id_t page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Check if page is already in buffer pool
    auto it = page_table_.find(page_id);
    if (it != page_table_.end()) {
        frame_id_t frame_id = it->second;
        Page* page = &pages_[frame_id];

        // Increment pin count
        page->incrementPinCount();

        // Update LRU
        updateLRU(frame_id);

        LOG_DEBUG("Fetched page " + std::to_string(page_id) +
                  " from frame " + std::to_string(frame_id) + " (cached)");

        return page;
    }

    // Page not in pool, need to fetch from disk
    frame_id_t frame_id;

    // Try to find a free frame first
    if (!free_list_.empty()) {
        frame_id = free_list_.front();
        free_list_.pop_front();
    } else {
        // No free frames, need to evict a page
        if (!findVictim(&frame_id)) {
            LOG_WARN("Failed to find victim frame for page " +
                     std::to_string(page_id));
            return nullptr;  // All pages are pinned
        }
    }

    Page* page = &pages_[frame_id];

    // If the frame was previously used, flush if dirty
    if (page->getPageId() != INVALID_PAGE_ID) {
        if (page->isDirty()) {
            disk_manager_->writePage(page->getPageId(), page);
        }
        // Remove old mapping from page table
        page_table_.erase(page->getPageId());
    }

    // Read new page from disk
    page->reset();
    page->setPageId(page_id);

    try {
        disk_manager_->readPage(page_id, page);
    } catch (const std::exception& e) {
        LOG_ERROR("Failed to read page " + std::to_string(page_id) +
                  " from disk: " + e.what());
        // Reset page and add frame back to free list
        page->reset();
        free_list_.push_back(frame_id);
        return nullptr;
    }

    // Update page table
    page_table_[page_id] = frame_id;

    // Pin the page
    page->incrementPinCount();

    // Add to LRU
    updateLRU(frame_id);

    LOG_DEBUG("Fetched page " + std::to_string(page_id) +
              " from disk into frame " + std::to_string(frame_id));

    return page;
}

bool BufferPoolManager::unpinPage(page_id_t page_id, bool is_dirty) {
    std::lock_guard<std::mutex> lock(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        LOG_WARN("Trying to unpin page " + std::to_string(page_id) +
                 " that is not in buffer pool");
        return false;
    }

    frame_id_t frame_id = it->second;
    Page* page = &pages_[frame_id];

    // Decrement pin count
    if (page->getPinCount() <= 0) {
        LOG_WARN("Trying to unpin page " + std::to_string(page_id) +
                 " with pin count already 0");
        return false;
    }

    page->decrementPinCount();

    // Set dirty flag if needed
    if (is_dirty) {
        page->setDirty(true);
    }

    LOG_DEBUG("Unpinned page " + std::to_string(page_id) +
              " (pin_count=" + std::to_string(page->getPinCount()) + ")");

    return true;
}

bool BufferPoolManager::flushPage(page_id_t page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return false;  // Page not in pool
    }

    frame_id_t frame_id = it->second;
    Page* page = &pages_[frame_id];

    // Write to disk
    disk_manager_->writePage(page_id, page);
    page->setDirty(false);

    LOG_DEBUG("Flushed page " + std::to_string(page_id) + " to disk");

    return true;
}

void BufferPoolManager::flushAllPages() {
    std::lock_guard<std::mutex> lock(latch_);

    for (const auto& entry : page_table_) {
        page_id_t page_id = entry.first;
        frame_id_t frame_id = entry.second;
        Page* page = &pages_[frame_id];

        if (page->isDirty()) {
            disk_manager_->writePage(page_id, page);
            page->setDirty(false);
        }
    }

    LOG_INFO("Flushed all pages to disk");
}

Page* BufferPoolManager::newPage(page_id_t* page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Allocate a new page ID from disk manager
    *page_id = disk_manager_->allocatePage();

    // Find a free frame
    frame_id_t frame_id;

    if (!free_list_.empty()) {
        frame_id = free_list_.front();
        free_list_.pop_front();
    } else {
        // No free frames, evict a page
        if (!findVictim(&frame_id)) {
            LOG_WARN("Failed to find victim frame for new page");
            return nullptr;
        }
    }

    Page* page = &pages_[frame_id];

    // If frame was previously used, flush if dirty
    if (page->getPageId() != INVALID_PAGE_ID) {
        if (page->isDirty()) {
            disk_manager_->writePage(page->getPageId(), page);
        }
        page_table_.erase(page->getPageId());
    }

    // Initialize new page
    page->reset();
    page->setPageId(*page_id);
    page->incrementPinCount();
    page->setDirty(true);  // New page is dirty

    // Update page table
    page_table_[*page_id] = frame_id;

    // Add to LRU
    updateLRU(frame_id);

    LOG_DEBUG("Created new page " + std::to_string(*page_id) +
              " in frame " + std::to_string(frame_id));

    return page;
}

bool BufferPoolManager::deletePage(page_id_t page_id) {
    std::lock_guard<std::mutex> lock(latch_);

    auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
        return true;  // Page not in pool, nothing to do
    }

    frame_id_t frame_id = it->second;
    Page* page = &pages_[frame_id];

    // Cannot delete a pinned page
    if (page->getPinCount() > 0) {
        LOG_WARN("Cannot delete pinned page " + std::to_string(page_id));
        return false;
    }

    // Remove from page table
    page_table_.erase(page_id);

    // Remove from LRU
    removeFromLRU(frame_id);

    // Reset page
    page->reset();

    // Add frame to free list
    free_list_.push_back(frame_id);

    // Deallocate on disk
    disk_manager_->deallocatePage(page_id);

    LOG_DEBUG("Deleted page " + std::to_string(page_id));

    return true;
}

bool BufferPoolManager::findVictim(frame_id_t* frame_id) {
    // Use LRU policy: evict the least recently used unpinned page
    for (auto it = lru_list_.begin(); it != lru_list_.end(); ++it) {
        frame_id_t candidate = *it;
        Page* page = &pages_[candidate];

        // Check if page is unpinned
        if (page->getPinCount() == 0) {
            *frame_id = candidate;

            // Remove from LRU list
            lru_list_.erase(it);
            lru_map_.erase(candidate);

            // Flush if dirty
            if (page->isDirty()) {
                disk_manager_->writePage(page->getPageId(), page);
                page->setDirty(false);
            }

            LOG_DEBUG("Found victim frame " + std::to_string(*frame_id) +
                      " (page " + std::to_string(page->getPageId()) + ")");

            return true;
        }
    }

    // All pages are pinned
    return false;
}

void BufferPoolManager::updateLRU(frame_id_t frame_id) {
    // Remove from current position if exists
    auto it = lru_map_.find(frame_id);
    if (it != lru_map_.end()) {
        lru_list_.erase(it->second);
    }

    // Add to end of list (most recently used)
    lru_list_.push_back(frame_id);
    lru_map_[frame_id] = --lru_list_.end();
}

void BufferPoolManager::removeFromLRU(frame_id_t frame_id) {
    auto it = lru_map_.find(frame_id);
    if (it != lru_map_.end()) {
        lru_list_.erase(it->second);
        lru_map_.erase(it);
    }
}

} // namespace minidb
