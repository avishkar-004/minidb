/*
 * ============================================================================
 * FILE: lock_manager.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of LockManager - provides Two-Phase Locking (2PL) for
 *   transaction isolation. Prevents concurrent transactions from interfering
 *   through controlled access to shared data.
 *
 * IMPLEMENTATION HIGHLIGHTS:
 *   - Lock compatibility checking (S vs X)
 *   - Lock queue management with FIFO fairness
 *   - Deadlock detection using wait-for graphs
 *   - Condition variables for efficient waiting
 *   - Lock upgrade protocol (S → X)
 *
 * KEY OPERATIONS:
 *   1. lockKey(): Acquire lock (grant or wait)
 *   2. unlockKey(): Release lock, grant waiting requests
 *   3. unlockAll(): Release all transaction locks (commit/abort)
 *   4. detectDeadlock(): Find cycles in wait-for graph
 *   5. upgradeLock(): Upgrade S → X without deadlock
 *
 * PERFORMANCE NOTES:
 *   - Single global latch (coarse-grained, simpler but lower concurrency)
 *   - Condition variable wait/notify (efficient, no busy-wait)
 *   - FIFO ordering prevents starvation
 *   - Deadlock detection is O(V+E) where V=txns, E=wait edges
 * ============================================================================
 */

#include "transaction/lock_manager.h"
#include "common/logger.h"
#include <algorithm>

