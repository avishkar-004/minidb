/*
 * ============================================================================
 * FILE: bplustree.h
 * ============================================================================
 * PURPOSE:
 *   B+ Tree implementation - the INDEX DATA STRUCTURE used by almost every
 *   database system (MySQL, PostgreSQL, Oracle, SQLite, MongoDB, etc.)
 *
 * WHAT YOU'LL LEARN:
 *   - Why databases use B+ trees instead of hash tables or binary trees
 *   - How B+ trees achieve O(log N) search with low constant factors
 *   - Node splitting algorithm that keeps tree balanced
 *   - Range scan optimization using linked leaf nodes
 *   - Page-oriented design for disk-based storage
 *
 * KEY CONCEPTS:
 *
 * 1. WHY B+ TREES FOR DATABASES?
 *
 *    A. vs Binary Search Trees (BST, AVL, Red-Black):
 *       - BST: each node has 2 children → height = log₂(N)
 *       - B+ Tree: each node has 100+ children → height = log₁₀₀(N)
 *       - Example: 1 million keys
 *         + BST height: ~20 (20 disk reads!)
 *         + B+ Tree height: ~3 (only 3 disk reads!)
 *       - Wider trees = fewer levels = fewer disk I/O operations
 *
 *    B. vs Hash Tables:
 *       - Hash: O(1) point lookups, but NO range scans
 *       - B+ Tree: O(log N) lookups AND efficient range scans
 *       - SQL: "SELECT * WHERE age BETWEEN 20 AND 30" needs range scan
 *       - B+ Tree leaf linking makes this efficient
 *
 *    C. Disk-Friendly Design:
 *       - Each node = one page (4KB)
 *       - One page = one disk read (minimize I/O)
 *       - High fanout reduces tree height
 *       - Sequential leaf scans are cache-friendly
 *
 * 2. B+ TREE STRUCTURE:
 *
 *    INTERNAL NODES (navigation only):
 *      - Store keys + pointers to children
 *      - NO values stored (values only in leaves)
 *      - N keys → N+1 child pointers
 *      - Example: [10, 20, 30] → 4 children: <10, 10-20, 20-30, >30
 *
 *    LEAF NODES (data storage):
 *      - Store key-value pairs
 *      - Linked to next leaf (for range scans)
 *      - All leaves at same level (tree is balanced)
 *
 *    EXAMPLE TREE:
 *                        [20, 40]           ← root (internal)
 *                       /    |    \
 *                      /     |     \
 *           [10, 15]    [25, 30]   [45]    ← internal nodes
 *           /  |  \      /  |  \    /  \
 *          /   |   \    /   |   \  /    \
 *    [5,8,9] [10,12] [15,18] ... [45,50] [60,70]  ← leaf nodes (linked →)
 *      ↓       ↓        ↓                   ↓
 *    values  values   values             values
 *
 * 3. WHY "B+ TREE" vs "B TREE"?
 *
 *    B TREE (older):
 *      - Values stored in ALL nodes (internal + leaf)
 *      - No leaf linking
 *
 *    B+ TREE (better for databases):
 *      - Values ONLY in leaves
 *      - Internal nodes have MORE keys (better fanout)
 *      - Leaf linking enables efficient range scans
 *      - All searches go to leaf level (predictable)
 *
 *    RESULT: B+ trees are standard in databases
 *
 * 4. OPERATIONS:
 *
 *    SEARCH: O(log N)
 *      1. Start at root
 *      2. Navigate to leaf using key comparisons
 *      3. Binary search within leaf page
 *      Total disk I/O: tree height (typically 2-4 reads)
 *
 *    INSERT: O(log N)
 *      1. Find correct leaf
 *      2. If space available → insert directly
 *      3. If leaf full → split into two leaves
 *      4. Propagate split up to parent (may split parent too)
 *      5. If root splits → new root (tree grows taller)
 *
 *    RANGE SCAN: O(log N + K) where K = results
 *      1. Find start key (go to leaf)
 *      2. Follow leaf links until end key
 *      3. Very efficient! (sequential reads, cache-friendly)
 *
 *    DELETE: O(log N)
 *      1. Find leaf with key
 *      2. Remove key-value pair
 *      3. Merge or redistribute if underflow
 *      (Implementation can be complex - simplified in MiniDB)
 *
 * 5. NODE SPLITTING (CRITICAL ALGORITHM):
 *
 *    WHEN: Node has max_keys and trying to insert one more
 *
 *    HOW:
 *      1. Create new node
 *      2. Move right half of keys to new node
 *      3. Insert middle key into parent
 *      4. Update parent's child pointers
 *      5. If parent full, split parent recursively
 *      6. If root splits, create new root (height++)
 *
 *    EXAMPLE:
 *      Before: Leaf [10, 20, 30, 40] is full (max=4)
 *      Insert: 25
 *      After:  Leaf₁ [10, 20]   Leaf₂ [25, 30, 40]
 *              Parent gets key 25 pointing to Leaf₂
 *
 * PERFORMANCE CHARACTERISTICS:
 *
 *   Operation       Time          Disk I/O
 *   ---------       ----          --------
 *   Search          O(log N)      3-4 reads (typical)
 *   Insert          O(log N)      3-4 reads + 1-2 writes
 *   Delete          O(log N)      3-4 reads + 1-2 writes
 *   Range Scan      O(log N + K)  log N + K/items_per_page
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY PAGE-ORIENTED?
 *    - Each node is one page (matches disk/OS page size)
 *    - Minimizes I/O operations
 *    - Leverages buffer pool caching
 *
 * 2. WHY LINKED LEAVES?
 *    - Range scans just follow links (no parent traversal)
 *    - Sequential access is fast (disk prefetching)
 *    - Efficient for "ORDER BY" queries
 *
 * 3. WHY SELF-BALANCING?
 *    - Guarantees O(log N) worst case (not just average)
 *    - No degeneration to O(N) like unbalanced BST
 *    - All leaves at same depth (predictable performance)
 *
 * COMPARISON WITH OTHER DATABASES:
 *   - MySQL InnoDB: Clustered B+ tree (data in leaves)
 *   - PostgreSQL: B-tree variant with MVCC
 *   - SQLite: B+ tree with auto_increment optimization
 *   - MongoDB: B-tree for indexes
 *   - Oracle: B*-tree (variant with higher occupancy)
 *
 * REAL-WORLD EXAMPLE:
 *   Table: users (1 million rows)
 *   Index: B+ tree on user_id
 *   Query: SELECT * FROM users WHERE user_id = 12345
 *
 *   Without index: Scan 1 million rows (sequential read entire table)
 *   With B+ tree: 3-4 page reads (root → internal → leaf)
 *   Speed up: ~1,000,000x faster!
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "storage/buffer_pool.h"
#include "storage/page.h"
#include <string>
#include <vector>
#include <mutex>
#include <optional>

namespace minidb {

/**
 * B+ Tree Index - Efficient key-value storage with O(log N) operations
 *
 * PROPERTIES:
 * - All values stored in leaf nodes only
 * - Internal nodes contain keys for navigation
 * - Leaves linked for range scans (next_leaf_page_id)
 * - Self-balancing via splitting
 * - Page-oriented (each node fits in one page)
 *
 * CURRENT IMPLEMENTATION:
 * - Key type: int64_t (64-bit integers)
 * - Value type: std::string (variable-length strings)
 * - Can be extended to generic types with templates
 *
 * LIMITATIONS (Simplified for Education):
 * - No deletion merging/redistribution (leaves can become sparse)
 * - Single-threaded operations (global latch)
 * - No concurrent B-link tree optimizations
 * - Fixed key/value types (not generic)
 */

