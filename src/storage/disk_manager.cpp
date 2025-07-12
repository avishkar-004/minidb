/*
 * ============================================================================
 * FILE: disk_manager.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of DiskManager - handles all disk I/O operations for MiniDB.
 *   Manages database file lifecycle, page reads/writes, and file growth.
 *
 * IMPLEMENTATION HIGHLIGHTS:
 *   - Uses std::fstream for cross-platform file I/O
 *   - Binary mode for raw byte access (no text conversion)
 *   - Mutex-protected operations for thread safety
 *   - Automatic file expansion on demand
 *
 * FILE ORGANIZATION:
 *   1. Constructor/Destructor - File lifecycle management
 *   2. Read/Write Operations - Page I/O with error handling
 *   3. Page Allocation - Sequential allocation strategy
 *   4. Utility Functions - File expansion and flushing
 *
 * ERROR HANDLING STRATEGY:
 *   - Validate inputs (nullptr checks, range checks)
 *   - Log all errors before throwing exceptions
 *   - Use standard exception types (invalid_argument, out_of_range, runtime_error)
 *   - Ensure RAII: file always closed on exception
 *
 * THREAD SAFETY:
 *   - All public methods protected by mutex_
 *   - Atomic counters for page tracking
 *   - Single file handle shared across threads
 * ============================================================================
 */

#include "storage/disk_manager.h"
#include "common/logger.h"
#include <filesystem>
#include <stdexcept>