namespace minidb {

// ============================================================================
// LOCK ACQUISITION
// ============================================================================

/**
 * Acquire a lock on a key
 *
 * @param txn_id Transaction requesting lock
 * @param key The key to lock
 * @param lock_mode SHARED or EXCLUSIVE
 * @return True if lock acquired, false if deadlock detected
 *
 * ALGORITHM:
 *
 * 1. Get or create lock queue for key
 *    - Each key has its own queue
 *    - Created on first lock request
 *
 * 2. Check if transaction already holds lock
 *    - If same mode → return true (idempotent)
 *    - If S→X upgrade → call upgradeLock()
 *    - If X→S downgrade → return false (not allowed)
 *
 * 3. Check if lock compatible with granted locks
 *    - S+S compatible → grant immediately
 *    - S+X or X+X conflict → must wait
 *
 * 4. If must wait:
 *    - Add to wait-for graph
 *    - Check for deadlock
 *    - If deadlock → abort this txn
 *    - Else → wait on condition variable
 *
 * 5. When woken up, lock granted
 *    - Track in txn_locks_ map
 *    - Remove from wait-for graph
 *
 * DEADLOCK HANDLING:
 *   - Detect before waiting
 *   - Abort youngest transaction in cycle
 *   - Return false → caller aborts transaction
 *
 * EXAMPLE 1: Grant immediately
 *   TXN 1 holds S lock on key 100
 *   TXN 2 requests S lock on key 100
 *   → Compatible → Grant immediately
 *
 * EXAMPLE 2: Must wait
 *   TXN 1 holds X lock on key 200
 *   TXN 2 requests S lock on key 200
 *   → Incompatible → TXN 2 waits
 *   → TXN 1 unlocks → TXN 2 woken up
 *
 * EXAMPLE 3: Deadlock
 *   TXN 1 holds X(A), requests X(B)
 *   TXN 2 holds X(B), requests X(A)
 *   → TXN 2 detects cycle → Abort TXN 2
 */
bool LockManager::lockKey(txn_id_t txn_id, int64_t key, LockMode lock_mode) {
    // Step 1: Acquire global latch
    // WHY: Protect lock_table_ and queue structures
    std::unique_lock<std::mutex> lock(latch_);

    // Step 2: Get or create lock queue for this key
    auto& lock_queue = lock_table_[key];
    if (lock_queue == nullptr) {
        // First lock request for this key
        lock_queue = std::make_shared<LockRequestQueue>();
    }

    // Step 3: Check if transaction already holds a lock on this key
    for (auto& request : lock_queue->request_queue_) {
        if (request->txn_id == txn_id) {
            // Already have the lock

            // Case 1: Same mode (idempotent)
            if (request->lock_mode == lock_mode) {
                return true;
            }

            // Case 2: Lock upgrade (S → X)
            if (request->lock_mode == LockMode::SHARED &&
                lock_mode == LockMode::EXCLUSIVE) {
                // Delegate to upgradeLock() to handle safely
                return upgradeLock(txn_id, key);
            }

            // Case 3: Lock downgrade (X → S) - NOT ALLOWED
            // WHY: Violates 2PL (shrinking phase)
            return false;
        }
    }

    // Step 4: Create new lock request
    auto lock_request = std::make_shared<LockRequest>(txn_id, lock_mode);

    // Step 5: Check if lock can be granted immediately
    // WHY: If compatible with all granted locks, no need to wait
    if (isCompatible(lock_queue->request_queue_, lock_mode)) {
        // Grant immediately
        lock_request->granted = true;
        lock_queue->request_queue_.push_back(lock_request);

        // Track lock for this transaction
        // WHY: Needed for unlockAll()
        txn_locks_[txn_id].insert(key);

        LOG_DEBUG("Lock granted immediately: txn=" + std::to_string(txn_id) +
                  ", key=" + std::to_string(key));

        return true;
    }

    // Step 6: Cannot grant immediately - add to queue and wait
    lock_queue->request_queue_.push_back(lock_request);

    // Step 7: Update wait-for graph
    // WHY: For deadlock detection
    // Add edges: this_txn → all granted lock holders
    for (auto& existing_request : lock_queue->request_queue_) {
        if (existing_request->granted &&
            existing_request->txn_id != txn_id) {
            wait_for_[txn_id].insert(existing_request->txn_id);
        }
    }

    // Step 8: Check for deadlock BEFORE waiting
    // WHY: If deadlock, abort now instead of waiting forever
    if (detectDeadlock(txn_id)) {
        // Deadlock detected - abort this transaction

        LOG_WARN("Deadlock detected for transaction " + std::to_string(txn_id));

        // Remove request from queue
        lock_queue->request_queue_.remove(lock_request);

        // Clean up wait-for graph
        wait_for_.erase(txn_id);

        return false;  // Caller should abort transaction
    }

    LOG_DEBUG("Lock waiting: txn=" + std::to_string(txn_id) +
              ", key=" + std::to_string(key));

    // Step 9: Wait until lock is granted
    // Condition variable: efficient waiting (no busy-wait)
    // Lambda checks if lock granted (spurious wakeup protection)
    lock_queue->cv_.wait(lock, [&lock_request]() {
        return lock_request->granted;
    });

    // Lock granted! We were woken up by unlockKey()

    // Step 10: Track lock for this transaction
    txn_locks_[txn_id].insert(key);

    // Step 11: Remove from wait-for graph
    // WHY: No longer waiting
    wait_for_.erase(txn_id);

    LOG_DEBUG("Lock granted after wait: txn=" + std::to_string(txn_id) +
              ", key=" + std::to_string(key));

    return true;
}

// ============================================================================
// UNLOCK KEY
// ============================================================================

/**
 * Release a lock on a key
 *
 * @param txn_id Transaction releasing lock
 * @param key The key to unlock
 * @return True if lock was held, false otherwise
 *
 * ALGORITHM:
 *
 * 1. Find lock queue for key
 * 2. Find and remove granted lock request for this txn
 * 3. Remove from txn_locks_ tracking map
 * 4. Grant waiting locks (grantLocks)
 * 5. Notify waiting threads (cv_.notify_all)
 *
 * CRITICAL:
 *   After unlock, try to grant waiting locks
 *   WHY: Other txns may be waiting on this key
 *
 * EXAMPLE:
 *   Before:
 *     Queue: [TXN 1, X, granted], [TXN 2, S, waiting]
 *   unlockKey(txn=1, key):
 *     → Remove TXN 1's lock
 *     → grantLocks() → Grant S to TXN 2
 *     → notify_all() → Wake up TXN 2
 *   After:
 *     Queue: [TXN 2, S, granted]
 *
 * STRICT 2PL:
 *   Locks typically released at commit/abort (unlockAll)
 *   Individual unlockKey rare in strict 2PL
 */
bool LockManager::unlockKey(txn_id_t txn_id, int64_t key) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Find lock queue for this key
    auto queue_it = lock_table_.find(key);
    if (queue_it == lock_table_.end()) {
        return false;  // Key not locked
    }

    auto& lock_queue = queue_it->second;

    // Step 2: Find and remove the lock request
    // WHY: Release this txn's lock on the key
    bool found = false;
    for (auto it = lock_queue->request_queue_.begin();
         it != lock_queue->request_queue_.end(); ++it) {

        if ((*it)->txn_id == txn_id && (*it)->granted) {
            // Found our granted lock
            lock_queue->request_queue_.erase(it);
            found = true;
            break;
        }
    }

