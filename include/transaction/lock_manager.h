/*
 * ============================================================================
 * FILE: lock_manager.h
 * ============================================================================
 * PURPOSE:
 *   LockManager - Implements Two-Phase Locking (2PL) to provide transaction
 *   isolation. Prevents concurrent transactions from interfering with each
 *   other by controlling access to shared data.
 *
 * WHAT YOU'LL LEARN:
 *   - Two-Phase Locking (2PL) protocol
 *   - Shared vs Exclusive locks
 *   - Lock compatibility and conflict handling
 *   - Deadlock detection using wait-for graphs
 *   - Lock queues and fairness
 *   - Lock upgrade protocol
 *
 * KEY CONCEPTS:
 *
 * 1. LOCKS AND ISOLATION:
 *
 *    WHY LOCKS:
 *      - Multiple transactions accessing same data concurrently
 *      - Without coordination → data corruption, lost updates
 *      - Locks serialize conflicting accesses
 *
 *    EXAMPLE WITHOUT LOCKS:
 *      Time 1: TXN A reads balance=100
 *      Time 2: TXN B reads balance=100
 *      Time 3: TXN A writes balance=150 (added 50)
 *      Time 4: TXN B writes balance=120 (added 20)
 *      Result: balance=120 (lost TXN A's update!)
 *
 *    EXAMPLE WITH LOCKS:
 *      Time 1: TXN A acquires exclusive lock
 *      Time 2: TXN B tries to lock → WAITS
 *      Time 3: TXN A reads, updates, commits, releases lock
 *      Time 4: TXN B acquires lock, sees balance=150
 *      Time 5: TXN B updates to 170
 *      Result: balance=170 (both updates applied correctly)
 *
 * 2. LOCK MODES:
 *
 *    SHARED (S) LOCK:
 *      - Also called "read lock"
 *      - Multiple transactions can hold S locks simultaneously
 *      - Used when reading data
 *      - Prevents writers, allows other readers
 *
 *    EXCLUSIVE (X) LOCK:
 *      - Also called "write lock"
 *      - Only one transaction can hold X lock at a time
 *      - Used when writing data
 *      - Prevents both readers and writers
 *
 *    LOCK COMPATIBILITY MATRIX:
 *
 *              Currently Held Lock
 *                S         X
 *         S      ✓         ✗
 *    Req
 *         X      ✗         ✗
 *
 *    INTERPRETATION:
 *      - S + S = Compatible (multiple readers OK)
 *      - S + X = Conflict (reader blocks writer)
 *      - X + S = Conflict (writer blocks reader)
 *      - X + X = Conflict (writer blocks writer)
 *
 *    EXAMPLE:
 *      TXN 1 holds S lock on key=42
 *      TXN 2 requests S lock on key=42 → GRANTED (compatible)
 *      TXN 3 requests X lock on key=42 → WAITS (conflict)
 *
 * 3. TWO-PHASE LOCKING (2PL):
 *
 *    THE PROTOCOL:
 *
 *      Phase 1: GROWING
 *        - Transaction can acquire locks
 *        - Cannot release any locks
 *        - Lock set grows
 *
 *      Phase 2: SHRINKING
 *        - Transaction can release locks
 *        - Cannot acquire new locks
 *        - Lock set shrinks
 *
 *    WHY IT WORKS:
 *      - Guarantees conflict serializability
 *      - Equivalent to some serial execution order
 *      - No anomalies (dirty reads, lost updates, etc.)
 *
 *    STRICT 2PL (what we implement):
 *      - Hold ALL locks until commit/abort
 *      - Release all locks atomically at end
 *      - Prevents cascading aborts
 *
 *    EXAMPLE:
 *      TXN 1:
 *        Lock S(A)           ← Growing phase
 *        Read A
 *        Lock X(B)           ← Still growing
 *        Write B
 *        COMMIT              ← Release all locks (shrinking)
 *
 *      NOT ALLOWED:
 *        Lock S(A)
 *        Read A
 *        Unlock S(A)         ← Started shrinking
 *        Lock X(B)           ← Can't acquire now! Violates 2PL
 *
 * 4. DEADLOCK:
 *
 *    DEFINITION: Circular wait where no transaction can proceed
 *
 *    EXAMPLE:
 *      TXN 1: Holds lock on A, waiting for lock on B
 *      TXN 2: Holds lock on B, waiting for lock on A
 *      → Deadlock! Neither can proceed.
 *
 *    NECESSARY CONDITIONS (all 4 required):
 *      1. Mutual Exclusion: Locks are exclusive
 *      2. Hold and Wait: Hold locks while waiting for more
 *      3. No Preemption: Can't forcibly take locks
 *      4. Circular Wait: TXN 1 → TXN 2 → ... → TXN 1
 *
 *    DETECTION ALGORITHM:
 *      1. Build wait-for graph
 *         - Nodes = transactions
 *         - Edge A→B = "A is waiting for B to release a lock"
 *      2. Detect cycles using DFS
 *      3. If cycle found → deadlock exists
 *      4. Abort youngest transaction in cycle
 *
 *    EXAMPLE WAIT-FOR GRAPH:
 *      TXN 1 waits for TXN 2
 *      TXN 2 waits for TXN 3
 *      TXN 3 waits for TXN 1
 *
 *      Graph: 1 → 2 → 3 → 1 (cycle detected!)
 *
 *    WHY ABORT YOUNGEST:
 *      - Did less work, cheaper to rollback
 *      - Older transactions closer to completion
 *      - Fairness: older transactions get priority
 *
 * 5. LOCK QUEUE:
 *
 *    PURPOSE: Track lock requests for each resource (key)
 *
 *    STRUCTURE:
 *      - List of LockRequest objects
 *      - Each request: (txn_id, lock_mode, granted)
 *      - Requests processed in FIFO order (fairness)
 *
 *    STATES:
 *      - GRANTED: Lock acquired, transaction can proceed
 *      - WAITING: Conflicts with granted lock, must wait
 *
 *    EXAMPLE:
 *      Key 42's queue:
 *        [TXN 1, S, GRANTED]
 *        [TXN 2, S, GRANTED]   ← Both S locks granted (compatible)
 *        [TXN 3, X, WAITING]   ← Waits for TXNs 1,2 to release
 *        [TXN 4, S, WAITING]   ← Waits for TXN 3 (even though S)
 *
 *      Why TXN 4 waits even though S is compatible with current S locks?
 *        → Fairness: TXN 3 requested first, gets priority
 *        → Prevents writer starvation
 *
 * 6. LOCK UPGRADE:
 *
 *    SCENARIO: Transaction holds S lock, needs to write
 *
 *    PROCESS:
 *      1. Transaction holds S lock on key
 *      2. Wants to modify → needs X lock
 *      3. Upgrade S → X (without releasing and re-acquiring)
 *
 *    WHY SPECIAL HANDLING:
 *      - Can't just release S and acquire X
 *      - Would create window where others can acquire lock
 *      - Violates isolation
 *
 *    DEADLOCK RISK:
 *      TXN 1 holds S(A), wants to upgrade to X(A)
 *      TXN 2 holds S(A), wants to upgrade to X(A)
 *      → Both wait for other to release S lock → DEADLOCK
 *
 *    SOLUTION:
 *      - Allow only ONE upgrade in progress per key
 *      - If upgrade already happening, second upgrade request aborts
 *      - Prevents upgrade deadlocks
 *
 * DESIGN DECISIONS:
 *
 * 1. WHY STRICT 2PL:
 *    - Prevents cascading aborts
 *    - Simpler implementation
 *    - Standard in most databases
 *
 * 2. WHY DEADLOCK DETECTION (not prevention):
 *    - Prevention too restrictive (lock ordering, timeouts)
 *    - Detection allows higher concurrency
 *    - Deadlocks rare in practice
 *
 * 3. WHY ABORT YOUNGEST:
 *    - Minimize wasted work
 *    - Simple to implement
 *    - Avoids starvation of old transactions
 *
 * 4. WHY CONDITION VARIABLES:
 *    - Efficient waiting (no busy-waiting)
 *    - Woken up when lock released
 *    - Low CPU overhead
 *
 * COMPARISON WITH PRODUCTION DATABASES:
 *   - MySQL InnoDB: 2PL with deadlock detection, row-level locks
 *   - PostgreSQL: MVCC + predicate locks (Serializable Snapshot Isolation)
 *   - SQL Server: 2PL with lock escalation (row → page → table)
 *   - Oracle: MVCC, minimal locking (readers don't block writers)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include <unordered_map>
#include <unordered_set>
#include <list>
#include <mutex>
#include <condition_variable>
#include <memory>

namespace minidb {

// ============================================================================
// LOCK REQUEST STRUCTURE
// ============================================================================

/**
 * LockRequest - Represents a single lock request in a queue
 *
 * FIELDS:
 *   - txn_id: Which transaction wants this lock
 *   - lock_mode: SHARED or EXCLUSIVE
 *   - granted: True if lock acquired, false if waiting
 *
 * LIFECYCLE:
 *   1. Created when transaction requests lock
 *   2. Added to lock queue for the key
 *   3. granted=false initially (waiting)
 *   4. When compatible, set granted=true
 *   5. Removed when transaction unlocks
 *
 * EXAMPLE:
 *   LockRequest req(txn_id=42, lock_mode=SHARED);
 *   req.granted = false;  // Initially waiting
 *   // ... later when compatible ...
 *   req.granted = true;   // Now acquired
 */
