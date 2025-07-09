/*
 * ============================================================================
 * FILE: page.h
 * ============================================================================
 * PURPOSE:
 *   Defines the Page class - the fundamental unit of storage in MiniDB.
 *   Every piece of data in the database lives inside a page.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases organize data in fixed-size blocks (pages)
 *   - Page header metadata and its purpose
 *   - Pin/unpin reference counting for buffer pool
 *   - Dirty page tracking for write optimization
 *
 * KEY CONCEPTS:
 *   1. Page-Based Storage:
 *      - All data stored in fixed 4KB blocks (matches OS page size)
 *      - Simplifies memory management and I/O
 *      - Used by PostgreSQL, MySQL, SQLite, and most databases
 *
 *   2. Page Header (32 bytes):
 *      - Metadata at start of every page
 *      - Tracks page ID, type, free space, LSN (for crash recovery)
 *      - Only 32 bytes overhead per 4KB page (<1%)
 *
 *   3. Pin Count (Reference Counting):
 *      - How many threads are currently using this page
 *      - While pinned (count > 0), page CANNOT be evicted from buffer pool
 *      - Similar to std::shared_ptr reference counting
 *
 *   4. Dirty Flag:
 *      - Tracks if page was modified in memory
 *      - Dirty pages must be flushed to disk before eviction
 *      - Clean pages can be discarded (already match disk)
 *
 * DESIGN DECISIONS:
 *   - 4KB page size: Matches OS page size, efficient for mmap
 *   - Atomic pin_count and is_dirty: Thread-safe without mutex overhead
 *   - Non-copyable: Pages managed by buffer pool only
 *   - alignas(PAGE_SIZE): Ensures pages are properly aligned in memory
 *
 * USAGE FLOW:
 *   1. BufferPool calls fetchPage(42)
 *   2. Page pin_count incremented to 1
 *   3. User reads/writes page data
 *   4. User calls unpinPage(42, dirty=true if modified)
 *   5. Pin count decremented to 0
 *   6. Page now eligible for eviction (if buffer pool needs space)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <cstring>
#include <atomic>

namespace minidb {

// ============================================================================
// PAGE HEADER STRUCTURE
// ============================================================================

/**
 * PageHeader - Metadata stored at the beginning of every page
 *
 * MEMORY LAYOUT (32 bytes total):
 * ┌──────────────┬──────────┐
 * │ Field        │ Size     │
 * ├──────────────┼──────────┤
 * │ page_id      │ 4 bytes  │  Which page this is
 * │ lsn          │ 8 bytes  │  For crash recovery (WAL)
 * │ page_type    │ 1 byte   │  TABLE/INDEX_INTERNAL/INDEX_LEAF
 * │ padding      │ 1 byte   │  Alignment padding
 * │ num_records  │ 2 bytes  │  How many records stored
 * │ free_offset  │ 4 bytes  │  Where free space starts
 * │ free_size    │ 4 bytes  │  How much free space available
 * │ next_page_id │ 4 bytes  │  For linked lists of pages
 * │ prev_page_id │ 4 bytes  │  For doubly-linked lists
 * └──────────────┴──────────┘
 *
 * WHY 32 BYTES?
 *   - Power of 2 for alignment
 *   - Small overhead (<1% of 4KB page)
 *   - Contains all essential metadata
 */
struct PageHeader {
    page_id_t page_id;           // Unique identifier for this page
    lsn_t lsn;                   // Log Sequence Number (for WAL crash recovery)
    PageType page_type;          // What kind of data this page holds
    uint8_t padding1;            // Padding to maintain alignment
    uint16_t num_records;        // Number of records currently in page
    uint32_t free_space_offset;  // Byte offset where free space begins
    uint32_t free_space_size;    // Bytes of free space available
    page_id_t next_page_id;      // Next page in linked list (if applicable)
    page_id_t prev_page_id;      // Previous page in linked list (if applicable)