// ============================================================================
// NODE TYPE ENUMERATION
// ============================================================================

/**
 * B+ Tree node types
 *
 * WHY TWO TYPES:
 *   - Internal nodes: navigation only (keys + child pointers)
 *   - Leaf nodes: data storage (keys + values)
 *   - Separation enables better fanout in internal nodes
 *
 * STORED IN PAGE:
 *   - First byte of node indicates type
 *   - Used to interpret rest of page data
 */
enum class BPlusTreeNodeType : uint8_t {
    INTERNAL_NODE = 0,  // Internal node (keys + pointers to children)
    LEAF_NODE = 1       // Leaf node (keys + values + next_leaf link)
};

// ============================================================================
// INTERNAL NODE STRUCTURE
// ============================================================================

/**
 * Internal node layout in page
 *
 * MEMORY LAYOUT:
 *   [node_type:1][num_keys:2][parent_page_id:4][key₀:8][ptr₀:4][key₁:8][ptr₁:4]...
 *
 * INVARIANT: N keys → N+1 child pointers
 *
 * EXAMPLE: Node with keys [10, 20, 30]
 *   - Has 4 child pointers: ptr₀, ptr₁, ptr₂, ptr₃
 *   - ptr₀ points to children with keys < 10
 *   - ptr₁ points to children with keys in [10, 20)
 *   - ptr₂ points to children with keys in [20, 30)
 *   - ptr₃ points to children with keys ≥ 30
 *
 * SEARCH ALGORITHM IN INTERNAL NODE:
 *   Given search_key:
 *     for i = 0 to num_keys-1:
 *       if search_key < key[i]: return child[i]
 *     return child[num_keys]  // Rightmost child
 *
 * WHY NO VALUES:
 *   - Internal nodes only navigate
 *   - More keys fit in node (better fanout)
 *   - Example: 4KB page can hold ~500 keys (no values)
 *   - vs only ~100 if values stored (less fanout)
 *
 * FANOUT CALCULATION:
 *   Page size: 4096 bytes
 *   Header: 7 bytes
 *   Per entry: 8 bytes (key) + 4 bytes (page_id) = 12 bytes
 *   Max entries: (4096 - 7) / 12 ≈ 340 keys
 *   → Fanout of ~341 children!
 */