struct LockRequest {
    txn_id_t txn_id;        // Transaction requesting lock
    LockMode lock_mode;     // SHARED or EXCLUSIVE
    bool granted;           // True if lock acquired, false if waiting

    /**
     * Construct a new lock request
     *
     * @param tid Transaction ID
     * @param mode Lock mode (SHARED or EXCLUSIVE)
     *
     * INITIALIZATION:
     *   - granted starts as false (waiting state)
     *   - Set to true when lock can be granted
     */
    LockRequest(txn_id_t tid, LockMode mode)
        : txn_id(tid), lock_mode(mode), granted(false) {}
};

// ============================================================================
// LOCK REQUEST QUEUE
// ============================================================================

/**
 * LockRequestQueue - Queue of lock requests for a single resource (key)
 *
 * COMPONENTS:
 *
 * 1. request_queue_:
 *    - List of all requests (granted + waiting)
 *    - Processed in FIFO order for fairness
 *    - Granted requests at front, waiting at back
 *
 * 2. cv_ (condition variable):
 *    - Threads wait here when lock not available
 *    - Notified when lock released
 *    - Efficient waiting (no busy-wait)
 *
 * 3. upgrading_:
 *    - True if lock upgrade in progress
 *    - Prevents multiple simultaneous upgrades
 *    - Avoids upgrade deadlock
 *
 * USAGE:
 *   auto queue = lock_table_[key];
 *   queue->request_queue_.push_back(request);
 *   while (!request->granted) {
 *       queue->cv_.wait(lock);  // Wait until granted
 *   }
 *
 * EXAMPLE STATE:
 *   Key=100's queue:
 *     request_queue_ = [
 *       {txn=1, mode=S, granted=true},   ← Currently holding
 *       {txn=2, mode=S, granted=true},   ← Currently holding
 *       {txn=3, mode=X, granted=false},  ← Waiting
 *       {txn=4, mode=S, granted=false}   ← Waiting (fairness)
 *     ]
 *     upgrading_ = false
 */
