/*
 * ============================================================================
 * FILE: disk_manager.h
 * ============================================================================
 * PURPOSE:
 *   DiskManager handles all disk I/O operations - reading and writing pages
 *   to/from the database file. It's the bridge between in-memory pages and
 *   persistent storage.
 *
 * WHAT YOU'LL LEARN:
 *   - How databases organize files on disk (heap file organization)
 *   - Direct I/O operations (reading/writing at specific offsets)
 *   - Page allocation strategies (sequential vs bitmap)
 *   - Thread-safe file operations
 *   - File size management and expansion
 *
 * KEY CONCEPTS:
 *   1. Heap File Organization:
 *      - Simple sequential layout: [Page0][Page1][Page2]...
 *      - Page N at byte offset N * PAGE_SIZE
 *      - Direct access: O(1) to find any page
 *
 *   2. Page Allocation:
 *      - Sequential allocation: Always grow file at end
 *      - Simple but can waste space after deletes
 *      - Production DBs use free page bitmaps
 *
 *   3. Thread Safety:
 *      - Multiple threads may read/write concurrently
 *      - Mutex protects file operations
 *      - Atomic counters for page count tracking
 *
 *   4. File Expansion:
 *      - File grows on demand (not pre-allocated)
 *      - Expand when writing to new page
 *      - OS handles actual disk allocation
 *
 * DESIGN DECISIONS:
 *   - Heap file (not clustered): Simple, flexible, works for any index
 *   - Sequential allocation: Simple, fast, but can fragment
 *   - std::fstream: Portable, but could use OS-specific APIs for better performance
 *   - Mutex for whole file: Simple, but could be more granular (page-level locks)
 *
 * FILE LAYOUT ON DISK:
 *   Byte Offset    Content
 *   0              Page 0 (4KB)
 *   4096           Page 1 (4KB)
 *   8192           Page 2 (4KB)
 *   N * 4096       Page N (4KB)
 *
 * PERFORMANCE CHARACTERISTICS:
 *   - Random access: O(1) - seek to offset + read
 *   - Sequential scan: O(n) - read all pages
 *   - Allocation: O(1) - just increment counter
 *   - File size: Grows dynamically, no pre-allocation overhead
 *
 * COMPARISON WITH OTHER APPROACHES:
 *   - Heap File (ours): Simple, flexible, may fragment
 *   - Clustered File: Data stored in index order, faster range scans
 *   - Memory-Mapped: OS handles paging, complex but fast
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "storage/page.h"
#include <string>
#include <fstream>
#include <mutex>
#include <atomic>

namespace minidb {

// ============================================================================
// DISK MANAGER CLASS
// ============================================================================

/**
 * DiskManager - Handles all disk I/O for the database
 *
 * RESPONSIBILITIES:
 *   - Read pages from disk file
 *   - Write pages to disk file
 *   - Allocate new pages (expand file)
 *   - Track number of pages
 *   - Ensure thread-safe access
 *
 * FILE ORGANIZATION:
 *   Uses "heap file" organization - simplest approach:
 *
 *   ┌────────────┬────────────┬────────────┬─────┬────────────┐
 *   │  Page 0    │  Page 1    │  Page 2    │ ... │  Page N    │
 *   │  (4KB)     │  (4KB)     │  (4KB)     │     │  (4KB)     │
 *   └────────────┴────────────┴────────────┴─────┴────────────┘
 *   Offset: 0      4096         8192               N*4096
 *
 * WHY HEAP FILE?
 *   - Simple: Pages stored sequentially
 *   - Fast allocation: Just append to end
 *   - Direct access: Offset = page_id * PAGE_SIZE
 *   - Flexible: Works with any index structure
 *
 * ALTERNATIVES:
 *   - Sorted File: Pages in key order (slow updates)
 *   - Hashed File: Pages based on hash (fast lookup, no range scan)
 *   - Clustered: Data stored with index (B+ tree physical order)
 *
 * THREAD SAFETY:
 *   - Mutex protects all file operations
 *   - Multiple readers/writers coordinate via lock
 *   - Atomic variables for metadata (page count)
 *
 * USAGE PATTERN:
 *   DiskManager dm("database.db");
 *
 *   // Allocate new page
 *   page_id_t id = dm.allocatePage();  // Returns 0, 1, 2, ...
 *
 *   // Write page
 *   Page* page = ...;
 *   dm.writePage(id, page);
 *
 *   // Read page back
 *   dm.readPage(id, page);
 */