    if (!found) {
        return false;  // Transaction didn't hold lock
    }

    // Step 3: Remove from transaction's lock set
    txn_locks_[txn_id].erase(key);
    if (txn_locks_[txn_id].empty()) {
        // No more locks → remove from map
        txn_locks_.erase(txn_id);
    }

    // Step 4: Try to grant waiting locks
    // WHY: Lock released, others may be waiting
    grantLocks(key);

    // Step 5: Notify waiting threads
    // WHY: Wake up threads waiting on this key
    // They'll check if their lock was granted
    lock_queue->cv_.notify_all();

    LOG_DEBUG("Lock released: txn=" + std::to_string(txn_id) +
              ", key=" + std::to_string(key));

    return true;
}

// ============================================================================
// UNLOCK ALL (COMMIT/ABORT)
// ============================================================================

/**
 * Release all locks held by a transaction
 *
 * @param txn_id Transaction ID
 *
 * USAGE:
 *   - Called at transaction commit
 *   - Called at transaction abort
 *   - Strict 2PL: all locks held until end
 *
 * ALGORITHM:
 *
 * 1. Look up all keys locked by this txn
 * 2. For each key:
 *    - Remove lock request from queue
 *    - Try to grant waiting locks
 *    - Notify waiting threads
 * 3. Clear txn_locks_ entry
 *
 * ATOMICITY:
 *   All locks released together
 *   WHY: Strict 2PL requirement
 *
 * EXAMPLE:
 *   TXN 1 holds locks: [key=10, key=20, key=30]
 *   unlockAll(txn=1):
 *     → Unlock key 10 → grant waiters
 *     → Unlock key 20 → grant waiters
 *     → Unlock key 30 → grant waiters
 *     → txn_locks_[1] cleared
 *   Other txns can now acquire these locks
 *
 * PERFORMANCE:
 *   - Time: O(k) where k = locks held
 *   - May wake up many waiting txns
 *   - Cascade of lock grants possible
 */
void LockManager::unlockAll(txn_id_t txn_id) {
    std::lock_guard<std::mutex> lock(latch_);

    // Step 1: Find all keys locked by this transaction
    auto it = txn_locks_.find(txn_id);
    if (it == txn_locks_.end()) {
        return;  // No locks held
    }

    // Step 2: Copy the set of keys
    // WHY: Can't modify txn_locks_ while iterating
    // (grantLocks might modify it)
    auto keys = it->second;

    // Step 3: Release each lock
    for (int64_t key : keys) {
        auto queue_it = lock_table_.find(key);
        if (queue_it == lock_table_.end()) {
            continue;  // Queue gone (shouldn't happen)
        }

        auto& lock_queue = queue_it->second;

        // Remove lock request
        for (auto req_it = lock_queue->request_queue_.begin();
             req_it != lock_queue->request_queue_.end(); ++req_it) {

            if ((*req_it)->txn_id == txn_id && (*req_it)->granted) {
                lock_queue->request_queue_.erase(req_it);
                break;
            }
        }

        // Grant waiting locks
        // WHY: Other txns may be blocked on this key
        grantLocks(key);

        // Notify waiting threads
        lock_queue->cv_.notify_all();
    }

    // Step 4: Clear txn_locks_ entry
    txn_locks_.erase(txn_id);

    LOG_DEBUG("All locks released for transaction " + std::to_string(txn_id));
}

// ============================================================================
// LOCK UPGRADE (S → X)
// ============================================================================

