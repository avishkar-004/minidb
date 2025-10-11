/**
 * ============================================================================
 * FILE: leader_election.h
 * ============================================================================
 * PURPOSE:
 *   Leader Election Coordinator -- manages the election process across the
 *   cluster by wiring RaftNode state machines together with (simulated)
 *   network transport.
 *
 * WHY THIS FILE EXISTS:
 *   The RaftNode class (raft.h) is a pure state machine. It does not perform
 *   any I/O or networking. This LeaderElection class provides the "glue"
 *   that connects multiple RaftNode instances, either locally for testing
 *   or over the network in production.
 *
 * WHAT YOU WILL LEARN:
 *   - How leader election works end-to-end in a Raft cluster
 *   - Why election timeouts must be randomized (split vote prevention)
 *   - The relationship between heartbeats and election timeouts
 *   - How a cluster recovers when a leader fails
 *
 * ELECTION PROTOCOL (from Section 5.2 of the Raft paper):
 *
 *   1. TRIGGER: A follower's election timeout expires (no heartbeat received).
 *
 *   2. CANDIDATE ACTIONS:
 *      a. Increment currentTerm.
 *      b. Vote for self.
 *      c. Reset election timer (randomized).
 *      d. Send RequestVote RPCs to all other servers.
 *
 *   3. OUTCOMES:
 *      a. WIN: Receives votes from a majority -> becomes LEADER.
 *      b. LOSE: Receives AppendEntries from a new leader -> reverts to FOLLOWER.
 *      c. STALEMATE: Election timeout expires again -> start new election
 *         with incremented term.
 *
 * SPLIT VOTE SCENARIO:
 *   Consider a 5-node cluster where the leader crashes:
 *     - Node A and Node B time out simultaneously
 *     - A votes for A, B votes for B
 *     - Node C votes for A, Node D votes for B
 *     - Neither gets 3 votes (majority for 5 nodes)
 *     - Both timeout again with NEW random durations
 *     - This time, one of them times out first and wins
 *
 *   Randomized timeouts make this scenario rare (paper: "rarely repeated").
 *
 * COMPARISON WITH REAL SYSTEMS:
 *   - etcd:          Uses similar tick-based election in Go
 *   - CockroachDB:   Wraps etcd's Raft; elections are transparent to SQL layer
 *   - Consul:        Raft election with configurable timeouts
 * ============================================================================
 */

#pragma once

#include "replication/raft.h"
#include <vector>
#include <memory>
#include <thread>
#include <atomic>
#include <functional>
#include <unordered_map>

namespace minidb {

/**
 * ElectionResult -- outcome of a leader election, for monitoring/testing.
 */
struct ElectionResult {
    bool election_held;       // Was an election triggered?
    uint32_t leader_id;       // Who won? (0 if no winner yet)
    uint64_t term;            // In which term?
    size_t votes_received;    // How many votes did the winner get?
};

/**
 * LeaderElection -- coordinates Raft leader elections across a cluster.
 *
 * This class manages the tick loop and RPC dispatch for a set of RaftNode
 * instances. In a production system, these nodes would be on different
 * machines communicating over the network. For our educational implementation,
 * we simulate a local cluster where all nodes run in the same process.
 *
 * RESPONSIBILITIES:
 *   1. Create and configure RaftNode instances for each cluster member.
 *   2. Wire up RPC callbacks so nodes can "send" messages to each other.
 *   3. Run a tick loop that drives the election and heartbeat timers.
 *   4. Detect leader changes and notify the ReplicationManager.
 *
 * USAGE:
 *   std::vector<uint32_t> nodes = {1, 2, 3};
 *   LeaderElection election(nodes);
 *   election.start();
 *   // ... wait for leader ...
 *   auto leader = election.getLeaderId();
 *   election.stop();
 */
class LeaderElection {
public:
    /**
     * Construct a leader election coordinator.
     *
     * @param node_ids IDs of all servers in the cluster.
     *
     * Creates a RaftNode instance for each ID and wires up their RPC
     * callbacks for local (in-process) message passing.
     */
    explicit LeaderElection(const std::vector<uint32_t>& node_ids);

