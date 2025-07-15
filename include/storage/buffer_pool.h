/*
 * ============================================================================
 * FILE: buffer_pool.h
 * ============================================================================
 * PURPOSE:
 *   BufferPoolManager - The heart of database performance. Manages a cache
 *   of pages in memory, minimizing expensive disk I/O operations.
 *
 * WHAT YOU'LL LEARN:
 *   - Buffer pool architecture (used by every major database)
 *   - LRU (Least Recently Used) eviction policy
 *   - Page table and frame management
 *   - Cache hit vs cache miss performance
 *   - Thread-safe concurrent access to shared cache
 *
 * KEY CONCEPTS:
 *
 * 1. BUFFER POOL BASICS:
 *    - Fixed-size cache of pages in RAM (e.g., 128MB, 1GB, 10GB)
 *    - Much faster than disk: ~100ns (RAM) vs ~10ms (HDD) = 100,000x faster
 *    - Every database read/write goes through buffer pool
 *
 * 2. FRAMES vs PAGES:
 *    - Frame: A slot in buffer pool (physical location in RAM)
 *    - Page: A logical unit of data (identified by page_id)
 *    - Analogy: Frames are parking spaces, pages are cars
 *    - Same frame can hold different pages over time
 *
 * 3. PAGE TABLE:
 *    - Maps page_id → frame_id
 *    - Example: page_id=42 is in frame_id=7
 *    - O(1) lookup to check if page is cached
 *    - Similar to OS virtual memory page table
 *
 * 4. LRU EVICTION POLICY:
 *    - When buffer pool is full, need to evict a page
 *    - LRU = evict Least Recently Used page
 *    - Assumption: Recently used pages likely to be used again (temporal locality)
 *    - Alternatives: Clock, 2Q, ARC (more complex but sometimes better)
 *
 * 5. FREE LIST:
 *    - Tracks unused frames (buffer pool not yet full)
 *    - Example: 100 frame buffer, only 30 used → 70 in free list
 *    - Fast allocation: O(1) pop from list
 *    - Once exhausted, must use eviction
 *
 * 6. PIN COUNT:
 *    - How many threads are currently using a page
 *    - Pinned page (count > 0) cannot be evicted
 *    - Must unpin when done (like releasing a lock)
 *    - Prevents data corruption from evicting in-use page
 *
 * ARCHITECTURE DIAGRAM:
 *
 *   User Request (page_id=42)
 *          |
 *          v
 *    [Page Table Lookup]
 *      page_id → frame_id
 *          |
 *     Hit? /  \ Miss?
 *         /    \
 *        v      v
 *   Return   [Find Victim Frame]
 *   frame     - Check free list
 *             - Or evict via LRU
 *             - Read from disk
 *             - Update page table
 *
 * PERFORMANCE CHARACTERISTICS:
 *   - Cache Hit:  O(1) - just hash table lookup + memory access
 *   - Cache Miss: O(log n) for LRU + O(1) disk I/O latency (~10ms)
 *   - Hit Rate is CRITICAL: 99% hit rate = 100x faster than 90% hit rate
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY LRU OVER OTHER POLICIES?
 *    - Simple to implement (just a linked list + hash map)
 *    - Good performance for most workloads
 *    - Easy to reason about
 *    - PostgreSQL and MySQL use variants of LRU
 *
 * 2. WHY UNORDERED_MAP FOR PAGE TABLE?
 *    - O(1) average lookup (critical hot path)
 *    - Page IDs not sequential (deleted pages leave gaps)
 *    - Don't need ordering (vs std::map)
 *
 * 3. WHY STD::LIST FOR LRU?
 *    - Need O(1) insertion at both ends
 *    - Need O(1) removal from middle (with iterator)
 *    - std::vector would be O(n) for removal
 *    - std::deque doesn't support efficient removal from middle
 *
 * 4. WHY SEPARATE FREE_LIST AND LRU_LIST?
 *    - Free frames never evicted (always available)
 *    - Only occupied frames participate in LRU
 *    - Clear separation of allocation vs eviction
 *
 * THREAD SAFETY:
 *   - Single global latch protects all data structures
 *   - Simple but can become bottleneck (lock contention)
 *   - Production DBs use more sophisticated locking:
 *     + Per-page latches
 *     + Lock-free hash tables
 *     + Partitioned buffer pools
 *
 * COMPARISON WITH OTHER DATABASES:
 *   - PostgreSQL: Buffer pool with Clock-Sweep (variant of LRU)
 *   - MySQL InnoDB: Buffer pool with LRU + midpoint insertion
 *   - SQLite: Page cache with custom eviction
 *   - MongoDB: WiredTiger engine with eviction threads
 *
 * REAL-WORLD USAGE PATTERN:
 *   1. fetchPage(page_id) - get page, increment pin
 *   2. Read/modify page data
 *   3. unpinPage(page_id, is_dirty) - decrement pin, mark dirty if modified
 *   4. (Later) Page evicted when pin count = 0 and chosen by LRU
 *   5. (If dirty) Write back to disk before eviction
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "storage/page.h"
#include "storage/disk_manager.h"
#include <unordered_map>
#include <list>
#include <mutex>
#include <memory>

namespace minidb {

// ============================================================================
// BUFFER POOL MANAGER CLASS
// ============================================================================

/**
 * BufferPoolManager - In-memory cache of database pages with LRU eviction
 *
 * RESPONSIBILITIES:
 *   - Fetch pages from disk into memory (cache misses)
 *   - Return cached pages without disk I/O (cache hits)
 *   - Evict pages when buffer pool is full (LRU policy)
 *   - Track which pages are in use (pin counts)
 *   - Write dirty pages back to disk
 *
 * INVARIANTS (Must always be true):
 *   1. pool_size_ = number of frames (constant)
 *   2. free_list_.size() + lru_list_.size() = pool_size_
 *   3. page_table_.size() = lru_list_.size()
 *   4. Every frame either in free_list_ OR lru_list_, never both
 *   5. Pinned pages (pin > 0) can be in lru_list_ but won't be evicted
 *
 * EXAMPLE USAGE:
 *   BufferPoolManager bpm(100, disk_manager);  // 100-page buffer
 *   Page* page = bpm.fetchPage(42);            // Get page 42
 *   // ... read/write page->getData() ...
 *   bpm.unpinPage(42, true);                   // Done, mark dirty
 */