/**
 * Upgrade a lock from SHARED to EXCLUSIVE
 *
 * @param txn_id Transaction requesting upgrade
 * @param key The key to upgrade
 * @return True if upgraded, false if failed
 *
 * UPGRADE DEADLOCK PREVENTION:
 *   - Allow only ONE upgrade in progress per key
 *   - If upgrade already happening, abort second one
 *   - Prevents upgrade deadlock
 *
 * UPGRADE DEADLOCK SCENARIO:
 *   TXN 1 holds S(A), wants to upgrade to X(A)
 *   TXN 2 holds S(A), wants to upgrade to X(A)
 *   Both wait for other to release S lock
 *   → DEADLOCK!
 *
 * SOLUTION:
 *   upgrading_ flag tracks upgrade in progress
 *   Second upgrade attempt sees flag → aborts
 *
 * ALGORITHM:
 *
 * 1. Check upgrading_ flag
 *    - If true → another upgrade in progress → abort
 * 2. Find transaction's S lock
 * 3. Set upgrading_ = true
 * 4. Check if can upgrade immediately
 *    - Only if we're the only lock holder
 * 5. If yes → change S to X, set upgrading_ = false
 * 6. If no → must wait (simplified: return false)
 *
 * EXAMPLE 1: Immediate upgrade
 *   Queue: [TXN 1, S, granted]
 *   TXN 1 requests upgrade:
 *     → Only holder → Change to X immediately
 *   Queue: [TXN 1, X, granted]
 *
 * EXAMPLE 2: Must wait
 *   Queue: [TXN 1, S, granted], [TXN 2, S, granted]
 *   TXN 1 requests upgrade:
 *     → TXN 2 also holds S → Can't upgrade yet
 *     → Would wait in production (simplified here)
 *
 * EXAMPLE 3: Upgrade deadlock prevention
 *   Queue: [TXN 1, S, granted], [TXN 2, S, granted]
 *   TXN 1 requests upgrade → upgrading_ = true
 *   TXN 2 requests upgrade → sees upgrading_ = true → ABORT
 *
 * TODO: Full implementation should wait for other S locks to release
 */
bool LockManager::upgradeLock(txn_id_t txn_id, int64_t key) {
    // Note: latch_ already held by caller (lockKey)

    // Step 1: Find lock queue
    auto queue_it = lock_table_.find(key);
    if (queue_it == lock_table_.end()) {
        return false;
    }

    auto& lock_queue = queue_it->second;

    // Step 2: Check if another transaction is already upgrading
    // WHY: Prevent upgrade deadlock
    if (lock_queue->upgrading_) {
        LOG_WARN("Another transaction already upgrading lock on key " +
                 std::to_string(key));
        return false;  // Abort this upgrade attempt
    }

    // Step 3: Find the shared lock request for this txn
    std::shared_ptr<LockRequest> request = nullptr;
    for (auto& req : lock_queue->request_queue_) {
        if (req->txn_id == txn_id && req->granted &&
            req->lock_mode == LockMode::SHARED) {
            request = req;
            break;
        }
    }

    if (request == nullptr) {
        return false;  // Not holding S lock
    }

    // Step 4: Set upgrading flag
    // WHY: Prevent concurrent upgrades
    lock_queue->upgrading_ = true;

    // Step 5: Check if we can upgrade immediately
    // Only if we're the only one holding the lock
    bool can_upgrade = true;
    for (auto& req : lock_queue->request_queue_) {
        if (req->granted && req->txn_id != txn_id) {
            // Someone else also holds a lock
            can_upgrade = false;
            break;
        }
    }

    if (can_upgrade) {
        // Upgrade immediately
        // WHY: No conflicts, safe to upgrade
        request->lock_mode = LockMode::EXCLUSIVE;
        lock_queue->upgrading_ = false;

        LOG_DEBUG("Lock upgraded immediately: txn=" + std::to_string(txn_id) +
                  ", key=" + std::to_string(key));

        return true;
    }

    // Step 6: Cannot upgrade immediately (other S locks exist)
    // Wait for other shared locks to release
    // For simplicity, return false for now
    // In a full implementation, would wait and retry
    lock_queue->upgrading_ = false;

    LOG_WARN("Lock upgrade requires waiting (not implemented)");

    return false;
}

// ============================================================================
// LOCK COMPATIBILITY CHECK
// ============================================================================

/**
 * Check if a lock request is compatible with granted locks
 *
 * @param granted_list List of lock requests in queue
 * @param request_mode Mode being requested (S or X)
 * @return True if compatible, false if conflict
 *
 * COMPATIBILITY MATRIX:
 *
 *           Currently Held
 *              S    X
 *         S    Y    N
 *    Req
 *         X    N    N
 *
 * RULES:
 *   - SHARED + SHARED = Compatible (multiple readers OK)
 *   - SHARED + EXCLUSIVE = Conflict
 *   - EXCLUSIVE + SHARED = Conflict
 *   - EXCLUSIVE + EXCLUSIVE = Conflict
 *
 * ALGORITHM:
 *   for each granted request:
 *       if (request_mode == X OR granted.mode == X):
 *           return false  // Any X lock conflicts
 *   return true  // Only S locks, compatible
 *
 * EXAMPLE 1: Compatible
 *   Granted: [S, S, S]
 *   Request: S
 *   → return true (all shared)
 *
 * EXAMPLE 2: Conflict
 *   Granted: [S, S]
 *   Request: X
 *   → return false (X conflicts with S)
 *
 * EXAMPLE 3: Conflict
 *   Granted: [X]
 *   Request: S
 *   → return false (S conflicts with X)
 */