class LockRequestQueue {
public:
    /**
     * List of lock requests for this key
     *
     * ORDERING:
     *   - Front → oldest requests (granted first)
     *   - Back → newest requests (waiting)
     *   - Maintains fairness (FIFO)
     */
    std::list<std::shared_ptr<LockRequest>> request_queue_;

    /**
     * Condition variable for waiting threads
     *
     * USAGE:
     *   - Threads wait when lock unavailable
     *   - Notified when lock released
     *   - Multiple threads can wait simultaneously
     */
    std::condition_variable cv_;

    /**
     * True if a lock upgrade is in progress
     *
     * PURPOSE:
     *   - Prevent multiple simultaneous upgrades
     *   - Avoids upgrade deadlock scenario
     *
     * EXAMPLE:
     *   TXN 1 holds S, requests upgrade to X
     *   upgrading_ = true
     *   TXN 2 holds S, requests upgrade to X
     *   → Sees upgrading_=true → Abort TXN 2
     */
    bool upgrading_;

    LockRequestQueue() : upgrading_(false) {}
};

// ============================================================================
// LOCK MANAGER CLASS
// ============================================================================

/**
 * LockManager - Implements Two-Phase Locking with deadlock detection
 *
 * RESPONSIBILITIES:
 *   - Grant locks to transactions (S or X mode)
 *   - Maintain lock queues for each key
 *   - Detect and resolve deadlocks
 *   - Ensure lock compatibility
 *   - Provide fairness (FIFO queuing)
 *
 * LOCK COMPATIBILITY MATRIX:
 *
 *           Currently Held
 *              S    X
 *         S    Y    N
 *    Req
 *         X    N    N
 *
 *   Y = Compatible (grant immediately if no waiters ahead)
 *   N = Conflict (must wait)
 *
 * DEADLOCK DETECTION:
 *   - Uses wait-for graph (txn → txn edges)
 *   - Detects cycles using DFS
 *   - Aborts youngest transaction in cycle
 *
 * THREAD SAFETY:
 *   - Protected by global latch_
 *   - Condition variables for efficient waiting
 *
 * EXAMPLE USAGE:
 *   // Transaction wants to read key 42
 *   if (!lock_mgr->lockKey(txn_id, 42, LockMode::SHARED)) {
 *       // Deadlock detected, abort transaction
 *   }
 *   // ... perform read ...
 *   lock_mgr->unlockKey(txn_id, 42);
 */