    /**
     * Default constructor - initializes page to empty state
     *
     * INITIAL STATE:
     *   - Invalid page ID (not yet assigned)
     *   - LSN = 0 (no log records yet)
     *   - Free space starts right after header
     *   - All 4064 bytes available (4096 - 32 header bytes)
     */
    PageHeader()
        : page_id(INVALID_PAGE_ID),
          lsn(0),
          page_type(PageType::INVALID),
          padding1(0),
          num_records(0),
          free_space_offset(sizeof(PageHeader)),  // Free space starts after header
          free_space_size(PAGE_SIZE - sizeof(PageHeader)),  // 4096 - 32 = 4064 bytes
          next_page_id(INVALID_PAGE_ID),
          prev_page_id(INVALID_PAGE_ID) {}
};

// Compile-time check: ensure header is exactly 32 bytes
// If this fails, struct packing is wrong or fields changed
static_assert(sizeof(PageHeader) == 32, "PageHeader size must be 32 bytes");

// ============================================================================
// PAGE CLASS
// ============================================================================

/**
 * Page - Represents a 4KB block of storage
 *
 * STRUCTURE:
 *   ┌─────────────────────────────────────────────┐
 *   │ PageHeader (32 bytes)                       │  ← Metadata
 *   ├─────────────────────────────────────────────┤
 *   │                                             │
 *   │ Data Area (4064 bytes)                      │  ← Actual data
 *   │                                             │
 *   │                                             │
 *   └─────────────────────────────────────────────┘
 *
 * THREAD SAFETY:
 *   - pin_count_ and is_dirty_ are atomic for lock-free operations
 *   - Multiple threads can safely increment/decrement pin count
 *   - BufferPoolManager coordinates higher-level locking
 *
 * MEMORY MANAGEMENT:
 *   - Non-copyable: Prevents accidental copying of 4KB blocks
 *   - Managed by BufferPoolManager: Controls lifetime
 *   - Aligned to PAGE_SIZE: Efficient for DMA and mmap
 */
class Page {
public:
    /**
     * Constructor - Initializes an empty page
     *
     * STEPS:
     *   1. Zero out all 4KB of memory
     *   2. Cast beginning of data_ to PageHeader*
     *   3. Use placement new to construct header in-place
     *   4. Initialize atomic counters to zero
     *
     * WHY PLACEMENT NEW?
     *   We want the header to live INSIDE data_[], not separately.
     *   Placement new constructs object at specified memory address.
     */
    Page() {
        resetMemory();                               // Step 1: Zero everything
        header_ = reinterpret_cast<PageHeader*>(data_);  // Step 2: Point to start
        new (header_) PageHeader();                  // Step 3: Construct in-place
        // Step 4: Atomic counters initialized to 0 by default
    }

    ~Page() = default;

    // Disable copy and move - pages should never be copied
    // Copying 4KB every time would be expensive and error-prone
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    // ========================================================================
    // DATA ACCESS
    // ========================================================================

    /**
     * Get raw pointer to entire page (header + data)
     *
     * USE CASES:
     *   - DiskManager reading/writing entire page from/to disk
     *   - Low-level debugging
     *
     * CAUTION: Returns pointer to internal data, use carefully!
     */
    char* getData() { return data_; }
    const char* getData() const { return data_; }

    /**
     * Get pointer to page header
     *
     * USE CASES:
     *   - Reading/updating metadata
     *   - Checking page type before parsing
     */
    PageHeader* getHeader() { return header_; }
    const PageHeader* getHeader() const { return header_; }

    // ========================================================================
    // PAGE IDENTITY
    // ========================================================================

    /**
     * Get the unique ID of this page
     *
     * Page IDs are assigned by DiskManager when page is allocated.
     * Page ID directly corresponds to position in database file:
     *   - Page 0 at offset 0
     *   - Page 1 at offset 4096
     *   - Page N at offset N * 4096
     */
    page_id_t getPageId() const { return header_->page_id; }

    /**
     * Set the page ID (called by BufferPoolManager/DiskManager)
     *
     * Only called when:
     *   - Page first allocated
     *   - Page loaded from disk into buffer pool
     */
    void setPageId(page_id_t page_id) { header_->page_id = page_id; }

    // ========================================================================
    // WRITE-AHEAD LOG (WAL) SUPPORT
    // ========================================================================