namespace minidb {

// ============================================================================
// CONSTRUCTOR - Initialize DiskManager and open database file
// ============================================================================

/**
 * CONSTRUCTOR ALGORITHM:
 *   1. Create parent directories if needed (e.g., /data/db.bin → create /data/)
 *   2. Try to open existing file in read/write mode
 *   3. If file doesn't exist, create it
 *   4. Calculate number of existing pages from file size
 *   5. Initialize allocation counter
 *
 * WHY THIS ORDER:
 *   - Directory creation first prevents "directory not found" errors
 *   - Try existing file first to preserve data
 *   - Create empty file only if needed
 *   - File size calculation determines recovery state
 */
DiskManager::DiskManager(const std::string& db_file)
    : file_name_(db_file), num_pages_(0), next_page_id_(0) {

    // Step 1: Create parent directories if they don't exist
    // Example: "data/mydb.bin" → ensure "data/" exists
    std::filesystem::path file_path(db_file);
    if (file_path.has_parent_path()) {
        // create_directories() is idempotent (safe to call if already exists)
        std::filesystem::create_directories(file_path.parent_path());
    }

    // Step 2: Try to open existing database file
    // ios::in  → read mode
    // ios::out → write mode
    // ios::binary → no text conversion (critical for binary data!)
    db_file_.open(db_file, std::ios::in | std::ios::out | std::ios::binary);

    // Step 3: If file doesn't exist, create it
    if (!db_file_.is_open()) {
        // Clear any error flags from failed open
        db_file_.clear();

        // Create new empty file (write mode only)
        db_file_.open(db_file, std::ios::out | std::ios::binary);
        db_file_.close();

        // Re-open in read/write mode for normal operation
        db_file_.open(db_file, std::ios::in | std::ios::out | std::ios::binary);
    }

    // Step 4: Final check - if still can't open, it's a fatal error
    if (!db_file_.is_open()) {
        LOG_ERROR("Failed to open database file: " + db_file);
        throw std::runtime_error("Failed to open database file: " + db_file);
    }

    // Step 5: Determine existing file size and calculate number of pages
    // WHY: Recovery scenario - if database crashed, file already has pages
    db_file_.seekg(0, std::ios::end);  // Seek to end of file
    size_t file_size = db_file_.tellg();  // Get current position = file size

    // Integer division: 16KB file / 4KB pages = 4 pages
    // Partial pages ignored (shouldn't happen, but safe)
    num_pages_.store(file_size / PAGE_SIZE);

    // Step 6: Set next allocation to first unused page ID
    // Example: 4 existing pages (0-3) → next allocation is page 4
    next_page_id_.store(static_cast<page_id_t>(num_pages_.load()));

    // Reset file position to beginning for first read/write
    db_file_.seekg(0, std::ios::beg);

    LOG_INFO("DiskManager initialized: " + db_file +
             " (pages: " + std::to_string(num_pages_.load()) + ")");
}

// ============================================================================
// DESTRUCTOR - Clean shutdown of DiskManager
// ============================================================================

/**
 * DESTRUCTOR RESPONSIBILITIES:
 *   1. Flush all buffered writes to disk (ensure durability)
 *   2. Close file handle cleanly
 *   3. Log shutdown for debugging
 *
 * WHY FLUSH IN DESTRUCTOR:
 *   - Ensures no data loss on normal shutdown
 *   - OS may buffer writes in kernel cache
 *   - flush() forces writes to physical disk
 *
 * RAII PRINCIPLE:
 *   - Resource Acquisition Is Initialization
 *   - Constructor opens file, destructor closes it
 *   - Guarantees cleanup even during exceptions
 */
DiskManager::~DiskManager() {
    if (db_file_.is_open()) {
        // Force all buffered writes to disk before closing
        // Critical for durability (D in ACID)
        flush();

        // Release file handle back to OS
        db_file_.close();
    }

    LOG_INFO("DiskManager closed: " + file_name_);
}

// ============================================================================
// READ PAGE - Load page from disk into memory
// ============================================================================

/**
 * READ PAGE ALGORITHM:
 *   1. Validate input pointer (nullptr check)
 *   2. Acquire mutex lock (thread safety)
 *   3. Validate page_id is within file bounds
 *   4. Calculate byte offset: page_id * PAGE_SIZE
 *   5. Seek to that position in file
 *   6. Read PAGE_SIZE bytes into page buffer
 *   7. Verify page ID matches (corruption detection)
 *
 * THREAD SAFETY:
 *   - std::lock_guard automatically locks/unlocks mutex
 *   - Only one thread can read/write file at a time
 *   - Prevents race conditions on file position
 *
 * ERROR HANDLING:
 *   - Invalid pointer → invalid_argument exception
 *   - Out of bounds → out_of_range exception
 *   - I/O failure → runtime_error exception
 */
void DiskManager::readPage(page_id_t page_id, Page* page) {
    // Step 1: Validate page pointer before doing anything
    // WHY: Prevents crash from nullptr dereference
    if (page == nullptr) {
        throw std::invalid_argument("Page pointer is null");
    }

    // Step 2: Acquire exclusive lock for file operations
    // RAII: lock_guard releases lock when it goes out of scope
    // Even if exception thrown, lock is released (exception safety)
    std::lock_guard<std::mutex> lock(mutex_);

    // Step 3: Validate page ID is within valid range
    // WHY: Can't read pages that don't exist in file yet
    // Example: If file has 10 pages (0-9), can't read page 15
    if (page_id >= num_pages_.load()) {
        LOG_ERROR("Invalid page ID: " + std::to_string(page_id));
        throw std::out_of_range("Page ID out of range");
    }

    // Step 4: Calculate byte offset in file
    // Example: page 5 → offset = 5 * 4096 = 20480 bytes
    size_t offset = getPageOffset(page_id);

    // Step 5: Move file read position to page start
    // seekg = "seek get" (for reading)
    // ios::beg = offset from beginning of file
    db_file_.seekg(offset, std::ios::beg);

    // Step 6: Read PAGE_SIZE bytes from disk into page buffer
    // getData() returns char* to page's internal 4KB buffer
    // This is a raw binary read (no parsing, no conversion)
    db_file_.read(page->getData(), PAGE_SIZE);

    // Step 7: Check if read operation failed
    // Reasons: disk error, file corruption, hardware failure
    if (db_file_.fail()) {
        LOG_ERROR("Failed to read page: " + std::to_string(page_id));
        throw std::runtime_error("Failed to read page from disk");
    }

    // Step 8: Sanity check - verify page ID stored in page header
    // WHY: Detects corruption, wrong file, or bugs
    // INVALID_PAGE_ID is OK (page might be freshly allocated)
    if (page->getPageId() != page_id && page->getPageId() != INVALID_PAGE_ID) {
        LOG_WARN("Page ID mismatch: expected " + std::to_string(page_id) +
                 ", got " + std::to_string(page->getPageId()));
        // Note: Just a warning, not fatal error
        // Production DB might want to throw here or attempt recovery
    }
}

// ============================================================================
// WRITE PAGE - Persist page from memory to disk
// ============================================================================

/**
 * WRITE PAGE ALGORITHM:
 *   1. Validate input pointer
 *   2. Acquire mutex lock
 *   3. Expand file if needed (writing beyond current size)
 *   4. Calculate byte offset
 *   5. Seek to position
 *   6. Write PAGE_SIZE bytes to disk
 *   7. Update page count if file grew
 *
 * FILE EXPANSION:
 *   - Can write to any page_id (not just sequential)
 *   - If page_id > current pages, file automatically grows
 *   - Example: Writing page 100 to empty file creates 100-page file
 *
 * DURABILITY CONSIDERATION:
 *   - write() puts data in OS buffer cache
 *   - NOT guaranteed on disk until flush() called
 *   - WAL (Write-Ahead Logging) handles crash recovery
 */
void DiskManager::writePage(page_id_t page_id, const Page* page) {
    // Step 1: Validate page pointer
    if (page == nullptr) {
        throw std::invalid_argument("Page pointer is null");
    }

    // Step 2: Acquire exclusive lock
    // Only one thread can write at a time (prevents corruption)
    std::lock_guard<std::mutex> lock(mutex_);

    // Step 3: Ensure file is large enough to hold this page
    // WHY: Can't write to page 100 if file only has 10 pages
    // ensureFileSize() expands file by seeking to new end and writing a byte
    ensureFileSize(page_id);

    // Step 4: Calculate byte offset in file
    // Example: page 7 → offset = 7 * 4096 = 28672 bytes
    size_t offset = getPageOffset(page_id);

    // Step 5: Move file write position to page start
    // seekp = "seek put" (for writing)
    // Note: Different from seekg (for reading)
    db_file_.seekp(offset, std::ios::beg);

    // Step 6: Write PAGE_SIZE bytes from page buffer to disk
    // getData() returns const char* to page's internal 4KB buffer
    // This is a raw binary write (no formatting, no conversion)
    db_file_.write(page->getData(), PAGE_SIZE);

    // Step 7: Check if write operation failed
    // Reasons: disk full, write-protected, hardware failure
    if (db_file_.fail()) {
        LOG_ERROR("Failed to write page: " + std::to_string(page_id));
        throw std::runtime_error("Failed to write page to disk");
    }

    // Step 8: Update page count if we wrote beyond previous end
    // Example: Had 10 pages, wrote page 15 → now have 16 pages
    // WHY: Later reads need to know valid range
    if (page_id >= num_pages_.load()) {
        num_pages_.store(page_id + 1);
    }
}

// ============================================================================
// ALLOCATE PAGE - Get a new page ID for use
// ============================================================================

/**
 * PAGE ALLOCATION STRATEGY:
 *
 * CURRENT IMPLEMENTATION: Sequential Allocation
 *   - Simple counter: 0, 1, 2, 3, ...
 *   - Pages never reused after deletion
 *   - File only grows, never shrinks
 *
 * ADVANTAGES:
 *   + Simple to implement (just atomic increment)
 *   + Fast: O(1) allocation
 *   + No complex data structures needed
 *
 * DISADVANTAGES:
 *   - Wastes space (deleted pages not reused)
 *   - File grows indefinitely
 *   - Not suitable for production
 *
 * PRODUCTION APPROACH:
 *   - Maintain free page bitmap/list
 *   - Reuse deallocated pages
 *   - Compact file periodically (VACUUM in PostgreSQL)
 *
 * ATOMICITY:
 *   - Uses fetch_add() for lock-free allocation
 *   - Multiple threads can allocate concurrently
 *   - No mutex needed (better performance)
 */
page_id_t DiskManager::allocatePage() {
    // Atomic increment and return previous value
    // Example: If counter is 5, returns 5 and updates to 6
    // Thread-safe: Multiple threads won't get same ID
    page_id_t new_page_id = next_page_id_.fetch_add(1);

    LOG_DEBUG("Allocated new page: " + std::to_string(new_page_id));

    return new_page_id;
}

// ============================================================================
// DEALLOCATE PAGE - Mark a page as free (not implemented yet)
// ============================================================================

/**
 * PAGE DEALLOCATION (NOT FULLY IMPLEMENTED):
 *
 * WHAT IT SHOULD DO:
 *   1. Mark page as free in bitmap/list
 *   2. Make it available for reuse
 *   3. Optionally zero out data (security)
 *
 * CURRENT STATE:
 *   - Just logs the deallocation
 *   - Page is NOT actually reused
 *   - Space is wasted
 *
 * TO IMPLEMENT:
 *   - Add std::vector<page_id_t> free_pages_
 *   - In allocatePage(): check free_pages_ first before incrementing
 *   - In deallocatePage(): add page_id to free_pages_
 *
 * PRODUCTION CONSIDERATIONS:
 *   - Free page bitmap (PostgreSQL FSM - Free Space Map)
 *   - Extent-based allocation (MySQL InnoDB)
 *   - Periodic VACUUM to reclaim space
 *   - Concurrent access to free list (needs locking)
 *
 * WHY NOT IMPLEMENTED:
 *   - Simplicity for educational purposes
 *   - Sequential allocation easier to understand
 *   - Focus on core concepts first
 */
void DiskManager::deallocatePage(page_id_t page_id) {
    // Currently just logs - doesn't actually reclaim space
    LOG_DEBUG("Deallocated page: " + std::to_string(page_id));

    // TODO: Implement proper free page management
    // std::lock_guard<std::mutex> lock(mutex_);
    // free_pages_.push_back(page_id);
}

// ============================================================================
// FLUSH - Force all buffered writes to physical disk
// ============================================================================

/**
 * FLUSH SEMANTICS:
 *
 * WHY FLUSH IS CRITICAL:
 *   - OS buffers writes in memory (page cache)
 *   - Program crash → buffered data lost
 *   - flush() forces write to physical disk
 *   - Essential for durability (D in ACID)
 *
 * WHEN TO FLUSH:
 *   1. Transaction commit (ensure committed data persists)
 *   2. Checkpoint (recovery optimization)
 *   3. Shutdown (clean exit)
 *   4. Critical data writes
 *
 * PERFORMANCE IMPACT:
 *   - Flush is EXPENSIVE (~10ms on HDD, ~1ms on SSD)
 *   - Blocks until physical write completes
 *   - Use sparingly (group writes when possible)
 *
 * LAYERS OF BUFFERING:
 *   1. C++ iostream buffer
 *   2. OS kernel page cache
 *   3. Disk controller cache
 *   4. Physical disk platters/cells
 *
 *   flush() → Clears layer 1 & 2
 *   fsync() → Would also clear layer 3 (more thorough, slower)
 *
 * COMPARISON WITH OTHER DATABASES:
 *   - PostgreSQL: Uses fsync() for WAL
 *   - MySQL InnoDB: Configurable (innodb_flush_method)
 *   - SQLite: PRAGMA synchronous settings
 */
void DiskManager::flush() {
    // Acquire lock to prevent concurrent file operations
    std::lock_guard<std::mutex> lock(mutex_);

    if (db_file_.is_open()) {
        // Force C++ stream buffer to OS
        // Then OS flushes to physical disk
        // This ensures durability
        db_file_.flush();

        LOG_DEBUG("Flushed disk manager");
    }
}

// ============================================================================
// ENSURE FILE SIZE - Expand file to accommodate a page
// ============================================================================

/**
 * FILE EXPANSION ALGORITHM:
 *
 * PROBLEM:
 *   - Want to write page N, but file only has M pages (N > M)
 *   - Can't write beyond file boundary
 *   - Need to expand file first
 *
 * SOLUTION:
 *   1. Calculate required file size: (page_id + 1) * PAGE_SIZE
 *   2. If file already large enough, do nothing
 *   3. Otherwise, seek to new end position
 *   4. Write at least 1 byte (forces OS to allocate space)
 *   5. Flush to ensure allocation persists
 *
 * WHY WRITE A BYTE:
 *   - Seeking alone doesn't allocate disk space
 *   - OS uses "sparse files" (holes in file)
 *   - Writing forces actual disk allocation
 *   - Ensures physical space available
 *
 * EXAMPLE:
 *   - File has 10 pages (0-9) = 40KB
 *   - Want to write page 15
 *   - Required size: 16 pages = 64KB
 *   - Seek to byte 65535 (64KB - 1)
 *   - Write one byte
 *   - File now 64KB
 *
 * PERFORMANCE NOTE:
 *   - File expansion is relatively expensive
 *   - Better to pre-allocate (fallocate on Linux)
 *   - Production DBs often pre-allocate chunks
 *
 * THREAD SAFETY:
 *   - Called only from writePage()
 *   - Already holding mutex lock
 *   - No additional locking needed
 */
void DiskManager::ensureFileSize(page_id_t page_id) {
    // Calculate how many pages we need
    // Example: page_id = 15 → need 16 pages total (0-15)
    size_t required_pages = page_id + 1;

    // Check if file is already large enough
    if (required_pages > num_pages_.load()) {
        // Calculate new file size in bytes
        // Example: 16 pages * 4096 = 65536 bytes
        size_t new_size = required_pages * PAGE_SIZE;

        // Seek to last byte of new size
        // -1 because we'll write one byte there
        // Example: Seek to byte 65535
        db_file_.seekp(new_size - 1, std::ios::beg);

        // Write a single byte to force file allocation
        // OS sees write beyond current end → expands file
        // Zero byte is safe (won't corrupt data)
        char zero = 0;
        db_file_.write(&zero, 1);

        // Flush to ensure expansion persists
        // Without this, crash could leave file unexpanded
        db_file_.flush();

        // Note: num_pages_ updated by writePage() after this returns
    }
}

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES - DiskManager Implementation
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *
 * 1. FILE I/O BASICS:
 *    - Binary mode essential for database files
 *    - Separate read (seekg) and write (seekp) positions
 *    - Buffering exists at multiple layers
 *
 * 2. THREAD SAFETY PATTERNS:
 *    - Mutex protects file operations (shared resource)
 *    - Atomic counters for allocation (lock-free)
 *    - RAII with lock_guard (exception safety)
 *
 * 3. ERROR HANDLING:
 *    - Validate inputs before operations
 *    - Check operation results (fail() method)
 *    - Log before throwing (debugging aid)
 *    - Use appropriate exception types
 *
 * 4. DURABILITY CONSIDERATIONS:
 *    - Write ≠ Persisted (OS buffering)
 *    - flush() necessary for durability
 *    - Trade-off: Performance vs Safety
 *    - WAL + Group commit optimization
 *
 * 5. FILE MANAGEMENT:
 *    - Sequential allocation simple but wasteful
 *    - Production needs free space management
 *    - File expansion on-demand vs pre-allocation
 *    - Consider using mmap() for performance
 *
 * ============================================================================
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 * ============================================================================
 *
 * Q1: Why do databases use fixed-size pages?
 * A: Simplifies memory management, matches OS page size for efficiency,
 *    enables simple offset calculation (page_id * PAGE_SIZE).
 *
 * Q2: What's the difference between write() and flush()?
 * A: write() puts data in buffer (fast, not durable), flush() forces
 *    to disk (slow, durable). Databases must flush at transaction commit.
 *
 * Q3: How do you make file I/O thread-safe?
 * A: Use mutex around all file operations (seek + read/write must be atomic),
 *    since file has shared state (current position).
 *
 * Q4: Why not just use mmap() instead of read()/write()?
 * A: mmap() can be faster (OS manages pages) but harder to control when
 *    data actually hits disk. Explicit I/O gives better durability control.
 *
 * Q5: How would you implement a free page list?
 * A: Option 1: Bitmap (1 bit per page, fast lookup)
 *    Option 2: Linked list (store next free page in freed page)
 *    Option 3: B+ tree (PostgreSQL FSM approach)
 *
 * ============================================================================
 * FURTHER READING:
 * ============================================================================
 *
 * 1. Books:
 *    - "Database Internals" by Alex Petrov (Ch 3: File Formats)
 *    - "Designing Data-Intensive Applications" by Martin Kleppmann
 *
 * 2. Source Code:
 *    - PostgreSQL: src/backend/storage/smgr/md.c (magnetic disk manager)
 *    - SQLite: pager.c (page cache implementation)
 *    - InnoDB: fil/fil0fil.cc (tablespace management)
 *
 * 3. Papers:
 *    - "The Design and Implementation of Modern Column-Oriented Database Systems"
 *    - "ARIES: A Transaction Recovery Method" (IBM Research)
 *
 * ============================================================================
 * REAL-WORLD OPTIMIZATIONS NOT IMPLEMENTED HERE:
 * ============================================================================
 *
 * 1. Direct I/O (O_DIRECT flag)
 *    - Bypass OS page cache
 *    - Database controls caching (buffer pool)
 *    - Avoids double buffering
 *
 * 2. Asynchronous I/O (io_uring, AIO)
 *    - Non-blocking reads/writes
 *    - Better throughput on modern SSDs
 *    - More complex to implement
 *
 * 3. Pre-allocation (fallocate, posix_fallocate)
 *    - Allocate file space upfront
 *    - Prevents fragmentation
 *    - Faster than on-demand expansion
 *
 * 4. Memory-mapped I/O (mmap)
 *    - OS manages paging in/out
 *    - Simpler code (no explicit read/write)
 *    - Less control over durability
 *
 * 5. Extent-based allocation
 *    - Allocate multiple pages at once
 *    - Reduces allocation overhead
 *    - Better sequential read performance
 *
 * ============================================================================
 */