class LockManager {
public:
    LockManager() = default;
    ~LockManager() = default;

    // Disable copy and move - lock manager is singleton
    LockManager(const LockManager&) = delete;
    LockManager& operator=(const LockManager&) = delete;

    // ========================================================================
    // PUBLIC LOCK OPERATIONS
    // ========================================================================

    /**
     * Acquire a lock on a key
     *
     * @param txn_id Transaction ID requesting the lock
     * @param key The key to lock
     * @param lock_mode Lock mode (SHARED or EXCLUSIVE)
     * @return True if lock acquired, false if deadlock detected
     *
     * ALGORITHM:
     *   1. Create LockRequest for this transaction
     *   2. Add to key's lock queue
     *   3. Check compatibility with granted locks
     *   4. If compatible:
     *        → Grant lock immediately (granted=true)
     *   5. Else:
     *        → Add to wait-for graph
     *        → Check for deadlock
     *        → If deadlock: return false (abort)
     *        → Else: Wait on condition variable
     *   6. When woken up, lock is granted
     *
     * EXAMPLES:
     *
     *   Example 1: Grant immediately
     *     Key 10: [TXN 1, S, granted]
     *     TXN 2 requests S lock on 10
     *     → S compatible with S → Grant immediately
     *
     *   Example 2: Must wait
     *     Key 20: [TXN 1, X, granted]
     *     TXN 2 requests S lock on 20
     *     → S incompatible with X → Wait
     *
     *   Example 3: Deadlock
     *     TXN 1 holds X(A), requests X(B)
     *     TXN 2 holds X(B), requests X(A)
     *     → Cycle detected → Abort younger transaction
     *
     * BLOCKING: Yes (waits if lock not available)
     * TIME COMPLEXITY: O(1) best case, O(n) worst case (deadlock detection)
     */
    bool lockKey(txn_id_t txn_id, int64_t key, LockMode lock_mode);

    /**
     * Release a lock on a key
     *
     * @param txn_id Transaction ID releasing the lock
     * @param key The key to unlock
     * @return True if lock was held and released, false otherwise
     *
     * ALGORITHM:
     *   1. Find key's lock queue
     *   2. Find and remove this transaction's request
     *   3. Remove from txn_locks_ tracking map
     *   4. Remove from wait-for graph
     *   5. Try to grant waiting locks (grantLocks)
     *   6. Notify waiting threads (cv_.notify_all)
     *
     * SIDE EFFECTS:
     *   - Other waiting transactions may be granted locks
     *   - Waiting threads woken up via condition variable
     *
     * EXAMPLE:
     *   Before:
     *     Key 10: [TXN 1, S, granted], [TXN 2, X, waiting]
     *   Call: unlockKey(txn_id=1, key=10)
     *   After:
     *     Key 10: [TXN 2, X, granted]  ← TXN 2 granted
     *
     * TIME COMPLEXITY: O(n) where n = queue length
     */
    bool unlockKey(txn_id_t txn_id, int64_t key);