    /**
     * Get Log Sequence Number - position in WAL
     *
     * LSN is used for crash recovery (ARIES algorithm):
     *   - Every update gets an LSN
     *   - Page LSN = LSN of last update to this page
     *   - During recovery, only redo updates with LSN > page LSN
     *
     * EXAMPLE:
     *   Page LSN = 100 means "page reflects all log records up to LSN 100"
     */
    lsn_t getLSN() const { return header_->lsn; }

    /**
     * Update LSN after writing to page
     *
     * Called by TransactionManager whenever page is modified.
     * Ensures we know which log records have been applied to this page.
     */
    void setLSN(lsn_t lsn) { header_->lsn = lsn; }

    // ========================================================================
    // PAGE TYPE
    // ========================================================================

    /**
     * Get what kind of data this page contains
     *
     * PAGE TYPES:
     *   - TABLE_PAGE: Heap file of records
     *   - INDEX_INTERNAL_PAGE: B+ Tree internal node
     *   - INDEX_LEAF_PAGE: B+ Tree leaf node
     *   - HEADER_PAGE: Database metadata
     *
     * WHY NEEDED?
     *   Different page types have different layouts.
     *   Must know type before parsing data area.
     */
    PageType getPageType() const { return header_->page_type; }

    /**
     * Set page type (when first initializing page)
     */
    void setPageType(PageType type) { header_->page_type = type; }

    // ========================================================================
    // PIN COUNT (REFERENCE COUNTING)
    // ========================================================================

    /**
     * Get current pin count
     *
     * PIN COUNT MEANING:
     *   - 0: No one using page, can be evicted
     *   - 1: One thread using page
     *   - N: N threads using page
     *
     * ATOMIC OPERATION: Thread-safe to call from multiple threads
     */
    int getPinCount() const { return pin_count_.load(); }

    /**
     * Increment pin count (called when someone starts using page)
     *
     * WHEN CALLED:
     *   - BufferPoolManager::fetchPage() increments
     *   - User must later call unpinPage() to decrement
     *
     * ATOMICITY: Uses std::atomic::operator++ for thread-safety
     */
    void incrementPinCount() { pin_count_++; }

    /**
     * Decrement pin count (called when done using page)
     *
     * SAFETY CHECK: Won't decrement below 0
     * If already 0, something went wrong (unpinned too many times)
     *
     * ATOMICITY: Thread-safe decrement
     */
    void decrementPinCount() {
        int count = pin_count_.load();
        if (count > 0) {
            pin_count_--;
        }
        // If count was already 0, we have a bug elsewhere
        // (unpinPage called without corresponding fetchPage)
    }

    // ========================================================================
    // DIRTY FLAG (WRITE TRACKING)
    // ========================================================================

    /**
     * Check if page has been modified
     *
     * DIRTY = TRUE:
     *   - Page modified in memory
     *   - Differs from disk version
     *   - MUST write to disk before eviction
     *
     * DIRTY = FALSE:
     *   - Page matches disk
     *   - Can be evicted without writing
     *   - Saves expensive I/O operation
     *
     * PERFORMANCE IMPACT:
     *   - Write-heavy workload: Most pages dirty
     *   - Read-heavy workload: Most pages clean
     */
    bool isDirty() const { return is_dirty_.load(); }

    /**
     * Mark page as dirty or clean
     *
     * WHEN SET TO DIRTY:
     *   - After any write operation (insert, update, delete)
     *   - User calls unpinPage(page_id, is_dirty=true)
     *
     * WHEN SET TO CLEAN:
     *   - After flushing page to disk
     *   - BufferPoolManager calls setDirty(false) after write
     *
     * ATOMICITY: Thread-safe flag update
     */
    void setDirty(bool dirty) { is_dirty_.store(dirty); }

    // ========================================================================
    // FREE SPACE MANAGEMENT
    // ========================================================================

    /**
     * Get byte offset where free space begins
     *
     * Free space is the gap between used data and end of page.
     * As records added, free_space_offset increases.
     */
    uint32_t getFreeSpaceOffset() const { return header_->free_space_offset; }
    void setFreeSpaceOffset(uint32_t offset) { header_->free_space_offset = offset; }