class BufferPoolManager {
public:
    // ========================================================================
    // LIFECYCLE MANAGEMENT
    // ========================================================================

    /**
     * Construct a buffer pool manager
     *
     * INITIALIZATION:
     *   1. Allocate array of pool_size Page objects (frames)
     *   2. Initialize page table (empty initially)
     *   3. Populate free list with all frame IDs (0, 1, 2, ..., pool_size-1)
     *   4. LRU list starts empty (no pages loaded yet)
     *
     * @param pool_size Number of frames in buffer pool (e.g., 128, 1024, 10000)
     * @param disk_manager Pointer to disk manager for reading/writing pages
     *
     * MEMORY USAGE:
     *   - pool_size * PAGE_SIZE bytes for page data
     *   - Example: 1000 pages * 4KB = 4MB of RAM
     *   - Plus overhead for metadata (page table, lists)
     *
     * SIZING CONSIDERATIONS:
     *   - Larger pool = better hit rate but more memory
     *   - Rule of thumb: 25-50% of available RAM
     *   - Production DBs: Can be 100s of GB
     *
     * TIME COMPLEXITY: O(pool_size) for initialization
     */
    BufferPoolManager(size_t pool_size, DiskManager* disk_manager);

    /**
     * Destructor - flush all dirty pages and cleanup
     *
     * CLEANUP ORDER:
     *   1. Flush all dirty pages to disk (ensure durability)
     *   2. Delete page array (free memory)
     *   3. Destroy data structures (page table, lists)
     *
     * WHY FLUSH IN DESTRUCTOR:
     *   - Prevents data loss on shutdown
     *   - Dirty pages must be persisted
     *   - RAII principle (Resource Acquisition Is Initialization)
     *
     * NOTE: In production, shutdown may be complex:
     *   - Wait for in-flight transactions
     *   - Write checkpoint record
     *   - Verify all pages flushed
     */
    ~BufferPoolManager();