    /**
     * Release all locks held by a transaction
     *
     * @param txn_id Transaction ID
     *
     * USAGE:
     *   - Called at commit time (strict 2PL)
     *   - Called at abort time (rollback)
     *   - Releases locks atomically
     *
     * ALGORITHM:
     *   1. Look up all keys locked by this transaction
     *   2. For each key, call unlockKey()
     *   3. Clear txn_locks_ entry
     *
     * EXAMPLE:
     *   TXN 1 holds locks on keys [10, 20, 30]
     *   Call: unlockAll(txn_id=1)
     *   → Unlocks key 10
     *   → Unlocks key 20
     *   → Unlocks key 30
     *   → Other transactions may now acquire these locks
     *
     * TIME COMPLEXITY: O(k) where k = number of locks held
     */
    void unlockAll(txn_id_t txn_id);

    /**
     * Upgrade a lock from SHARED to EXCLUSIVE
     *
     * @param txn_id Transaction ID
     * @param key The key to upgrade lock on
     * @return True if upgraded, false if deadlock or already upgrading
     *
     * WHY NEEDED:
     *   Transaction reads data (S lock)
     *   Then decides to modify (needs X lock)
     *   Can't just unlock and re-lock (would lose isolation)
     *
     * ALGORITHM:
     *   1. Check if transaction holds S lock on key
     *   2. Check if another upgrade in progress (upgrading_ flag)
     *      → If yes, abort (prevent upgrade deadlock)
     *   3. Set upgrading_ = true
     *   4. Wait until only holder of any lock
     *   5. Change lock mode S → X
     *   6. Set upgrading_ = false
     *   7. Grant lock
     *
     * UPGRADE DEADLOCK PREVENTION:
     *   TXN 1 holds S(A), wants upgrade to X(A)
     *   TXN 2 holds S(A), wants upgrade to X(A)
     *   → Second upgrade sees upgrading_=true → Abort
     *
     * EXAMPLE:
     *   Before:
     *     Key 10: [TXN 1, S, granted], [TXN 2, S, granted]
     *   TXN 1 calls upgradeLock(1, 10)
     *   → Wait for TXN 2 to release S lock
     *   → Change TXN 1's lock to X
     *   After:
     *     Key 10: [TXN 1, X, granted]
     *
     * BLOCKING: Yes (waits for other S locks to release)
     * TIME COMPLEXITY: O(n) where n = queue length
     */
    bool upgradeLock(txn_id_t txn_id, int64_t key);

private:
    // ========================================================================
    // PRIVATE HELPER METHODS
    // ========================================================================

    /**
     * Check if a lock request is compatible with granted locks
     *
     * @param granted_list List of currently granted lock requests
     * @param request_mode Lock mode being requested
     * @return True if compatible (can grant), false if conflict
     *
     * COMPATIBILITY RULES:
     *   - SHARED + SHARED = Compatible
     *   - SHARED + EXCLUSIVE = Conflict
     *   - EXCLUSIVE + SHARED = Conflict
     *   - EXCLUSIVE + EXCLUSIVE = Conflict
     *
     * ALGORITHM:
     *   for each granted request in granted_list:
     *       if (granted.mode == EXCLUSIVE || request_mode == EXCLUSIVE)
     *           return false  // Any X lock conflicts
     *   return true  // Only S locks, compatible
     *
     * EXAMPLE 1:
     *   granted_list = [S, S, S]
     *   request_mode = S
     *   → return true (all shared, compatible)
     *
     * EXAMPLE 2:
     *   granted_list = [S, S]
     *   request_mode = X
     *   → return false (X conflicts with S)
     *
     * TIME COMPLEXITY: O(n) where n = number of granted locks
     */
    bool isCompatible(const std::list<std::shared_ptr<LockRequest>>& granted_list,
                     LockMode request_mode);