struct BPlusTreeInternalNode {
    BPlusTreeNodeType node_type;   // Must be INTERNAL_NODE
    uint16_t num_keys;              // Number of keys in this node
    page_id_t parent_page_id;       // Parent node (INVALID_PAGE_ID if root)

    // FOLLOWED BY (not in struct, but in page data):
    //   int64_t keys[num_keys];
    //   page_id_t children[num_keys + 1];

    static constexpr size_t HEADER_SIZE = sizeof(BPlusTreeNodeType) +
                                           sizeof(uint16_t) +
                                           sizeof(page_id_t);
};

// ============================================================================
// LEAF NODE STRUCTURE
// ============================================================================

/**
 * Leaf node layout in page
 *
 * MEMORY LAYOUT:
 *   [node_type:1][num_pairs:2][parent_page_id:4][next_leaf_page_id:4]
 *   [key₀:8][value₀:variable][key₁:8][value₁:variable]...
 *
 * KEY FEATURES:
 *
 * 1. STORES ACTUAL DATA:
 *    - Unlike internal nodes, leaves contain key-value pairs
 *    - This is where the actual records live
 *    - All searches terminate at leaf level
 *
 * 2. LINKED LIST OF LEAVES:
 *    - next_leaf_page_id links to next leaf (or INVALID_PAGE_ID if last)
 *    - Enables efficient range scans
 *    - Example: Find all ages 20-30 → find leaf with 20, follow links until 30
 *    - Sequential access is fast (cache-friendly, disk prefetching)
 *
 * 3. ALL LEAVES AT SAME LEVEL:
 *    - Tree is balanced (self-balancing via splitting)
 *    - Predictable performance (always same # disk reads)
 *    - No worst-case O(N) like unbalanced BST
 *
 * EXAMPLE LEAF CHAIN:
 *   Leaf₁ [5→"Alice", 8→"Bob"]    → next = page 10
 *   Leaf₂ [10→"Carol", 12→"Dave"] → next = page 15
 *   Leaf₃ [15→"Eve", 18→"Frank"]  → next = INVALID
 *
 *   Range scan [8, 15]:
 *     1. Find leaf with 8 (Leaf₁)
 *     2. Collect 8→"Bob"
 *     3. Follow next → Leaf₂
 *     4. Collect 10→"Carol", 12→"Dave"
 *     5. Follow next → Leaf₃
 *     6. Collect 15→"Eve"
 *     7. Stop (reached end of range)
 *
 * CAPACITY CALCULATION:
 *   Page size: 4096 bytes
 *   Header: 11 bytes
 *   Available: 4085 bytes
 *   Per entry: 8 (key) + variable (value)
 *   Example: avg value = 20 bytes → ~145 entries per leaf
 */