    /**
     * Destructor -- ensures clean shutdown.
     */
    ~LeaderElection();

    /**
     * Start the election coordinator.
     *
     * Starts all RaftNode instances and begins the tick loop in a
     * background thread. The tick loop calls tick() on each node at
     * a regular interval, driving election timeouts and heartbeats.
     */
    void start();

    /**
     * Stop the election coordinator.
     *
     * Signals the tick loop to stop, joins the background thread,
     * and stops all RaftNode instances.
     */
    void stop();

    /**
     * Get the current leader's ID.
     *
     * @return The leader's node ID, or nullopt if no leader is elected yet.
     *
     * WHY MIGHT THERE BE NO LEADER:
     *   - Cluster just started (election in progress)
     *   - Leader crashed and re-election is in progress
     *   - Network partition prevents majority
     */
    std::optional<uint32_t> getLeaderId() const;

    /**
     * Get the current term across the cluster (uses the highest known term).
     */
    uint64_t getCurrentTerm() const;

    /**
     * Check if a specific node believes it is the leader.
     *
     * @param node_id The node to check.
     * @return true if that node is in LEADER state.
     */
    bool isNodeLeader(uint32_t node_id) const;

    /**
     * Get access to a specific RaftNode (for testing or direct interaction).
     *
     * @param node_id The node to retrieve.
     * @return Pointer to the RaftNode, or nullptr if not found.
     */
    RaftNode* getNode(uint32_t node_id);

    /**
     * Simulate a node failure (for testing failover).
     *
     * Stops the specified node so it no longer responds to RPCs or
     * participates in elections. This simulates a server crash.
     *
     * @param node_id The node to "crash."
     *
     * WHY THIS IS USEFUL FOR TESTING:
     *   Raft's main selling point is fault tolerance. We need to verify
     *   that the cluster elects a new leader when one fails. This method
     *   lets us simulate that scenario deterministically.
     */
    void simulateNodeFailure(uint32_t node_id);

    /**
     * Simulate a node recovery (restart after failure).
     *
     * Restarts the specified node. It will rejoin the cluster as a FOLLOWER
     * and catch up via AppendEntries from the current leader.
     *
     * @param node_id The node to "restart."
     */
    void simulateNodeRecovery(uint32_t node_id);

    /**
     * Register a callback to be notified when a new leader is elected.
     *
     * @param callback Function called with (new_leader_id, term).
     */
    using LeaderChangeFn = std::function<void(uint32_t leader_id, uint64_t term)>;
    void onLeaderChange(LeaderChangeFn callback);

private:
    /**
     * The tick loop -- runs in a background thread.
     *
     * Calls tick() on each running node at a regular interval. This drives
     * the election timeouts and heartbeat timers.
     *
     * TICK INTERVAL:
     *   We use 10ms per tick. With election timeout of 15-30 ticks, that
     *   means elections happen every 150-300ms -- matching the Raft paper's
     *   recommended range.
     */
    void tickLoop();

    /**
     * Wire up RPC callbacks for a specific node.
     *
     * Registers the SendRequestVote and SendAppendEntries callbacks so that
     * when node A "sends" an RPC, it is directly delivered to node B's
     * handler. In production, this would go through the network layer.
     */
    void wireUpCallbacks(uint32_t node_id);

    /**
     * Check if the leader has changed and notify callback if so.
     */
    void checkLeaderChange();

    // --- State ---
    std::vector<uint32_t> node_ids_;
    std::unordered_map<uint32_t, std::unique_ptr<RaftNode>> nodes_;
    std::unordered_map<uint32_t, bool> node_alive_;  // Simulated liveness

    // --- Tick loop ---
    std::thread tick_thread_;
    std::atomic<bool> running_;
    static constexpr int TICK_INTERVAL_MS = 10;  // 10ms per tick

    // --- Leader tracking ---
    std::optional<uint32_t> current_leader_id_;
    mutable std::mutex leader_mutex_;
    LeaderChangeFn leader_change_callback_;
};

} // namespace minidb