    /**
     * Grant locks that can be granted in the queue
     *
     * @param key The key whose queue to process
     *
     * PURPOSE:
     *   - After a lock released, try granting waiting locks
     *   - Process queue in FIFO order (fairness)
     *   - Stop when hit incompatible lock
     *
     * ALGORITHM:
     *   for each request in queue (in order):
     *       if (request.granted)
     *           continue  // Already granted
     *       if (isCompatible(granted_locks, request.mode))
     *           request.granted = true
     *           notify_all()  // Wake up waiting thread
     *       else
     *           break  // Can't grant this one, stop
     *
     * WHY STOP AT FIRST CONFLICT:
     *   - Maintain FIFO fairness
     *   - Prevent starvation
     *   - If TXN 3 waiting for X, don't grant S to TXN 4 behind it
     *
     * EXAMPLE:
     *   Before: [TXN 1, S, granted], [TXN 2, X, waiting], [TXN 3, S, waiting]
     *   TXN 1 unlocks
     *   grantLocks(key):
     *     → Grant X to TXN 2 (compatible now)
     *     → Don't grant S to TXN 3 (fairness - TXN 2 was first)
     *   After: [TXN 2, X, granted], [TXN 3, S, waiting]
     *
     * TIME COMPLEXITY: O(n) where n = queue length
     */
    void grantLocks(int64_t key);

    /**
     * Detect deadlock using wait-for graph
     *
     * @param txn_id Transaction ID to check for deadlock
     * @return True if deadlock detected, false otherwise
     *
     * ALGORITHM:
     *   1. Build wait-for graph (buildWaitForGraph)
     *   2. Run DFS from txn_id
     *   3. If cycle found → deadlock
     *   4. Else → no deadlock
     *
     * WAIT-FOR GRAPH:
     *   - Nodes = transactions
     *   - Edge A→B = "A is waiting for B to release a lock"
     *
     * CYCLE = DEADLOCK:
     *   TXN 1 → TXN 2 → TXN 3 → TXN 1
     *   (Each waiting for next, circular dependency)
     *
     * EXAMPLE:
     *   TXN 1 holds X(A), waits for X(B) held by TXN 2
     *   TXN 2 holds X(B), waits for X(A) held by TXN 1
     *   Graph: 1 → 2 → 1 (cycle!)
     *   → detectDeadlock(1) returns true
     *
     * WHEN CALLED:
     *   - Before blocking on a lock request
     *   - If deadlock detected, abort transaction instead of waiting
     *
     * TIME COMPLEXITY: O(V + E) where V=txns, E=wait edges
     */
    bool detectDeadlock(txn_id_t txn_id);

    /**
     * Build wait-for graph from current lock state
     *
     * @return Map: txn_id → set of txn_ids it's waiting for
     *
     * ALGORITHM:
     *   for each key in lock_table_:
     *       granted_txns = {txns with granted locks}
     *       waiting_txns = {txns with waiting locks}
     *       for each waiting_txn:
     *           graph[waiting_txn] = granted_txns
     *           (waiting_txn waits for all granted_txns)
     *
     * EXAMPLE:
     *   Key 10: [TXN 1, X, granted], [TXN 2, S, waiting]
     *   Key 20: [TXN 2, X, granted], [TXN 1, S, waiting]
     *
     *   Graph:
     *     TXN 1 → {TXN 2}  (waits for TXN 2 on key 20)
     *     TXN 2 → {TXN 1}  (waits for TXN 1 on key 10)
     *
     *   Cycle: TXN 1 → TXN 2 → TXN 1 (DEADLOCK!)
     *
     * TIME COMPLEXITY: O(K * Q) where K=keys, Q=avg queue length
     */
    std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>> buildWaitForGraph();