    // Disable copy and move - buffer pool is a singleton-like resource
    // WHY: Copying buffer pool would duplicate large memory allocation
    //      and lead to unclear ownership of dirty pages
    BufferPoolManager(const BufferPoolManager&) = delete;
    BufferPoolManager& operator=(const BufferPoolManager&) = delete;

    // ========================================================================
    // PAGE ACCESS OPERATIONS
    // ========================================================================

    /**
     * Fetch a page from buffer pool (cache hit) or disk (cache miss)
     *
     * ALGORITHM:
     *   1. Check page table: is page_id already in buffer pool?
     *   2. YES (CACHE HIT):
     *      a. Get frame_id from page table
     *      b. Increment pin count (mark as in-use)
     *      c. Update LRU (move to most recently used)
     *      d. Return pointer to page
     *   3. NO (CACHE MISS):
     *      a. Find victim frame (from free list or LRU eviction)
     *      b. If victim is dirty, write it back to disk first
     *      c. Read requested page from disk into victim frame
     *      d. Update page table: page_id → victim_frame_id
     *      e. Set pin count = 1
     *      f. Add to LRU list
     *      g. Return pointer to page
     *
     * @param page_id Which page to fetch (logical identifier)
     * @return Pointer to page in buffer pool, nullptr if all frames pinned
     *
     * CALLER RESPONSIBILITIES:
     *   - MUST call unpinPage() when done
     *   - Failure to unpin causes memory leak (page stuck in buffer)
     *   - Pattern: RAII wrapper recommended (like std::lock_guard)
     *
     * PERFORMANCE:
     *   - Cache hit:  ~100ns (hash lookup + memory access)
     *   - Cache miss: ~10ms (includes disk I/O)
     *   - 100,000x difference! Hit rate is everything.
     *
     * EXAMPLE:
     *   Page* page = bpm->fetchPage(42);
     *   if (page == nullptr) { /* all frames pinned */ }
     *   // ... use page->getData() ...
     *   bpm->unpinPage(42, false);  // done, not modified
     *
     * THREAD SAFETY: Mutex-protected
     * TIME COMPLEXITY:
     *   - Hit: O(1) average
     *   - Miss: O(1) average + O(disk latency)
     */
    Page* fetchPage(page_id_t page_id);

    /**
     * Unpin a page - signal that we're done using it
     *
     * ALGORITHM:
     *   1. Look up page_id in page table
     *   2. If not found, return false (page not in buffer pool)
     *   3. Decrement pin count
     *   4. If is_dirty=true, mark page as dirty
     *   5. Return true
     *
     * @param page_id Which page to unpin
     * @param is_dirty True if page was modified, false if only read
     *
     * @return True if successful, false if page not in buffer pool
     *
     * WHY IS_DIRTY PARAMETER:
     *   - Modified pages must be written back to disk before eviction
     *   - Read-only pages can be discarded (already match disk)
     *   - Optimization: Avoid unnecessary disk writes
     *
     * PIN COUNT SEMANTICS:
     *   - Pin count = 0: Page can be evicted (no one using it)
     *   - Pin count > 0: Page is in use, cannot be evicted
     *   - Must balance every fetchPage() with unpinPage()
     *
     * COMMON BUGS:
     *   - Forgetting to unpin → memory leak (page stuck forever)
     *   - Unpinning twice → pin count goes negative (crash!)
     *   - Wrong is_dirty flag → data loss or wasted disk writes
     *
     * EXAMPLE:
     *   Page* page = bpm->fetchPage(10);  // pin_count: 0 → 1
     *   page->getData()[0] = 'X';         // modify data
     *   bpm->unpinPage(10, true);         // pin_count: 1 → 0, mark dirty
     *
     * THREAD SAFETY: Mutex-protected
     * TIME COMPLEXITY: O(1) average (hash table lookup)
     */
    bool unpinPage(page_id_t page_id, bool is_dirty);

    // ========================================================================
    // PERSISTENCE OPERATIONS
    // ========================================================================

    /**
     * Flush a specific page to disk (force write)
     *
     * ALGORITHM:
     *   1. Look up page_id in page table
     *   2. If not found, return false (not in buffer pool)
     *   3. Get frame_id and page pointer
     *   4. Call disk_manager->writePage(page_id, page)
     *   5. Mark page as clean (no longer dirty)
     *   6. Return true
     *
     * @param page_id Which page to flush
     * @return True if flushed, false if not in buffer pool
     *
     * WHEN TO FLUSH:
     *   - Transaction commit (ensure committed data persists)
     *   - Checkpoint (recovery optimization)
     *   - Before eviction if dirty (write-back cache)
     *   - Manual flush for testing/debugging
     *
     * DIRTY BIT OPTIMIZATION:
     *   - Only dirty pages need flushing
     *   - Clean pages already match disk
     *   - Avoids redundant disk writes
     *
     * NOTE: Flush does NOT unpin the page
     *   - Page remains in buffer pool
     *   - Pin count unchanged
     *   - Just writes current state to disk
     *
     * TIME COMPLEXITY: O(1) + O(disk write latency ~10ms)
     */
    bool flushPage(page_id_t page_id);

    /**
     * Flush all pages to disk (usually at shutdown or checkpoint)
     *
     * ALGORITHM:
     *   - Iterate through all frames in buffer pool
     *   - For each dirty page, write to disk
     *   - Mark all pages as clean
     *
     * WHEN CALLED:
     *   - Database shutdown (destructor)
     *   - Checkpoint (periodic durability guarantee)
     *   - Testing (ensure state persisted)
     *
     * PERFORMANCE NOTE:
     *   - Can be slow if many dirty pages
     *   - Example: 1000 dirty pages * 10ms = 10 seconds
     *   - Production DBs use background flushing threads
     *
     * DURABILITY:
     *   - After flushAllPages(), crash recovery not needed for these pages
     *   - WAL (Write-Ahead Log) provides finer-grained recovery
     *
     * TIME COMPLEXITY: O(pool_size * disk_latency)
     */
    void flushAllPages();

    // ========================================================================
    // PAGE ALLOCATION / DEALLOCATION
    // ========================================================================

    /**
     * Allocate a new page in buffer pool and on disk
     *
     * ALGORITHM:
     *   1. Allocate new page_id from disk manager
     *   2. Find victim frame (from free list or LRU eviction)
     *   3. If victim is dirty, flush to disk first
     *   4. Initialize new page in victim frame
     *   5. Set page_id, reset data to zeros
     *   6. Add to page table: new_page_id → frame_id
     *   7. Set pin count = 1 (caller is using it)
     *   8. Add to LRU list
     *   9. Return pointer to new page
     *
     * @param page_id Output parameter - receives the newly allocated page ID
     * @return Pointer to new page in buffer pool, nullptr if all frames pinned
     *
     * USAGE PATTERN:
     *   page_id_t new_id;
     *   Page* page = bpm->newPage(&new_id);
     *   if (page == nullptr) { /* buffer pool full */ }
     *   // ... initialize page data ...
     *   bpm->unpinPage(new_id, true);  // dirty = true (we modified it)
     *
     * WHY PINNED:
     *   - Caller will immediately write to page
     *   - Don't want it evicted before caller is done
     *   - Caller must unpinPage() when finished
     *
     * FAILURE CASES:
     *   - All frames are pinned (no victim available)
     *   - Disk manager allocation fails
     *
     * TIME COMPLEXITY: O(1) average + possible eviction cost
     */
    Page* newPage(page_id_t* page_id);

    /**
     * Delete a page from buffer pool and mark as free on disk
     *
     * ALGORITHM:
     *   1. Look up page_id in page table
     *   2. If not in buffer pool, just deallocate on disk
     *   3. Check pin count - must be 0 (no one using it)
     *   4. Remove from page table
     *   5. Remove from LRU list
     *   6. Add frame back to free list
     *   7. Call disk_manager->deallocatePage(page_id)
     *   8. (Disk manager may mark page as reusable)
     *
     * @param page_id Which page to delete
     * @return True if deleted, false if page is pinned or error
     *
     * PRECONDITION:
     *   - Page must have pin count = 0
     *   - Cannot delete a page that's in use
     *
     * WHY CHECK PIN COUNT:
     *   - Deleting in-use page would cause use-after-free bug
     *   - Other threads might be reading/writing it
     *   - Safety check prevents corruption
     *
     * DISK DEALLOCATION:
     *   - In this implementation, page_id is NOT reused (simple)
     *   - Production DBs maintain free page list for reuse
     *
     * TIME COMPLEXITY: O(1) average (hash table operations)
     */
    bool deletePage(page_id_t page_id);

    // ========================================================================
    // QUERY / DEBUG OPERATIONS
    // ========================================================================

    /**
     * Get configured buffer pool size
     *
     * @return Number of frames in buffer pool (constant)
     *
     * USAGE: Debugging, metrics, capacity planning
     */
    size_t getPoolSize() const { return pool_size_; }

    /**
     * Get number of currently unused frames
     *
     * @return Size of free list (0 = pool is full, must use eviction)
     *
     * INTERPRETATION:
     *   - free_list_.size() = pool_size - (pages currently loaded)
     *   - When this reaches 0, eviction starts happening
     *   - Useful for monitoring buffer pool utilization
     *
     * THREAD SAFETY: Acquires latch for safe read
     */
    size_t getNumFreeFrames() const {
        std::lock_guard<std::mutex> lock(latch_);
        return free_list_.size();
    }

    /**
     * Check if a specific page is currently in buffer pool
     *
     * @param page_id Which page to check
     * @return True if page is cached, false if would require disk read
     *
     * USAGE:
     *   - Testing / debugging
     *   - Prefetching decisions
     *   - Cache hit rate monitoring
     *
     * NOTE: Result may be stale immediately (other threads can evict)
     *
     * THREAD SAFETY: Acquires latch for safe read
     * TIME COMPLEXITY: O(1) average (hash table lookup)
     */
    bool isPageInPool(page_id_t page_id) const {
        std::lock_guard<std::mutex> lock(latch_);
        return page_table_.find(page_id) != page_table_.end();
    }