class DiskManager {
public:
    // ========================================================================
    // CONSTRUCTOR & DESTRUCTOR
    // ========================================================================

    /**
     * Constructor - Opens or creates database file
     *
     * STEPS:
     *   1. Create directory path if doesn't exist
     *   2. Open file in read/write binary mode
     *   3. If file doesn't exist, create it
     *   4. Determine current file size (number of pages)
     *   5. Initialize next_page_id for allocation
     *
     * @param db_file Path to database file (e.g., "./data/mydb.db")
     *
     * THROWS: std::runtime_error if file cannot be opened
     *
     * FILE CREATION:
     *   - If file doesn't exist: Creates empty file
     *   - If file exists: Opens and reads metadata
     *   - File size determines number of pages
     *
     * EXAMPLE:
     *   DiskManager dm("./data/mydb.db");
     *   // File created at ./data/mydb.db
     *   // Directory ./data/ created if needed
     */
    explicit DiskManager(const std::string& db_file);

    /**
     * Destructor - Closes database file
     *
     * CLEANUP:
     *   - Flush any pending writes
     *   - Close file handle
     *   - Release resources
     *
     * SAFETY: Ensures data written before shutdown
     */
    ~DiskManager();

    // Non-copyable - only one DiskManager should manage a file
    // (Prevents concurrent access issues and file corruption)
    DiskManager(const DiskManager&) = delete;
    DiskManager& operator=(const DiskManager&) = delete;

    // ========================================================================
    // PAGE I/O OPERATIONS
    // ========================================================================

    /**
     * Read a page from disk into memory
     *
     * ALGORITHM:
     *   1. Validate page_id is within bounds
     *   2. Calculate byte offset: page_id * PAGE_SIZE
     *   3. Seek to that offset in file
     *   4. Read PAGE_SIZE bytes into page buffer
     *   5. Verify page_id matches (sanity check)
     *
     * @param page_id Which page to read (0, 1, 2, ...)
     * @param page Buffer to read into (must be valid Page*)
     *
     * THROWS:
     *   - std::invalid_argument if page is nullptr
     *   - std::out_of_range if page_id >= num_pages
     *   - std::runtime_error if disk read fails
     *
     * PERFORMANCE:
     *   - Seek time: ~10ms (HDD), ~0.1ms (SSD)
     *   - Read time: ~0.5ms for 4KB
     *   - Total: ~10-11ms (HDD), ~0.6ms (SSD)
     *
     * THREAD SAFETY: Mutex-protected
     *
     * EXAMPLE:
     *   Page page;
     *   dm.readPage(5, &page);  // Read page 5 from disk
     *   // page now contains data from disk
     */
    void readPage(page_id_t page_id, Page* page);