struct BPlusTreeLeafNode {
    BPlusTreeNodeType node_type;      // Must be LEAF_NODE
    uint16_t num_pairs;                // Number of key-value pairs
    page_id_t parent_page_id;          // Parent internal node
    page_id_t next_leaf_page_id;       // Next leaf in linked list (for range scans)

    // FOLLOWED BY (not in struct, but in page data):
    //   KeyValuePair pairs[num_pairs];  // Sorted by key

    static constexpr size_t HEADER_SIZE = sizeof(BPlusTreeNodeType) +
                                           sizeof(uint16_t) +
                                           sizeof(page_id_t) +
                                           sizeof(page_id_t);
};

// ============================================================================
// KEY-VALUE AND KEY-POINTER PAIRS
// ============================================================================

/**
 * Key-value pair stored in leaf nodes
 *
 * DESIGN:
 *   - Key: int64_t (8 bytes, fixed size)
 *   - Value: std::string (variable length)
 *
 * SERIALIZATION:
 *   - Written to page data after leaf node header
 *   - Kept sorted by key for binary search
 *
 * WHY SORTED:
 *   - Binary search: O(log n) instead of O(n) linear scan
 *   - Example: 100 entries → 7 comparisons vs 50 average
 *
 * ALTERNATIVE DESIGNS:
 *   - Could use slotted page (like PostgreSQL)
 *   - Could use fixed-size values only (faster but less flexible)
 *   - Could store pointers to values (indirection overhead)
 */
struct KeyValuePair {
    int64_t key;
    std::string value;

    KeyValuePair() : key(0) {}
    KeyValuePair(int64_t k, const std::string& v) : key(k), value(v) {}
};

/**
 * Key-pointer pair for internal nodes
 *
 * DESIGN:
 *   - Key: int64_t (8 bytes) - separator key
 *   - page_id: page_id_t (4 bytes) - points to child node
 *
 * USAGE:
 *   - Stored in internal nodes
 *   - Key represents minimum key in right subtree
 *
 * EXAMPLE:
 *   Internal node: [(10, page_5), (20, page_7), (30, page_9)]
 *   Plus leftmost pointer: page_3
 *
 *   Interpretation:
 *     page_3: contains keys < 10
 *     page_5: contains keys [10, 20)
 *     page_7: contains keys [20, 30)
 *     page_9: contains keys ≥ 30
 */
struct KeyPointerPair {
    int64_t key;           // Separator key
    page_id_t page_id;     // Child page

    KeyPointerPair() : key(0), page_id(INVALID_PAGE_ID) {}
    KeyPointerPair(int64_t k, page_id_t p) : key(k), page_id(p) {}
};

// ============================================================================
// B+ TREE CLASS
// ============================================================================

class BPlusTree {
public:
    // ========================================================================
    // LIFECYCLE
    // ========================================================================

    /**
     * Construct an empty B+ tree
     *
     * INITIALIZATION:
     *   - root_page_id_ = INVALID_PAGE_ID (tree starts empty)
     *   - First insert will call initializeTree()
     *   - Buffer pool used for all page operations
     *
     * @param buffer_pool Buffer pool for page management
     *
     * THREAD SAFETY:
     *   - Global latch protects structure modifications
     *   - Single-threaded access (simple but limits concurrency)
     */
    explicit BPlusTree(BufferPoolManager* buffer_pool);

    ~BPlusTree() = default;