    /**
     * DFS for cycle detection in wait-for graph
     *
     * @param node Current transaction in DFS
     * @param graph Wait-for graph
     * @param visited Set of visited nodes
     * @param rec_stack Recursion stack (path from start to current)
     * @return True if cycle found, false otherwise
     *
     * ALGORITHM (Standard DFS cycle detection):
     *   mark node as visited
     *   add node to rec_stack
     *
     *   for each neighbor in graph[node]:
     *       if neighbor in rec_stack:
     *           return true  // Back edge = cycle!
     *       if neighbor not visited:
     *           if hasCycle(neighbor):
     *               return true
     *
     *   remove node from rec_stack
     *   return false
     *
     * WHY rec_stack:
     *   - visited tracks globally explored nodes
     *   - rec_stack tracks current path
     *   - If see node in rec_stack → found cycle
     *
     * EXAMPLE:
     *   Graph: 1→2, 2→3, 3→1
     *   hasCycle(1):
     *     rec_stack=[1]
     *     visit 2:
     *       rec_stack=[1,2]
     *       visit 3:
     *         rec_stack=[1,2,3]
     *         neighbor=1 is in rec_stack!
     *         → return true (CYCLE)
     *
     * TIME COMPLEXITY: O(V + E) where V=nodes, E=edges
     */
    bool hasCycle(txn_id_t node,
                 const std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>>& graph,
                 std::unordered_set<txn_id_t>& visited,
                 std::unordered_set<txn_id_t>& rec_stack);

    // ========================================================================
    // PRIVATE MEMBER VARIABLES
    // ========================================================================

    /**
     * Lock table: maps key → lock request queue
     *
     * STRUCTURE:
     *   lock_table_[42] → LockRequestQueue for key 42
     *
     * USAGE:
     *   - Look up queue for a key
     *   - If no entry, key has never been locked
     *   - Create queue on first lock request
     *
     * EXAMPLE:
     *   lock_table_[10] → queue with [TXN 1, S], [TXN 2, S]
     *   lock_table_[20] → queue with [TXN 1, X]
     */
    std::unordered_map<int64_t, std::shared_ptr<LockRequestQueue>> lock_table_;

    /**
     * Track what locks each transaction holds
     *
     * PURPOSE: Efficiently find all locks held by a transaction
     *
     * STRUCTURE:
     *   txn_locks_[txn_id] → set of keys locked by txn_id
     *
     * USAGE:
     *   - unlockAll(txn_id): iterate over txn_locks_[txn_id]
     *   - Check if transaction holds any locks
     *
     * EXAMPLE:
     *   txn_locks_[1] = {10, 20, 30}  ← TXN 1 holds locks on 3 keys
     *   txn_locks_[2] = {40}          ← TXN 2 holds lock on 1 key
     */
    std::unordered_map<txn_id_t, std::unordered_set<int64_t>> txn_locks_;

    /**
     * Global latch (mutex) protecting lock manager state
     *
     * CRITICAL SECTIONS:
     *   - lockKey() - modifying lock queues
     *   - unlockKey() - modifying lock queues
     *   - unlockAll() - modifying multiple queues
     *   - upgradeLock() - modifying lock mode
     *
     * GRANULARITY:
     *   - Coarse-grained (one lock for entire manager)
     *   - Simpler but lower concurrency
     *   - Production: fine-grained (per-key latches)
     */
    std::mutex latch_;

    /**
     * Wait-for graph: txn_id → set of txn_ids it's waiting for
     *
     * PURPOSE: Deadlock detection
     *
     * MAINTAINED BY:
     *   - lockKey() adds edges when transaction waits
     *   - unlockKey() removes edges when lock released
     *
     * USAGE:
     *   - detectDeadlock() searches for cycles
     *   - Edge A→B means "A waiting for B to release lock"
     *
     * EXAMPLE:
     *   wait_for_[1] = {2, 3}  ← TXN 1 waits for TXNs 2 and 3
     *   wait_for_[2] = {3}     ← TXN 2 waits for TXN 3
     */
    std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>> wait_for_;
};

// ============================================================================
// LEARNING NOTES
// ============================================================================