    /**
     * Write a page from memory to disk
     *
     * ALGORITHM:
     *   1. Lock mutex for thread safety
     *   2. Ensure file large enough (expand if needed)
     *   3. Calculate byte offset: page_id * PAGE_SIZE
     *   4. Seek to that offset
     *   5. Write PAGE_SIZE bytes from page buffer
     *   6. Update num_pages if writing beyond current end
     *
     * @param page_id Where to write (0, 1, 2, ...)
     * @param page Data to write (must be valid Page*)
     *
     * THROWS:
     *   - std::invalid_argument if page is nullptr
     *   - std::runtime_error if disk write fails
     *
     * FILE EXPANSION:
     *   If page_id > current pages, file automatically grows.
     *   Example: Writing to page 100 in empty file creates 100-page file.
     *
     * DURABILITY:
     *   - Data written to OS buffer (fast)
     *   - Call flush() to force to physical disk
     *   - OS may delay actual write (write-back cache)
     *
     * PERFORMANCE:
     *   - Seek + write: ~11ms (HDD), ~0.6ms (SSD)
     *   - Buffered by OS, actual disk write may be delayed
     *
     * THREAD SAFETY: Mutex-protected
     *
     * EXAMPLE:
     *   Page page;
     *   // ... fill page with data ...
     *   dm.writePage(5, &page);  // Write to page 5
     *   dm.flush();  // Force to disk (optional)
     */
    void writePage(page_id_t page_id, const Page* page);

    // ========================================================================
    // PAGE ALLOCATION
    // ========================================================================

    /**
     * Allocate a new page at end of file
     *
     * ALGORITHM:
     *   - Simple sequential allocation
     *   - next_page_id starts at 0
     *   - Each allocation increments: 0, 1, 2, 3, ...
     *   - File grows as needed when page written
     *
     * @return New page ID
     *
     * THREAD SAFETY:
     *   Uses atomic fetch_add for lock-free allocation
     *   Multiple threads can allocate concurrently
     *
     * LIMITATIONS:
     *   - No reuse of deleted pages (simple but wasteful)
     *   - File only grows, never shrinks
     *   - Production DB would use free page bitmap
     *
     * PRODUCTION ALTERNATIVE:
     *   ```
     *   // Maintain free page list
     *   if (!free_pages.empty()) {
     *       return free_pages.pop();  // Reuse deleted page
     *   } else {
     *       return next_page_id++;     // Allocate new
     *   }
     *   ```
     *
     * PERFORMANCE: O(1) - just atomic increment
     *
     * EXAMPLE:
     *   page_id_t id1 = dm.allocatePage();  // Returns 0
     *   page_id_t id2 = dm.allocatePage();  // Returns 1
     *   page_id_t id3 = dm.allocatePage();  // Returns 2
     */
    page_id_t allocatePage();

    /**
     * Mark a page as free (simplified - just logs it)
     *
     * CURRENT IMPLEMENTATION:
     *   - Just logs the deallocation
     *   - Does NOT actually reuse the page
     *   - Page remains in file (wasted space)
     *
     * @param page_id Page to deallocate
     *
     * TODO FOR PRODUCTION:
     *   - Add to free page list/bitmap
     *   - Allow allocatePage() to reuse it
     *   - Eventually compact file (remove holes)
     *
     * WHY SIMPLIFIED?
     *   - Focus on core functionality first
     *   - Free list adds complexity
     *   - Easy to add later without changing interface
     */
    void deallocatePage(page_id_t page_id);

    // ========================================================================
    // METADATA & UTILITY
    // ========================================================================

    /**
     * Get total number of pages in file
     *
     * ATOMIC READ: Thread-safe without lock
     *
     * USAGE:
     *   - Buffer pool uses to validate page IDs
     *   - Statistics/monitoring
     *   - Backup/restore operations
     *
     * @return Number of 4KB pages in file
     *
     * NOTE: Includes both allocated and free pages
     */
    size_t getNumPages() const {
        return num_pages_.load();
    }

    /**
     * Get database file size in bytes
     *
     * CALCULATION: num_pages * PAGE_SIZE
     *
     * @return File size in bytes
     *
     * EXAMPLE:
     *   1000 pages * 4096 bytes/page = 4,096,000 bytes (~4MB)
     */
    size_t getFileSize() const {
        return num_pages_.load() * PAGE_SIZE;
    }