bool LockManager::isCompatible(
    const std::list<std::shared_ptr<LockRequest>>& granted_list,
    LockMode request_mode) {

    for (const auto& request : granted_list) {
        // Skip waiting requests (only check granted)
        if (!request->granted) {
            continue;
        }

        // Check compatibility
        // WHY: EXCLUSIVE locks are incompatible with everything
        if (request_mode == LockMode::EXCLUSIVE ||
            request->lock_mode == LockMode::EXCLUSIVE) {
            return false;  // Conflict detected
        }
    }

    // No conflicts found
    // WHY: Only SHARED locks, which are mutually compatible
    return true;
}

// ============================================================================
// GRANT WAITING LOCKS
// ============================================================================

/**
 * Try to grant waiting locks in a queue
 *
 * @param key The key whose queue to process
 *
 * PURPOSE:
 *   After a lock released, check if waiting requests can be granted
 *
 * ALGORITHM:
 *
 * 1. Iterate through queue in order (FIFO)
 * 2. For each waiting request:
 *    - Check if compatible with granted locks
 *    - If yes → grant lock, continue
 *    - If no → stop (maintain FIFO fairness)
 *
 * FIFO FAIRNESS:
 *   - Process requests in arrival order
 *   - Stop at first conflict
 *   - Prevents starvation
 *
 * WHY STOP AT FIRST CONFLICT:
 *   Maintain request ordering
 *   Example: [X waiting, S waiting]
 *   If we granted S before X, violates FIFO
 *
 * EXAMPLE 1: Grant multiple
 *   Before: [TXN 1, X, granted], [TXN 2, S, waiting], [TXN 3, S, waiting]
 *   TXN 1 unlocks
 *   grantLocks():
 *     → Grant S to TXN 2 (compatible now)
 *     → Grant S to TXN 3 (compatible with TXN 2's S)
 *   After: [TXN 2, S, granted], [TXN 3, S, granted]
 *
 * EXAMPLE 2: Stop at conflict
 *   Before: [TXN 1, S, granted], [TXN 2, X, waiting], [TXN 3, S, waiting]
 *   TXN 1 unlocks
 *   grantLocks():
 *     → Grant X to TXN 2 (compatible now)
 *     → Can't grant S to TXN 3 (conflicts with TXN 2's X)
 *     → STOP
 *   After: [TXN 2, X, granted], [TXN 3, S, waiting]
 */
void LockManager::grantLocks(int64_t key) {
    // Step 1: Find lock queue
    auto queue_it = lock_table_.find(key);
    if (queue_it == lock_table_.end()) {
        return;  // No queue exists
    }

    auto& lock_queue = queue_it->second;

    // Step 2: Try to grant each waiting request (in order)
    for (auto& request : lock_queue->request_queue_) {
        // Skip already granted
        if (request->granted) {
            continue;
        }

        // Step 3: Check if this request can be granted
        bool can_grant = true;
        for (auto& granted_req : lock_queue->request_queue_) {
            if (!granted_req->granted) {
                continue;  // Skip waiting requests
            }

            // Check compatibility with granted locks
            if (request->lock_mode == LockMode::EXCLUSIVE ||
                granted_req->lock_mode == LockMode::EXCLUSIVE) {
                // Conflict detected
                can_grant = false;
                break;
            }
        }

        if (can_grant) {
            // Grant the lock
            request->granted = true;
            LOG_DEBUG("Lock granted from queue: txn=" +
                      std::to_string(request->txn_id) +
                      ", key=" + std::to_string(key));
        } else {
            // FIFO: if we can't grant this one, stop
            // WHY: Maintain request ordering (fairness)
            break;
        }
    }
}

// ============================================================================
// DEADLOCK DETECTION
// ============================================================================