/*
 * KEY TAKEAWAYS:
 *
 * 1. Locks prevent concurrent transactions from interfering
 *    - Shared locks allow multiple readers
 *    - Exclusive locks ensure single writer
 *    - Compatibility matrix defines conflicts
 *
 * 2. Two-Phase Locking guarantees serializability
 *    - Growing phase: acquire locks
 *    - Shrinking phase: release locks
 *    - Can't acquire after releasing (prevents anomalies)
 *
 * 3. Strict 2PL holds locks until commit/abort
 *    - Simplifies implementation
 *    - Prevents cascading aborts
 *    - Standard in most databases
 *
 * 4. Deadlock detection uses wait-for graphs
 *    - Build graph of waiting relationships
 *    - Cycle = deadlock
 *    - Abort youngest transaction to resolve
 *
 * 5. Lock queues ensure fairness
 *    - FIFO ordering prevents starvation
 *    - Condition variables for efficient waiting
 *    - Grant locks when compatible
 *
 * INTERVIEW QUESTIONS (Try to answer before looking up!):
 *
 * 1. Why can't two transactions both hold exclusive locks on same key?
 *    Hint: What could go wrong if both can write simultaneously?
 *
 * 2. What's the difference between 2PL and strict 2PL?
 *    Hint: When are locks released?
 *
 * 3. Can deadlock occur with only shared locks?
 *    Hint: S locks are compatible - can multiple txns hold them?
 *
 * 4. Why abort the youngest transaction in a deadlock?
 *    Hint: Which has done less work?
 *
 * 5. What anomaly does 2PL prevent that snapshot isolation doesn't?
 *    Hint: Write skew - two txns both read, then write based on reads
 *
 * 6. Why is lock upgrade deadlock possible?
 *    Hint: Two txns both hold S, both want X - who goes first?
 *
 * 7. What happens if we grant locks out of order (not FIFO)?
 *    Hint: Starvation - a transaction might never get lock
 *
 * 8. Why use condition variables instead of busy-waiting?
 *    Hint: CPU usage when lock unavailable
 *
 * 9. Could we prevent all deadlocks by ordering lock requests?
 *    Hint: Lock keys in sorted order - what's the problem?
 *
 * 10. What's the trade-off between lock granularity (row vs table)?
 *     Hint: Fine-grained = more concurrency, more overhead
 *
 * FURTHER READING:
 *
 * 1. Research Papers:
 *    - "The Notion of Consistency and Predicate Locks" (Eswaran et al., 1976)
 *      → Original 2PL paper
 *    - "Deadlock Detection in Distributed Databases" (Obermarck, 1982)
 *      → Wait-for graph algorithms
 *    - "Granularity of Locks in a Shared Database" (Gray et al., 1975)
 *      → Lock escalation, hierarchical locking
 *
 * 2. Textbooks:
 *    - Database Systems: The Complete Book (Garcia-Molina et al.)
 *      → Chapter 18.3 (Locking), 18.4 (Deadlocks)
 *    - Transaction Processing (Gray & Reuter)
 *      → Chapter 7 (Isolation Concepts)
 *
 * 3. Source Code:
 *    - PostgreSQL: src/backend/storage/lmgr/lock.c
 *      → Lock manager implementation
 *    - MySQL InnoDB: storage/innobase/lock/lock0lock.cc
 *      → Row-level locking with deadlock detection
 *
 * 4. Blog Posts:
 *    - "Understanding Locking in PostgreSQL" (depesz.com)
 *      → Real-world locking behavior
 *    - "Deadlock Graphs in MySQL" (percona.com)
 *      → Visualizing deadlocks
 *
 * PRODUCTION OPTIMIZATIONS NOT IMPLEMENTED:
 *
 * 1. Fine-Grained Latching:
 *    - Per-key latches instead of global latch_
 *    - Much higher concurrency
 *    - More complex to implement
 *
 * 2. Lock Escalation:
 *    - Start with row locks
 *    - Escalate to page/table locks if too many
 *    - Reduces lock manager overhead
 *
 * 3. Lock Timeout:
 *    - Abort transaction if waits too long
 *    - Alternative to deadlock detection
 *    - Simpler but less efficient
 *
 * 4. Predicate Locks:
 *    - Lock ranges (e.g., "salary > 50000")
 *    - Prevents phantom reads
 *    - Required for true SERIALIZABLE
 *
 * 5. Intent Locks:
 *    - Hierarchical locking (table → page → row)
 *    - Check compatibility at table level
 *    - Avoids scanning all row locks
 *
 * 6. Lock-Free Structures:
 *    - Use atomic operations for lock table
 *    - Higher concurrency
 *    - More complex implementation
 *
 * 7. Batched Lock Acquisition:
 *    - Sort locks before acquiring
 *    - Reduces deadlock probability
 *    - Used in distributed transactions
 */

} // namespace minidb
// deadlock: added abort-youngest policy for victim selection