    /**
     * Get number of free bytes available
     *
     * RELATIONSHIP:
     *   free_space_size = PAGE_SIZE - free_space_offset
     *
     * As we add data:
     *   - free_space_offset increases
     *   - free_space_size decreases
     */
    uint32_t getFreeSpaceSize() const { return header_->free_space_size; }
    void setFreeSpaceSize(uint32_t size) { header_->free_space_size = size; }

    /**
     * Check if page has enough free space for new data
     *
     * USAGE:
     *   if (page->hasFreeSpace(record_size)) {
     *       // Insert record
     *   } else {
     *       // Page full, need new page or compaction
     *   }
     *
     * @param required_size Number of bytes needed
     * @return true if enough space available
     */
    bool hasFreeSpace(uint32_t required_size) const {
        return header_->free_space_size >= required_size;
    }

    // ========================================================================
    // RECORD COUNT
    // ========================================================================

    /**
     * Get number of records/entries in this page
     *
     * Meaning depends on page type:
     *   - TABLE_PAGE: Number of tuples
     *   - INDEX_INTERNAL: Number of keys
     *   - INDEX_LEAF: Number of key-value pairs
     */
    uint16_t getNumRecords() const { return header_->num_records; }
    void setNumRecords(uint16_t count) { header_->num_records = count; }

    /**
     * Increment record count (when inserting)
     */
    void incrementNumRecords() { header_->num_records++; }

    /**
     * Decrement record count (when deleting)
     * Safety check: won't go below 0
     */
    void decrementNumRecords() {
        if (header_->num_records > 0) {
            header_->num_records--;
        }
    }

    // ========================================================================
    // PAGE LINKING (FOR SEQUENTIAL SCANS)
    // ========================================================================

    /**
     * Get next page in linked list
     *
     * USAGE:
     *   - B+ Tree leaf pages linked for range scans
     *   - Table pages linked for full table scans
     *   - INVALID_PAGE_ID if no next page (end of list)
     */
    page_id_t getNextPageId() const { return header_->next_page_id; }
    void setNextPageId(page_id_t page_id) { header_->next_page_id = page_id; }

    /**
     * Get previous page in doubly-linked list
     *
     * Allows bidirectional traversal (rarely needed)
     */
    page_id_t getPrevPageId() const { return header_->prev_page_id; }
    void setPrevPageId(page_id_t page_id) { header_->prev_page_id = page_id; }

    // ========================================================================
    // PAGE RESET
    // ========================================================================

    /**
     * Reset page to initial empty state
     *
     * WHEN CALLED:
     *   - When reusing page for different purpose
     *   - When page evicted and reassigned
     *
     * STEPS:
     *   1. Zero all 4KB of memory
     *   2. Reinitialize header with defaults
     *   3. Reset pin count to 0
     *   4. Mark as clean (not dirty)
     */
    void reset() {
        resetMemory();                  // Zero everything
        new (header_) PageHeader();     // Reconstruct header
        pin_count_.store(0);            // No one using it
        is_dirty_.store(false);         // Matches disk (all zeros)
    }

    // ========================================================================
    // DATA AREA ACCESS
    // ========================================================================

    /**
     * Get pointer to usable data area (after header)
     *
     * DATA AREA SIZE: 4096 - 32 = 4064 bytes
     *
     * USAGE:
     *   char* data = page->getDataArea();
     *   // Store records, B+ tree nodes, etc. in data
     *
     * LAYOUT:
     *   ┌──────────────┐
     *   │ PageHeader   │ ← 32 bytes, accessed via header_
     *   ├──────────────┤
     *   │ Data Area    │ ← 4064 bytes, accessed via getDataArea()
     *   │              │
     *   └──────────────┘
     */
    char* getDataArea() {
        return data_ + sizeof(PageHeader);
    }

    const char* getDataArea() const {
        return data_ + sizeof(PageHeader);
    }