private:
    // ========================================================================
    // PRIVATE HELPER METHODS - LRU and Eviction Logic
    // ========================================================================

    /**
     * Find a victim frame to evict (LRU policy)
     *
     * ALGORITHM:
     *   1. Check free list first (O(1) allocation)
     *      - If free_list_ not empty, pop and return
     *      - No eviction needed (buffer pool not full yet)
     *
     *   2. If free list empty, use LRU eviction:
     *      - Iterate lru_list_ from front (least recently used)
     *      - Find first frame with pin_count = 0
     *      - If frame is dirty, write to disk first
     *      - Remove frame from LRU list
     *      - Remove old page_id from page table
     *      - Return this frame as victim
     *
     *   3. If all frames pinned:
     *      - Return false (no victim available)
     *      - Caller must handle (e.g., return nullptr)
     *
     * @param frame_id Output parameter - receives victim frame ID
     * @return True if victim found, false if all frames pinned
     *
     * LRU INVARIANT:
     *   - lru_list_ ordered by access time
     *   - Front = least recently used (oldest)
     *   - Back = most recently used (newest)
     *   - Evict from front for optimal cache hit rate
     *
     * WHY SKIP PINNED PAGES:
     *   - Pin count > 0 means someone is using the page
     *   - Evicting would cause use-after-free bug
     *   - Must wait until unpinned
     *
     * PERFORMANCE:
     *   - Best case: O(1) - free list not empty
     *   - Worst case: O(pool_size) - scan all frames to find unpinned
     *
     * TIME COMPLEXITY: O(n) worst case where n = pool_size
     */
    bool findVictim(frame_id_t* frame_id);

    /**
     * Update LRU list when a page is accessed (move to back)
     *
     * ALGORITHM:
     *   1. Look up frame_id in lru_map_ to get iterator
     *   2. If found, remove from current position in lru_list_
     *   3. Add to back of lru_list_ (most recently used)
     *   4. Update lru_map_ with new iterator position
     *
     * @param frame_id Which frame was just accessed
     *
     * LRU LIST ORDERING:
     *   Front [oldest ... ... newest] Back
     *         ^                      ^
     *    evict from here      insert new access here
     *
     * WHY O(1) REMOVAL:
     *   - lru_map_ stores iterator for each frame
     *   - std::list::erase(iterator) is O(1)
     *   - Without map, would be O(n) to find frame in list
     *
     * CALLED FROM:
     *   - fetchPage() on cache hit
     *   - fetchPage() after reading from disk (cache miss)
     *
     * TIME COMPLEXITY: O(1) (hash map lookup + list splice)
     */
    void updateLRU(frame_id_t frame_id);

    /**
     * Remove a frame from LRU list entirely
     *
     * ALGORITHM:
     *   1. Look up frame_id in lru_map_
     *   2. If found, erase from lru_list_ using iterator
     *   3. Remove entry from lru_map_
     *
     * @param frame_id Which frame to remove
     *
     * WHEN CALLED:
     *   - deletePage() - page no longer exists
     *   - findVictim() - frame being reused for different page
     *
     * DIFFERENCE FROM updateLRU:
     *   - updateLRU: move to back (still in list)
     *   - removeFromLRU: remove entirely (no longer tracked)
     *
     * TIME COMPLEXITY: O(1) (hash map + list operations)
     */
    void removeFromLRU(frame_id_t frame_id);

    // ========================================================================
    // MEMBER VARIABLES - Buffer Pool State
    // ========================================================================

    /**
     * pool_size_: Fixed number of frames in buffer pool
     *
     * - Set at construction, never changes
     * - Determines memory usage: pool_size * PAGE_SIZE bytes
     * - Typical values: 128, 1024, 10000 (depends on available RAM)
     */
    size_t pool_size_;

    /**
     * pages_: Array of Page objects (the actual frames)
     *
     * - Allocated as: new Page[pool_size_]
     * - Index = frame_id (0, 1, 2, ..., pool_size-1)
     * - Each Page object is 4KB + metadata
     * - This is the physical memory cache
     */
    Page* pages_;

    /**
     * disk_manager_: Pointer to disk manager for I/O operations
     *
     * - Used for readPage() and writePage()
     * - Not owned by BufferPoolManager (don't delete)
     * - Shared across all components needing disk access
     */
    DiskManager* disk_manager_;

    /**
     * page_table_: Mapping from logical page ID to physical frame ID
     *
     * - Key: page_id_t (logical page identifier)
     * - Value: frame_id_t (which slot in pages_ array)
     * - Example: page 42 is in frame 7 → page_table_[42] = 7
     *
     * WHY UNORDERED_MAP:
     *   - O(1) average lookup (critical hot path)
     *   - Page IDs not necessarily sequential
     *   - Don't need ordering (unlike std::map)
     *
     * INVARIANT:
     *   - page_table_.size() = lru_list_.size()
     *   - Every page in buffer pool has entry here
     */
    std::unordered_map<page_id_t, frame_id_t> page_table_;

    /**
     * free_list_: Frames not currently holding any page
     *
     * - Contains frame IDs of unused frames
     * - Initially: [0, 1, 2, ..., pool_size-1]
     * - As pages loaded: frames removed from free_list_
     * - When empty: must use LRU eviction
     *
     * WHY SEPARATE FROM LRU:
     *   - Free frames never participate in eviction
     *   - O(1) allocation when available
     *   - Clear conceptual separation
     *
     * INVARIANT:
     *   - free_list_.size() + lru_list_.size() = pool_size_
     */
    std::list<frame_id_t> free_list_;

    /**
     * lru_list_: Frames ordered by access time (for eviction policy)
     *
     * - Front: Least Recently Used (oldest, evict first)
     * - Back: Most Recently Used (newest, keep longer)
     * - Only contains frames currently holding pages
     *
     * ORDERING:
     *   Front [frame_3, frame_7, frame_1, ... frame_5] Back
     *         oldest access               newest access
     *
     * OPERATIONS:
     *   - Access: move to back (updateLRU)
     *   - Evict: remove from front (findVictim)
     *   - Add new: push to back
     *
     * WHY STD::LIST:
     *   - O(1) insertion at both ends
     *   - O(1) removal from middle (with iterator from lru_map_)
     *   - std::vector would be O(n) for middle removal
     */
    std::list<frame_id_t> lru_list_;

    /**
     * lru_map_: Fast lookup of frame position in LRU list
     *
     * - Key: frame_id_t
     * - Value: iterator pointing to position in lru_list_
     * - Enables O(1) removal from lru_list_
     *
     * WHY NEEDED:
     *   - Without this: finding frame in lru_list_ is O(n)
     *   - With this: lookup is O(1) via hash map
     *   - Classic space-time tradeoff
     *
     * EXAMPLE:
     *   lru_list_ = [3, 7, 1, 5]
     *   lru_map_[7] = iterator pointing to 7 in list
     *   → Can remove 7 in O(1) time
     *
     * MUST KEEP SYNCHRONIZED:
     *   - When adding to lru_list_, add to lru_map_
     *   - When removing from lru_list_, remove from lru_map_
     *   - Invariant: lru_map_.size() = lru_list_.size()
     */
    std::unordered_map<frame_id_t, std::list<frame_id_t>::iterator> lru_map_;

    /**
     * latch_: Mutex protecting all buffer pool data structures
     *
     * - Protects: page_table_, free_list_, lru_list_, lru_map_
     * - Also protects: pages_ array (individual page pin counts, etc.)
     * - mutable: allows locking in const methods
     *
     * GRANULARITY:
     *   - Single global latch (simple, but potential bottleneck)
     *   - Production DBs use finer-grained locking:
     *     + Per-page latches
     *     + Partitioned buffer pools (multiple independent pools)
     *     + Lock-free data structures
     *
     * DEADLOCK AVOIDANCE:
     *   - Always acquire in same order (just one lock here)
     *   - Don't hold while doing disk I/O (release during read/write)
     *   - Use std::lock_guard for exception safety
     */
    mutable std::mutex latch_;
};

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES - Buffer Pool Manager
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *
 * 1. BUFFER POOL IS CRITICAL FOR PERFORMANCE:
 *    - RAM is ~100,000x faster than disk
 *    - 99% hit rate vs 90% hit rate = 10x performance difference
 *    - Every database has a buffer pool (PostgreSQL, MySQL, Oracle, etc.)
 *
 * 2. LRU IS SIMPLE BUT EFFECTIVE:
 *    - Temporal locality: recently used pages likely to be used again
 *    - O(1) operations with hash map + linked list
 *    - Production variants: Clock, 2Q, ARC (more complex, sometimes better)
 *
 * 3. PIN/UNPIN PREVENTS USE-AFTER-FREE:
 *    - Reference counting for thread safety
 *    - Similar to smart pointers (shared_ptr)
 *    - Must balance every fetch with unpin
 *
 * 4. DIRTY BIT OPTIMIZES WRITES:
 *    - Only write modified pages to disk
 *    - Read-only pages can be discarded
 *    - Huge performance win for read-heavy workloads
 *
 * 5. MULTI-LEVEL CACHING:
 *    - OS page cache (kernel)
 *    - Buffer pool (database)
 *    - B+ tree internal nodes (often pinned)
 *    - Each level trades memory for speed
 *
 * ============================================================================
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 * ============================================================================
 *
 * Q1: How does a database buffer pool work?
 * A: Fixed-size cache of pages in RAM, uses page table (page_id → frame_id)
 *    for lookup, evicts pages using LRU when full, tracks dirty pages for
 *    write-back, uses pin counts to prevent eviction of in-use pages.
 *
 * Q2: Why LRU eviction policy?
 * A: Based on temporal locality (recently used pages likely reused soon),
 *    simple to implement with O(1) operations using hash map + linked list,
 *    works well for most database workloads.
 *
 * Q3: What's the difference between a frame and a page?
 * A: Frame = physical slot in buffer pool (fixed location in RAM)
 *    Page = logical unit of data (identified by page_id)
 *    Same frame can hold different pages over time.
 *
 * Q4: How do you make LRU eviction O(1)?
 * A: Use two data structures:
 *    1. Doubly-linked list ordered by access time
 *    2. Hash map storing iterator to each frame's position in list
 *    → Can move any frame to back in O(1) time
 *
 * Q5: What happens when all frames are pinned?
 * A: Cannot evict any page (all in use), fetchPage() returns nullptr,
 *    caller must wait or fail. Production DBs may have eviction threads,
 *    background flushing, or priority-based eviction.
 *
 * Q6: Why not use OS page cache instead of buffer pool?
 * A: Database needs fine-grained control over:
 *    - Eviction policy (LRU vs application-specific)
 *    - When to flush (transaction commit, checkpoints)
 *    - Pinning critical pages (metadata, frequently accessed)
 *    - Custom replacement algorithms (2Q, ARC, etc.)
 *
 * ============================================================================
 * FURTHER READING:
 * ============================================================================
 *
 * 1. Papers:
 *    - "LRU-K: An O(1) Algorithm" (database buffer management)
 *    - "The 5-Minute Rule" (when to cache in RAM vs disk)
 *    - "ARC: A Self-Tuning, Low Overhead Replacement Cache"
 *
 * 2. Books:
 *    - "Database Internals" Ch 4: Buffer Pool Management
 *    - "Database Management Systems" (Ramakrishnan & Gehrke) Ch 9
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/storage/buffer/bufmgr.c
 *    - MySQL InnoDB: storage/innobase/buf/buf0lru.cc
 *    - SQLite: pager.c (page cache)
 *
 * ============================================================================
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 * ============================================================================
 *
 * 1. PARTITIONED BUFFER POOLS:
 *    - Multiple independent buffer pools
 *    - Reduces lock contention on single latch
 *    - MySQL InnoDB uses this approach
 *
 * 2. BACKGROUND FLUSHING:
 *    - Dedicated thread writes dirty pages asynchronously
 *    - Keeps pool of clean pages ready for eviction
 *    - Reduces eviction latency
 *
 * 3. PREFETCHING:
 *    - Detect sequential scan patterns
 *    - Read ahead before requested
 *    - Improves throughput for large scans
 *
 * 4. MULTIPLE EVICTION POLICIES:
 *    - Different policies for different workloads
 *    - Clock-sweep for simplicity
 *    - 2Q for mixed workloads
 *    - ARC for adaptive behavior
 *
 * 5. NUMA-AWARE ALLOCATION:
 *    - Allocate pages on local NUMA node
 *    - Reduces memory access latency
 *    - Important for multi-socket servers
 *
 * 6. HUGE PAGES (Linux):
 *    - Use 2MB pages instead of 4KB
 *    - Reduces TLB misses
 *    - Better performance for large buffer pools
 *
 * ============================================================================
 */