    // Disable copy and move - tree is a stateful index structure
    BPlusTree(const BPlusTree&) = delete;
    BPlusTree& operator=(const BPlusTree&) = delete;

    // ========================================================================
    // CORE OPERATIONS
    // ========================================================================

    /**
     * Insert a key-value pair into the tree
     *
     * ALGORITHM:
     *   1. If tree empty, create root leaf node
     *   2. Find correct leaf page for key
     *   3. If key already exists, return error (no duplicates)
     *   4. If leaf has space, insert directly
     *   5. If leaf full, split leaf and propagate split up tree
     *   6. Update parent nodes as needed
     *   7. If root splits, create new root (tree grows taller)
     *
     * @param key Key to insert (must be unique)
     * @param value Value associated with key
     * @return Status::OK on success, error if key exists
     *
     * TIME COMPLEXITY: O(log N) where N = number of keys
     * DISK I/O: O(tree height) reads + O(splits) writes
     *
     * EXAMPLE:
     *   tree.insert(42, "answer");
     *   tree.insert(10, "ten");
     *   tree.insert(100, "hundred");
     *
     * SPLITTING EXAMPLE:
     *   Leaf [10, 20, 30, 40] is full
     *   Insert 25 → Split into [10, 20] and [25, 30, 40]
     *   Promote 25 to parent
     */
    Status insert(int64_t key, const std::string& value);

    /**
     * Search for a key in the tree
     *
     * ALGORITHM:
     *   1. Start at root
     *   2. Navigate to leaf using key comparisons
     *   3. Binary search within leaf page
     *   4. Return value if found, nullopt otherwise
     *
     * @param key Key to search for
     * @return Value if key exists, std::nullopt otherwise
     *
     * TIME COMPLEXITY: O(log N)
     * DISK I/O: O(tree height) reads (typically 3-4)
     *
     * EXAMPLE:
     *   auto result = tree.search(42);
     *   if (result.has_value()) {
     *       std::cout << result.value();  // "answer"
     *   }
     *
     * CACHE BENEFITS:
     *   - Internal nodes often cached (hot path)
     *   - Only leaf read might miss cache
     *   - Effective I/O often < tree height
     */
    std::optional<std::string> search(int64_t key);

    /**
     * Delete a key from the tree
     *
     * ALGORITHM (SIMPLIFIED):
     *   1. Find leaf containing key
     *   2. Remove key-value pair
     *   3. (Note: No merging/redistribution in this implementation)
     *   4. Leaves can become sparse (trade-off for simplicity)
     *
     * @param key Key to delete
     * @return Status::OK if deleted, error if not found
     *
     * TIME COMPLEXITY: O(log N)
     *
     * PRODUCTION BEHAVIOR (not implemented here):
     *   - Check if leaf underflows (< min occupancy)
     *   - Try to redistribute from sibling
     *   - Or merge with sibling
     *   - Propagate merges up tree
     *   - Tree can shrink in height
     *
     * WHY SIMPLIFIED:
     *   - Merging is complex (many edge cases)
     *   - Sparse leaves work fine (just waste some space)
     *   - Focus on understanding core B+ tree concepts
     */
    Status remove(int64_t key);

    /**
     * Range scan: retrieve all keys in [start_key, end_key]
     *
     * ALGORITHM:
     *   1. Find leaf containing start_key (or next larger)
     *   2. Collect all matching keys from this leaf
     *   3. Follow next_leaf_page_id link to next leaf
     *   4. Continue until key > end_key or reach end
     *   5. Return all collected key-value pairs
     *
     * @param start_key Beginning of range (inclusive)
     * @param end_key End of range (inclusive)
     * @return Vector of all key-value pairs in range (sorted)
     *
     * TIME COMPLEXITY: O(log N + K) where K = results
     * DISK I/O: log N to find start + K/leaf_capacity leaf reads
     *
     * WHY EFFICIENT:
     *   - Leaves are linked (no parent traversal needed)
     *   - Sequential reads (disk prefetching helps)
     *   - Cache-friendly access pattern
     *
     * EXAMPLE:
     *   auto results = tree.rangeScan(20, 40);
     *   // Returns all pairs with keys 20, 21, ..., 40
     *
     * SQL EQUIVALENT:
     *   SELECT * FROM table WHERE key >= 20 AND key <= 40
     *   This is implemented with range scan on B+ tree index!
     */
    std::vector<KeyValuePair> rangeScan(int64_t start_key, int64_t end_key);