    /**
     * Force all buffered writes to physical disk
     *
     * OS BUFFERING:
     *   - write() operations go to OS buffer cache
     *   - OS decides when to write to physical disk
     *   - flush() forces immediate write
     *
     * WHEN TO CALL:
     *   - Before shutdown (ensures data persisted)
     *   - After critical writes (transaction commit)
     *   - Periodic checkpoints (every N seconds)
     *
     * PERFORMANCE:
     *   - Slow! Forces actual disk I/O
     *   - HDD: ~10ms per dirty page
     *   - SSD: ~1ms per dirty page
     *   - Use sparingly for performance
     *
     * DURABILITY:
     *   Without flush():
     *     - Data in OS buffer (volatile)
     *     - Lost on crash/power failure
     *
     *   With flush():
     *     - Data on physical disk (persistent)
     *     - Survives crash/power failure
     *
     * THREAD SAFETY: Mutex-protected
     */
    void flush();

    /**
     * Get the database file path
     *
     * USAGE:
     *   - Logging/debugging
     *   - Backup operations
     *   - Display to user
     *
     * @return File path as string
     */
    const std::string& getFileName() const {
        return file_name_;
    }

private:
    // ========================================================================
    // PRIVATE HELPER METHODS
    // ========================================================================

    /**
     * Calculate byte offset for a page ID
     *
     * FORMULA: offset = page_id * PAGE_SIZE
     *
     * EXAMPLES:
     *   Page 0: offset = 0 * 4096 = 0
     *   Page 1: offset = 1 * 4096 = 4096
     *   Page 5: offset = 5 * 4096 = 20480
     *
     * @param page_id The page ID
     * @return Byte offset in file
     *
     * INLINE: Tiny function, compiler will inline it
     */
    size_t getPageOffset(page_id_t page_id) const {
        return static_cast<size_t>(page_id) * PAGE_SIZE;
    }

    /**
     * Ensure file is large enough to hold page_id
     *
     * FILE EXPANSION:
     *   - If writing page 100 but file only has 50 pages
     *   - Expand file to 101 pages (0-100)
     *   - New space filled with zeros by OS
     *
     * IMPLEMENTATION:
     *   - Seek to (page_id + 1) * PAGE_SIZE - 1
     *   - Write a single byte
     *   - OS expands file to that size
     *
     * @param page_id Page we want to write
     *
     * CALLED BY: writePage() before writing
     */
    void ensureFileSize(page_id_t page_id);

    // ========================================================================
    // PRIVATE DATA MEMBERS
    // ========================================================================

    /**
     * Path to database file
     *
     * EXAMPLES:
     *   "./data/mydb.db"
     *   "/var/lib/minidb/production.db"
     *   "C:\\minidb\\data\\test.db"
     */
    std::string file_name_;

    /**
     * File stream for I/O operations
     *
     * MODE: std::ios::in | std::ios::out | std::ios::binary
     *   - in: Allow reading
     *   - out: Allow writing
     *   - binary: No text translations (crucial for binary data)
     *
     * WHY std::fstream?
     *   - Portable across platforms
     *   - Simple API
     *   - Buffered I/O
     *
     * ALTERNATIVES:
     *   - POSIX: open(), read(), write() (lower level, faster)
     *   - Windows: CreateFile(), ReadFile(), WriteFile()
     *   - mmap(): Memory-mapped I/O (complex but very fast)
     */
    std::fstream db_file_;

    /**
     * Number of pages currently in file
     *
     * ATOMIC: Thread-safe reads without lock
     *   - Multiple threads can read concurrently
     *   - Updated under mutex during writes
     *
     * DERIVED FROM: File size / PAGE_SIZE
     *
     * EXAMPLE:
     *   File size: 20,480 bytes
     *   Page size: 4,096 bytes
     *   num_pages: 20,480 / 4,096 = 5
     */
    std::atomic<size_t> num_pages_;

    /**
     * Next page ID to allocate
     *
     * ALLOCATION STRATEGY:
     *   - Start at 0
     *   - Increment on each allocation: 0, 1, 2, 3, ...
     *   - Never decreases (no page reuse in simple version)
     *
     * ATOMIC: Lock-free allocation
     *   - fetch_add() is atomic operation
     *   - Multiple threads can allocate concurrently
     *   - No mutex needed for allocation
     *
     * INITIALIZATION:
     *   - New file: next_page_id = 0
     *   - Existing file: next_page_id = file_size / PAGE_SIZE
     */
    std::atomic<page_id_t> next_page_id_;