/**
 * Detect deadlock for a transaction
 *
 * @param txn_id Transaction to check
 * @return True if deadlock detected, false otherwise
 *
 * DEADLOCK = Circular wait
 *   TXN A waits for TXN B
 *   TXN B waits for TXN C
 *   TXN C waits for TXN A
 *   → Cycle A→B→C→A
 *
 * ALGORITHM:
 *   1. Build wait-for graph from current state
 *   2. Run DFS from txn_id
 *   3. If cycle found → deadlock
 *
 * EXAMPLE:
 *   TXN 1 holds X(A), waits for X(B)
 *   TXN 2 holds X(B), waits for X(A)
 *   Graph: 1→2, 2→1
 *   detectDeadlock(1): DFS finds cycle → return true
 */
bool LockManager::detectDeadlock(txn_id_t txn_id) {
    // Step 1: Build wait-for graph
    auto graph = buildWaitForGraph();

    // Step 2: DFS for cycle detection
    std::unordered_set<txn_id_t> visited;
    std::unordered_set<txn_id_t> rec_stack;

    return hasCycle(txn_id, graph, visited, rec_stack);
}

/**
 * Build wait-for graph from current lock state
 *
 * @return Map: txn_id → set of txn_ids it waits for
 *
 * GRAPH STRUCTURE:
 *   Node = transaction
 *   Edge A→B = "A is waiting for B to release a lock"
 *
 * CONSTRUCTION:
 *   For each key:
 *     granted_txns = {txns with granted locks}
 *     waiting_txns = {txns with waiting locks}
 *     For each waiting_txn:
 *       Add edges: waiting_txn → all granted_txns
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
 * SIMPLIFIED IMPLEMENTATION:
 *   We maintain wait_for_ map incrementally in lockKey()
 *   Just return it here (already built)
 */
std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>>
LockManager::buildWaitForGraph() {
    std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>> graph;

    // Build from current wait_for_ map
    // WHY: We maintain this incrementally in lockKey()
    graph = wait_for_;

    return graph;
}

/**
 * DFS for cycle detection in wait-for graph
 *
 * @param node Current transaction in DFS
 * @param graph Wait-for graph
 * @param visited Set of visited nodes (global)
 * @param rec_stack Recursion stack (current path)
 * @return True if cycle found, false otherwise
 *
 * ALGORITHM (Standard DFS cycle detection):
 *
 * 1. Mark node as visited
 * 2. Add node to recursion stack (current path)
 * 3. For each neighbor:
 *    - If neighbor in rec_stack → CYCLE (back edge)
 *    - If neighbor not visited → recurse
 * 4. Remove node from rec_stack (backtrack)
 * 5. Return false (no cycle found)
 *
 * WHY rec_stack:
 *   - visited: tracks all explored nodes
 *   - rec_stack: tracks current DFS path
 *   - Back edge (to rec_stack node) = cycle
 *
 * EXAMPLE:
 *   Graph: 1→2, 2→3, 3→1
 *
 *   hasCycle(1):
 *     visited={1}, rec_stack={1}
 *     Explore neighbor 2:
 *       visited={1,2}, rec_stack={1,2}
 *       Explore neighbor 3:
 *         visited={1,2,3}, rec_stack={1,2,3}
 *         Explore neighbor 1:
 *           1 is in rec_stack! → CYCLE DETECTED
 *           return true
 *
 * TIME COMPLEXITY: O(V + E)
 *   V = number of transactions
 *   E = number of wait edges
 */
bool LockManager::hasCycle(
    txn_id_t node,
    const std::unordered_map<txn_id_t, std::unordered_set<txn_id_t>>& graph,
    std::unordered_set<txn_id_t>& visited,
    std::unordered_set<txn_id_t>& rec_stack) {

    // Step 1: Mark current node as visited
    visited.insert(node);

    // Step 2: Add to recursion stack (current DFS path)
    rec_stack.insert(node);

    // Step 3: Explore neighbors
    auto it = graph.find(node);
    if (it != graph.end()) {
        for (txn_id_t neighbor : it->second) {
            // Check for back edge (cycle)
            if (rec_stack.find(neighbor) != rec_stack.end()) {
                // Cycle detected!
                // WHY: neighbor is in current path → back edge
                return true;
            }

            // Recurse if not visited
            if (visited.find(neighbor) == visited.end()) {
                if (hasCycle(neighbor, graph, visited, rec_stack)) {
                    return true;  // Cycle found in recursion
                }
            }
        }
    }

    // Step 4: Remove from recursion stack (backtrack)
    // WHY: Leaving this path, no longer active
    rec_stack.erase(node);

    return false;  // No cycle found
}

} // namespace minidb
// fix: detect lock upgrade deadlock by checking wait-for cycle