    // ========================================================================
    // QUERY OPERATIONS
    // ========================================================================

    /**
     * Get the root page ID
     *
     * @return Root page ID, or INVALID_PAGE_ID if tree empty
     *
     * USAGE: Testing, debugging, visualizing tree structure
     */
    page_id_t getRootPageId() const { return root_page_id_; }

    /**
     * Check if tree is empty
     *
     * @return True if no keys in tree, false otherwise
     *
     * IMPLEMENTATION: Tree empty iff no root allocated
     */
    bool isEmpty() const { return root_page_id_ == INVALID_PAGE_ID; }

private:
    // ========================================================================
    // PRIVATE HELPER METHODS
    // ========================================================================

    /**
     * Navigate from root to leaf that should contain key
     *
     * ALGORITHM:
     *   1. Start at root page
     *   2. While current node is internal:
     *      a. Read keys from internal node
     *      b. Find child pointer for key range
     *      c. Fetch child page
     *      d. Unpin current page
     *      e. Move to child
     *   3. Return leaf page (caller must unpin!)
     *
     * @param key Key to search for
     * @return Leaf page that should contain key
     *
     * CALLER RESPONSIBILITY:
     *   - MUST unpinPage() when done with returned page
     *   - Page is returned with pin_count > 0
     *
     * TIME COMPLEXITY: O(tree height) = O(log N)
     * DISK I/O: One read per level
     */
    Page* findLeafPage(int64_t key);

    /**
     * Insert key-value pair into a leaf page (no splitting)
     *
     * PRECONDITION: Leaf has space for new entry
     *
     * ALGORITHM:
     *   1. Read existing pairs from leaf
     *   2. Check if key already exists (error if so)
     *   3. Insert pair in sorted order
     *   4. Write pairs back to page
     *   5. Mark page as dirty
     *
     * @param leaf_page Leaf page to insert into
     * @param key Key to insert
     * @param value Value to associate with key
     * @return Status::OK or error if duplicate key
     *
     * TIME COMPLEXITY: O(n) where n = entries in leaf
     */
    Status insertIntoLeaf(Page* leaf_page, int64_t key, const std::string& value);

    /**
     * Split a full leaf node and insert new key-value pair
     *
     * SPLITTING ALGORITHM:
     *   1. Create new right leaf page
     *   2. Read all pairs from old leaf (+ new pair to insert)
     *   3. Sort all pairs by key
     *   4. Put first half in left leaf (original page)
     *   5. Put second half in right leaf (new page)
     *   6. Update next_leaf links: left→right→old_next
     *   7. Promote middle key to parent
     *   8. insertIntoParent(left, middle_key, right)
     *
     * @param leaf_page Full leaf to split
     * @param key Key to insert
     * @param value Value to insert
     * @return Status::OK on success
     *
     * EXAMPLE:
     *   Leaf [10, 20, 30, 40] full, insert 25
     *   → Left [10, 20], Right [25, 30, 40]
     *   → Promote 25 to parent
     *
     * DISK I/O: 1 allocate + 2 writes + parent update
     */
    Status splitLeafAndInsert(Page* leaf_page, int64_t key, const std::string& value);

    /**
     * Insert key into parent after child split
     *
     * CASES:
     *   1. Parent doesn't exist (left is root):
     *      → Create new root (tree grows taller)
     *   2. Parent has space:
     *      → Insert key directly into parent
     *   3. Parent is full:
     *      → Split parent recursively
     *
     * ALGORITHM:
     *   1. Get parent page
     *   2. If no parent, create new root with 2 children
     *   3. If parent has space, insert key+pointer
     *   4. If parent full, split parent and recurse upward
     *
     * @param left_page Left child after split
     * @param key Separator key (min key in right subtree)
     * @param right_page Right child after split
     *
     * TREE GROWTH:
     *   - Only way tree grows taller
     *   - New root has 2 children (left and right)
     *   - All growth happens at root (not leaves)
     */
    void insertIntoParent(Page* left_page, int64_t key, Page* right_page);