    /**
     * Get maximum usable data size
     *
     * COMPILE-TIME CONSTANT: Can be used in array sizes, etc.
     *
     * CALCULATION: PAGE_SIZE (4096) - sizeof(PageHeader) (32) = 4064
     */
    static constexpr size_t getMaxDataSize() {
        return PAGE_SIZE - sizeof(PageHeader);
    }

private:
    // ========================================================================
    // PRIVATE HELPERS
    // ========================================================================

    /**
     * Zero out all page memory
     *
     * WHY ZERO?
     *   - Security: Don't leak old data
     *   - Debugging: Uninitialized memory bugs easier to spot
     *   - Consistency: Known initial state
     */
    void resetMemory() {
        std::memset(data_, 0, PAGE_SIZE);
    }

    // ========================================================================
    // PRIVATE DATA MEMBERS
    // ========================================================================

    /**
     * The actual 4KB page storage
     *
     * alignas(PAGE_SIZE): Ensures page aligned to 4KB boundary
     *   - Required for efficient DMA (Direct Memory Access)
     *   - Optimal for memory-mapped files (mmap)
     *   - Some hardware requires aligned addresses
     */
    alignas(PAGE_SIZE) char data_[PAGE_SIZE];

    /**
     * Pointer to header at beginning of data_
     *
     * WHY POINTER?
     *   - Convenient access to header without casting every time
     *   - Points to same memory as data_[0..31]
     */
    PageHeader* header_;

    // ========================================================================
    // BUFFER POOL METADATA (NOT STORED ON DISK)
    // ========================================================================

    /**
     * Reference count - how many threads using this page
     *
     * ATOMIC: Multiple threads can increment/decrement concurrently
     *
     * INVARIANT: While pin_count_ > 0, page cannot be evicted
     *
     * ANALOGY: Like std::shared_ptr reference count
     */
    std::atomic<int> pin_count_{0};

    /**
     * Dirty flag - has page been modified?
     *
     * ATOMIC: Thread-safe flag
     *
     * TRUE: Page must be written to disk before eviction
     * FALSE: Page matches disk, can be evicted cheaply
     *
     * PERFORMANCE IMPACT:
     *   - Dirty page eviction: ~10ms (disk write)
     *   - Clean page eviction: ~0.01ms (just discard)
     */
    std::atomic<bool> is_dirty_{false};
};

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *   1. Pages are the fundamental storage unit (4KB blocks)
 *   2. Pin counting prevents eviction of in-use pages
 *   3. Dirty tracking optimizes disk I/O
 *   4. Atomic operations enable thread-safe reference counting
 *   5. Page alignment improves hardware performance
 *
 * DESIGN PATTERNS USED:
 *   - Reference Counting: pin_count_ like shared_ptr
 *   - Dirty Bit: Common in OS page cache, CPU cache
 *   - Fixed-Size Blocks: Simplifies allocation/deallocation
 *   - Header + Data: Metadata separate from payload
 *
 * PERFORMANCE CONSIDERATIONS:
 *   - Page size (4KB) matches OS page size → efficient mmap
 *   - Atomic operations avoid mutex overhead for pin/dirty
 *   - Dirty tracking avoids unnecessary disk writes
 *   - Alignment enables DMA and optimized memory operations
 *
 * COMPARISON WITH OTHER DATABASES:
 *   - PostgreSQL: 8KB pages (larger records, more overhead)
 *   - MySQL InnoDB: 16KB pages (even larger, fewer I/Os)
 *   - SQLite: Variable 1KB-64KB (flexible but more complex)
 *   - Our choice: 4KB (simple, efficient, matches OS)
 *
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 *   - What is a page in a database? → Fixed-size storage unit
 *   - Why use fixed-size pages? → Simpler allocation, matches OS
 *   - What is pin/unpin? → Reference counting for buffer pool
 *   - What is a dirty page? → Modified in memory, needs disk write
 *   - Why align pages? → Hardware efficiency (DMA, mmap)
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 10.4 (Buffer Management)
 *   - PostgreSQL src/include/storage/buf.h (Similar design)
 *   - "Operating Systems: Three Easy Pieces" (Page cache chapter)
 * ============================================================================
 */