    /**
     * Mutex for thread-safe file operations
     *
     * PROTECTS:
     *   - File seeks and reads/writes
     *   - File expansion
     *   - Flush operations
     *
     * WHY MUTABLE?
     *   - Allows locking in const methods (like readPage)
     *   - Logical const: Reading doesn't change data, but needs sync
     *
     * GRANULARITY:
     *   - Locks entire file (simple but may bottleneck)
     *   - Could be more granular (page-level locks) for better concurrency
     *
     * PERFORMANCE IMPACT:
     *   - Serializes all I/O operations
     *   - OK for moderate workloads
     *   - High concurrency needs finer-grained locking
     */
    mutable std::mutex mutex_;

    // Track allocated/free pages (simplified - in production use bitmap)
    // TODO: Implement free page list
    //   - std::vector<page_id_t> free_pages_;
    //   - Or bitmap: std::vector<bool> page_allocated_;
    //   - Allows page reuse after deletion
    //   - Reduces file size growth
};

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *   1. Heap file = simplest disk organization (sequential pages)
 *   2. Page offset = page_id * PAGE_SIZE (O(1) direct access)
 *   3. Sequential allocation = simple but no space reuse
 *   4. flush() needed for durability (force OS to write)
 *   5. Mutex for thread safety (serializes I/O)
 *
 * DESIGN PATTERNS:
 *   - Resource Acquisition: Constructor opens file, destructor closes
 *   - Mutex for Thread Safety: Coarse-grained locking
 *   - Atomic Counters: Lock-free metadata access
 *   - Sequential Allocation: Simple, predictable, no fragmentation tracking
 *
 * PERFORMANCE OPTIMIZATION OPPORTUNITIES:
 *   1. Free Page List: Reuse deleted pages
 *   2. Direct I/O: Bypass OS cache (pread/pwrite on POSIX)
 *   3. Async I/O: Don't block on writes (io_uring, libaio)
 *   4. Memory-Mapped Files: Let OS handle paging (mmap)
 *   5. Finer-Grained Locking: Page-level instead of file-level
 *
 * COMPARISON WITH OTHER DATABASES:
 *   PostgreSQL:
 *     - Heap file organization (same as us)
 *     - Free space map (bitmap of free space per page)
 *     - Visibility map (for vacuum optimization)
 *
 *   MySQL InnoDB:
 *     - Clustered index (data stored in B+ tree order)
 *     - Extent-based allocation (1MB extents, not single pages)
 *     - Doublewrite buffer (crash safety)
 *
 *   SQLite:
 *     - B-tree pages for everything (data + indexes)
 *     - Free page list in header
 *     - Truncate file when possible (reclaim space)
 *
 *   Our Choice:
 *     - Heap file: Simple, flexible, good starting point
 *     - Sequential allocation: Easy to implement and understand
 *     - Can optimize later without API changes
 *
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 *   - How do databases organize files? → Heap, sorted, hashed, clustered
 *   - What is a heap file? → Sequential pages, any order
 *   - How to find page on disk? → offset = page_id * PAGE_SIZE
 *   - Why need flush()? → Force OS buffer to disk for durability
 *   - How handle concurrent I/O? → Mutex for thread safety
 *   - How allocate pages? → Sequential (simple) or free list (production)
 *
 * FURTHER READING:
 *   - "Database System Concepts" Ch. 10.5 (File Organization)
 *   - PostgreSQL: src/backend/storage/smgr (Storage Manager)
 *   - "Operating Systems: Three Easy Pieces" Ch. 39 (Files)
 *   - Linux man pages: fstream, fseek, fread, fwrite
 * ============================================================================
 */