    /**
     * Split a full internal node
     *
     * ALGORITHM (similar to leaf split):
     *   1. Create new right internal page
     *   2. Read all key-pointer pairs (+ new one)
     *   3. Put first half in left, second half in right
     *   4. Promote middle key to parent
     *   5. Update child parent pointers
     *   6. Recurse: insertIntoParent(left, middle_key, right)
     *
     * @param internal_page Full internal node to split
     * @param key Key to insert
     * @param right_child_page_id Child pointer for key
     *
     * DIFFERENCE FROM LEAF SPLIT:
     *   - Middle key goes UP to parent (not kept in either child)
     *   - Must update children's parent_page_id pointers
     */
    void splitInternalAndInsert(Page* internal_page, int64_t key,
                                page_id_t right_child_page_id);

    /**
     * Create initial root leaf node
     *
     * CALLED: On first insert into empty tree
     *
     * ALGORITHM:
     *   1. Allocate new page
     *   2. Initialize as leaf node
     *   3. Set parent = INVALID_PAGE_ID (it's root)
     *   4. Set next_leaf = INVALID_PAGE_ID (only leaf)
     *   5. Set root_page_id_
     *   6. Unpin page
     */
    void initializeTree();

    // ========================================================================
    // SERIALIZATION HELPERS
    // ========================================================================

    /**
     * Read key-value pairs from leaf page
     *
     * DESERIALIZATION:
     *   - Parse page data after header
     *   - Extract num_pairs entries
     *   - Build vector of KeyValuePair
     *
     * @param leaf_page Page to read from
     * @return Vector of pairs (sorted by key)
     */
    std::vector<KeyValuePair> readLeafPairs(Page* leaf_page);

    /**
     * Write key-value pairs to leaf page
     *
     * SERIALIZATION:
     *   - Write num_pairs count
     *   - Write each key-value pair
     *   - Pairs should already be sorted
     *
     * @param leaf_page Page to write to
     * @param pairs Sorted vector of pairs
     */
    void writeLeafPairs(Page* leaf_page, const std::vector<KeyValuePair>& pairs);

    /**
     * Read key-pointer pairs from internal page
     *
     * @param internal_page Page to read from
     * @return Vector of key-pointer pairs
     */
    std::vector<KeyPointerPair> readInternalPairs(Page* internal_page);

    /**
     * Write key-pointer pairs to internal page
     *
     * @param internal_page Page to write to
     * @param pairs Sorted vector of key-pointer pairs
     * @param leftmost_child First child pointer (before all keys)
     */
    void writeInternalPairs(Page* internal_page,
                           const std::vector<KeyPointerPair>& pairs,
                           page_id_t leftmost_child);

    // ========================================================================
    // MEMBER VARIABLES
    // ========================================================================

    /**
     * buffer_pool_: Buffer pool for page management
     *
     * - Used for fetchPage(), unpinPage(), newPage()
     * - Not owned (don't delete)
     */
    BufferPoolManager* buffer_pool_;

    /**
     * root_page_id_: Page ID of root node
     *
     * - INVALID_PAGE_ID if tree empty
     * - Root can be leaf or internal node
     * - Only grows when root splits
     */
    page_id_t root_page_id_;

    /**
     * latch_: Mutex protecting tree structure
     *
     * - Acquired during insert/delete/split operations
     * - Search operations also acquire (simple approach)
     * - Production: use latch crabbing for better concurrency
     */
    std::mutex latch_;
};

} // namespace minidb

/*
 * ============================================================================
 * LEARNING NOTES - B+ Tree
 * ============================================================================
 *
 * KEY TAKEAWAYS:
 *
 * 1. WHY B+ TREES DOMINATE DATABASE INDEXING:
 *    - Wide fanout (100+ children) → short trees → few disk reads
 *    - Self-balancing → guaranteed O(log N) performance
 *    - Sequential leaf access → efficient range scans
 *    - Page-oriented → matches disk I/O granularity
 *
 * 2. SPLITTING IS THE KEY ALGORITHM:
 *    - Keeps tree balanced automatically
 *    - Propagates upward (recursive)
 *    - Tree only grows at root
 *    - Ensures all leaves at same depth
 *
 * 3. RANGE SCANS ARE KILLER FEATURE:
 *    - Linked leaves enable sequential traversal
 *    - No parent navigation needed
 *    - Disk prefetching helps
 *    - Hash tables can't do this!
 *
 * 4. PAGE-ORIENTED DESIGN:
 *    - Each node = one page
 *    - Minimizes I/O operations
 *    - Buffer pool caching helps
 *    - Internal nodes often cached
 *
 * ============================================================================
 * INTERVIEW QUESTIONS YOU CAN NOW ANSWER:
 * ============================================================================
 *
 * Q1: Why do databases use B+ trees instead of binary search trees?
 * A: B+ trees have high fanout (100+ children vs 2), so tree height is much
 *    smaller. For 1M keys: BST height ~20, B+ tree height ~3. Each level
 *    requires a disk read, so B+ trees need far fewer I/O operations.
 *
 * Q2: What's the difference between B tree and B+ tree?
 * A: B+ tree stores all values in leaves (internal nodes only have keys),
 *    has linked leaves for range scans, and all searches go to leaf level.
 *    This gives better fanout and more predictable performance.
 *
 * Q3: How does a B+ tree stay balanced?
 * A: Through node splitting. When a node becomes full, it splits into two
 *    half-full nodes, and the middle key goes to parent. This propagates
 *    upward recursively. Tree only grows taller when root splits.
 *
 * Q4: Why are range scans efficient in B+ trees?
 * A: Leaves are linked in a list. Find start key (log N), then follow
 *    next_leaf pointers sequentially until end key. No need to go back
 *    to parent nodes. Sequential access is cache-friendly.
 *
 * Q5: What's the fanout of a typical B+ tree node?
 * A: With 4KB pages and 8-byte keys + 4-byte pointers, an internal node
 *    can hold ~340 keys → fanout of 341. For 1M keys, tree height is
 *    log₃₄₁(1M) ≈ 2.4 → only 3 levels!
 *
 * ============================================================================
 * FURTHER READING:
 * ============================================================================
 *
 * 1. Papers:
 *    - "Organization and Maintenance of Large Ordered Indices" (Bayer, 1970)
 *    - "The Ubiquitous B-Tree" (Comer, 1979)
 *    - "Modern B-Tree Techniques" (Graefe, 2011)
 *
 * 2. Books:
 *    - "Database Internals" Ch 2-3: B-Tree variants
 *    - "Database System Concepts" Ch 11: Indexing
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/access/nbtree/
 *    - MySQL InnoDB: storage/innobase/btr/
 *    - SQLite: btree.c
 *
 * ============================================================================
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 * ============================================================================
 *
 * 1. B-LINK TREES:
 *    - Add right-link pointers to internal nodes
 *    - Enables lock-free search
 *    - Better concurrency
 *
 * 2. PREFIX COMPRESSION:
 *    - Compress common key prefixes
 *    - More keys fit per page
 *    - Higher fanout
 *
 * 3. BULK LOADING:
 *    - Build tree bottom-up from sorted data
 *    - Much faster than repeated inserts
 *    - Better initial space utilization
 *
 * 4. LATCH CRABBING:
 *    - Hold minimal locks during traversal
 *    - Release parent latch before acquiring child
 *    - Much better concurrency
 *
 * 5. DEFERRED SPLIT:
 *    - Try redistribution before splitting
 *    - Better space utilization
 *    - Fewer splits
 *
 * ============================================================================
 */
