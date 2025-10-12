/**
 * ============================================================================
 * FILE: leader_election.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of the LeaderElection coordinator. This class wires
 *   multiple RaftNode instances together for in-process communication,
 *   drives the tick loop, and tracks leader changes.
 *
 * REFERENCE:
 *   "In Search of an Understandable Consensus Algorithm (Extended Version)"
 *   Diego Ongaro and John Ousterhout, 2014
 *   https://raft.github.io/raft.pdf
 *
 * IMPLEMENTATION NOTES:
 *
 *   This file implements a simulated local cluster where all Raft nodes
 *   run in the same process. Instead of real network RPCs, "sending" a
 *   message means directly calling the target node's handler method.
 *
 *   This design is common for testing and educational purposes:
 *     - etcd/raft uses a similar in-process transport for unit tests
 *     - Hashicorp Raft has an InmemTransport for testing
 *     - CockroachDB's Raft tests use a simulated network
 *
 *   The tick loop runs in a background thread and calls tick() on every
 *   live node at a fixed interval (10ms). This drives election timeouts
 *   and heartbeat intervals.
 *
 * HOW LEADER ELECTION WORKS END-TO-END:
 *
 *   1. All nodes start as FOLLOWER with randomized election timeouts.
 *
 *   2. The first node to time out transitions to CANDIDATE, increments
 *      its term, votes for itself, and sends RequestVote to all peers.
 *
 *   3. Each peer checks the candidate's term and log. If the candidate
 *      is up-to-date, the peer grants its vote (one vote per term).
 *
 *   4. If the candidate receives votes from a majority (e.g., 2 out of 3),
 *      it becomes LEADER and immediately sends heartbeats.
 *
 *   5. Heartbeats (empty AppendEntries RPCs) reset followers' election
 *      timers, preventing new elections.
 *
 *   6. If the leader crashes, followers eventually time out and start
 *      a new election in a higher term.
 *
 * SPLIT VOTE RESOLUTION:
 *   If two nodes become candidates simultaneously, they may split the
 *   vote (neither gets a majority). Both eventually time out (with NEW
 *   random timeouts) and try again. The randomization makes it very
 *   unlikely that they split the vote twice in a row.
 * ============================================================================
 */

#include "replication/leader_election.h"
#include "common/logger.h"
#include <chrono>
#include <thread>

namespace minidb {

// ============================================================================
// CONSTRUCTOR / DESTRUCTOR
// ============================================================================

/**
 * Create a LeaderElection coordinator for the given set of node IDs.
 *
 * For each node ID, we create a RaftNode instance and mark it as alive.
 * The RPC callbacks are wired up so that when node A "sends" a message,
 * it is delivered directly to node B's handler.
 *
 * WHY IN-PROCESS COMMUNICATION:
 *   In a real distributed system, RPCs go over the network (TCP/UDP).
 *   For educational purposes and deterministic testing, we simulate
 *   the network by directly calling handler methods. The Raft algorithm
 *   does not care HOW messages are delivered -- it only cares about the
 *   content and ordering guarantees (which are trivially satisfied by
 *   direct function calls).
 */
LeaderElection::LeaderElection(const std::vector<uint32_t>& node_ids)
    : node_ids_(node_ids), running_(false), current_leader_id_(std::nullopt) {

    // Create a RaftNode for each cluster member.
    // Each node receives the full list of peer IDs so it can compute
    // majority counts and know whom to send RPCs to.
    for (uint32_t id : node_ids_) {
        nodes_[id] = std::make_unique<RaftNode>(id, node_ids_);
        node_alive_[id] = true;
    }

    // Wire up the RPC callbacks for all nodes.
    // This connects the "send" side of each node to the "receive" side
    // of the target node, creating a fully connected in-process network.
    for (uint32_t id : node_ids_) {
        wireUpCallbacks(id);
    }

    LOG_INFO("LeaderElection coordinator created with " +
             std::to_string(node_ids_.size()) + " nodes");
}

/**
 * Destructor -- ensures clean shutdown.
 *
 * If the tick loop is still running, stop() is called to join the
 * background thread. This prevents dangling threads on destruction.
 */
LeaderElection::~LeaderElection() {
    stop();
}

// ============================================================================
// START / STOP
// ============================================================================

/**
 * Start the election coordinator.
 *
 * Starts all RaftNode instances and launches the tick loop in a
 * background thread. Once started, the nodes will begin their election
 * timers and eventually elect a leader.
 *
 * STARTUP SEQUENCE:
 *   1. Start each RaftNode (transitions to FOLLOWER, initializes timer).
 *   2. Set running_ flag.
 *   3. Launch the tick loop thread.
 *
 * EXPECTED BEHAVIOR AFTER START:
 *   - Within ~150-300ms (election timeout range), one node will time out.
 *   - That node becomes a candidate and requests votes.
 *   - Other nodes grant votes (first election, everyone can vote).
 *   - The candidate wins with a majority and becomes leader.
 *   - Leader sends heartbeats to maintain authority.
 */
void LeaderElection::start() {
    if (running_.load()) return;

    // Start all Raft nodes.
    for (auto& [id, node] : nodes_) {
        if (node_alive_[id]) {
            node->start();
        }
    }

    running_.store(true);

    // Launch the tick loop in a background thread.
    // The tick loop drives the Raft timers (election timeout, heartbeat).
    tick_thread_ = std::thread(&LeaderElection::tickLoop, this);

    LOG_INFO("LeaderElection coordinator started");
}

/**
 * Stop the election coordinator.
 *
 * Signals the tick loop to terminate, joins the background thread,
 * and stops all RaftNode instances. After this call, the cluster is
 * completely shut down and no further elections or heartbeats occur.
 *
 * SHUTDOWN SEQUENCE:
 *   1. Set running_ = false (tick loop will check and exit).
 *   2. Join the tick loop thread (blocks until it exits).
 *   3. Stop each RaftNode.
 */
void LeaderElection::stop() {
    if (!running_.load()) return;

    running_.store(false);

    // Wait for the tick loop thread to finish.
    if (tick_thread_.joinable()) {
        tick_thread_.join();
    }

    // Stop all Raft nodes.
    for (auto& [id, node] : nodes_) {
        node->stop();
    }

    LOG_INFO("LeaderElection coordinator stopped");
}

// ============================================================================
// STATE ACCESSORS
// ============================================================================

/**
 * Get the current leader's ID.
 *
 * Scans all nodes to find one in LEADER state. In a healthy cluster,
 * exactly one node should be in LEADER state at any time. During an
 * election, there may be no leader (returns nullopt).
 *
 * CONSISTENCY NOTE:
 *   Because the nodes are running in a background thread, the leader
 *   could change between when we check and when the caller uses the
 *   result. This is inherent in distributed systems -- the leader is
 *   only "probably" correct. The Raft protocol handles stale leader
 *   information gracefully (via term checks).
 */
std::optional<uint32_t> LeaderElection::getLeaderId() const {
    std::lock_guard<std::mutex> lock(leader_mutex_);
    return current_leader_id_;
}

/**
 * Get the highest term seen across all nodes.
 *
 * In a healthy cluster, all nodes should eventually converge to the
 * same term. During an election, terms may temporarily differ.
 */
uint64_t LeaderElection::getCurrentTerm() const {
    uint64_t max_term = 0;
    for (const auto& [id, node] : nodes_) {
        uint64_t term = node->getCurrentTerm();
        if (term > max_term) {
            max_term = term;
        }
    }
    return max_term;
}

/**
 * Check if a specific node believes it is the leader.
 */
bool LeaderElection::isNodeLeader(uint32_t node_id) const {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return false;
    return it->second->isLeader();
}

/**
 * Get direct access to a RaftNode for testing or inspection.
 *
 * Returns nullptr if the node ID is not found.
 */
RaftNode* LeaderElection::getNode(uint32_t node_id) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return nullptr;
    return it->second.get();
}

// ============================================================================
// FAULT SIMULATION
// ============================================================================

/**
 * Simulate a node failure (crash).
 *
 * Stops the specified node and marks it as "dead." Dead nodes:
 *   - No longer receive tick() calls (their timers freeze).
 *   - Still exist in memory but do not participate in the cluster.
 *   - RPCs sent to them are silently dropped (simulating network failure).
 *
 * WHAT HAPPENS TO THE CLUSTER:
 *   - If the failed node was a FOLLOWER: no immediate effect. The leader
 *     notices the follower is not responding but continues operating.
 *   - If the failed node was the LEADER: followers' election timers expire,
 *     one of them starts an election and becomes the new leader.
 *
 * FAULT TOLERANCE GUARANTEE:
 *   A cluster of N nodes can tolerate floor((N-1)/2) failures.
 *   - 3 nodes: 1 failure OK (2 remaining = majority)
 *   - 5 nodes: 2 failures OK (3 remaining = majority)
 *   - If too many nodes fail, the cluster cannot reach majority and
 *     stalls (no writes, no new leaders) until nodes recover.
 */
void LeaderElection::simulateNodeFailure(uint32_t node_id) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return;

    it->second->stop();
    node_alive_[node_id] = false;

    LOG_INFO("LeaderElection: simulated failure of node " +
             std::to_string(node_id));
}

/**
 * Simulate a node recovery (restart after crash).
 *
 * Restarts the specified node. It begins as a FOLLOWER with a fresh
 * election timer. The current leader will detect the recovered node
 * and send it the missing log entries via AppendEntries.
 *
 * IMPORTANT: In our in-memory implementation, the node loses its log
 * on "crash." A production system would persist the Raft log to disk,
 * so the recovering node would retain its log entries.
 */
void LeaderElection::simulateNodeRecovery(uint32_t node_id) {
    auto it = nodes_.find(node_id);
    if (it == nodes_.end()) return;

    it->second->start();
    node_alive_[node_id] = true;

    LOG_INFO("LeaderElection: simulated recovery of node " +
             std::to_string(node_id));
}

/**
 * Register a callback for leader change notifications.
 *
 * The callback is invoked whenever a new leader is detected by the
 * tick loop. This is useful for the ReplicationManager to know when
 * to redirect writes.
 */
void LeaderElection::onLeaderChange(LeaderChangeFn callback) {
    leader_change_callback_ = std::move(callback);
}

// ============================================================================
// TICK LOOP -- the background engine that drives Raft timers
// ============================================================================

/**
 * The tick loop runs in a background thread and periodically calls
 * tick() on each live node.
 *
 * TIMING:
 *   Each iteration of the loop takes TICK_INTERVAL_MS (10ms).
 *   With election timeouts of 15-30 ticks, elections happen every
 *   150-300ms, matching the Raft paper's recommended range.
 *
 * WHAT HAPPENS ON EACH TICK:
 *   For FOLLOWERS: Increment elapsed_ticks. If >= election_timeout_ticks,
 *     start election (transition to CANDIDATE, send RequestVotes).
 *   For CANDIDATES: Same as follower (re-election on timeout).
 *   For LEADERS: Increment elapsed_ticks. If >= heartbeat_interval_ticks,
 *     send heartbeats to all followers.
 *
 * LEADER DETECTION:
 *   After ticking all nodes, we check if the leader has changed. This
 *   is done by scanning nodes for one in LEADER state and comparing
 *   against the last known leader.
 */
void LeaderElection::tickLoop() {
    while (running_.load()) {
        // Tick each live node.
        // Dead nodes are skipped -- their timers are frozen, simulating
        // a crash where the process has stopped.
        for (auto& [id, node] : nodes_) {
            if (node_alive_[id]) {
                node->tick();
            }
        }

        // Check if the leader has changed since last tick.
        checkLeaderChange();

        // Sleep for the tick interval.
        // This determines the granularity of our Raft timers.
        std::this_thread::sleep_for(
            std::chrono::milliseconds(TICK_INTERVAL_MS));
    }
}

// ============================================================================
// RPC WIRING -- connecting nodes together
// ============================================================================

/**
 * Wire up RPC callbacks for a specific node.
 *
 * This is the "network layer" for our in-process cluster. When node A
 * needs to send a RequestVote or AppendEntries RPC to node B, it
 * invokes a callback. We register callbacks that directly call the
 * target node's handler.
 *
 * MESSAGE FLOW:
 *   Node A calls send_request_vote_(target=B, request)
 *     -> Callback captures `this` and the nodes_ map
 *     -> Callback calls nodes_[B]->handleRequestVote(request)
 *     -> Response is passed back to A via handleRequestVoteResponse()
 *
 * SIMULATING NETWORK FAILURES:
 *   If the target node is marked as dead (node_alive_[target] == false),
 *   the callback silently drops the message. This simulates network
 *   unreachability or a crashed process.
 *
 * IN PRODUCTION:
 *   These callbacks would serialize the request, send it over TCP,
 *   and deserialize the response. Libraries like gRPC or Cap'n Proto
 *   are commonly used for this.
 */
void LeaderElection::wireUpCallbacks(uint32_t node_id) {
    auto* source_node = nodes_[node_id].get();

    // Wire up RequestVote RPC.
    //
    // When source_node starts an election and needs to request votes,
    // this callback delivers the RequestVote to the target node and
    // feeds the response back to the source.
    source_node->setSendRequestVote(
        [this, node_id](uint32_t target, const RequestVoteRequest& request) {
            // Check if target is alive (simulates network reachability).
            auto target_it = nodes_.find(target);
            if (target_it == nodes_.end() || !node_alive_[target]) {
                // Target is unreachable -- silently drop the message.
                // In a real system, this would be a network timeout.
                return;
            }

            // Deliver the RequestVote to the target node.
            RequestVoteResponse response =
                target_it->second->handleRequestVote(request);

            // Feed the response back to the source node.
            // This simulates the RPC round-trip completing.
            if (node_alive_[node_id]) {
                auto source_it = nodes_.find(node_id);
                if (source_it != nodes_.end()) {
                    source_it->second->handleRequestVoteResponse(
                        target, response);
                }
            }
        });

    // Wire up AppendEntries RPC.
    //
    // When source_node (a leader) needs to send heartbeats or replicate
    // log entries, this callback delivers the AppendEntries to the
    // target follower and feeds the response back.
    source_node->setSendAppendEntries(
        [this, node_id](uint32_t target, const AppendEntriesRequest& request) {
            // Check if target is alive.
            auto target_it = nodes_.find(target);
            if (target_it == nodes_.end() || !node_alive_[target]) {
                return;
            }

            // Deliver the AppendEntries to the target node.
            AppendEntriesResponse response =
                target_it->second->handleAppendEntries(request);

            // Feed the response back to the source node.
            if (node_alive_[node_id]) {
                auto source_it = nodes_.find(node_id);
                if (source_it != nodes_.end()) {
                    source_it->second->handleAppendEntriesResponse(
                        target, response);
                }
            }
        });
}

// ============================================================================
// LEADER CHANGE DETECTION
// ============================================================================

/**
 * Check if the leader has changed and notify the callback if so.
 *
 * Scans all live nodes for one in LEADER state. If the leader is
 * different from the last known leader, updates the tracked leader
 * and invokes the callback.
 *
 * EDGE CASES:
 *   - No leader found: Cluster is in election or partitioned. The
 *     previous leader is cleared.
 *   - Same leader: No action needed.
 *   - New leader: Update and notify.
 *
 * WHY SCAN ALL NODES:
 *   In our in-process cluster, we have direct access to all nodes.
 *   In a real distributed system, leader detection would rely on
 *   heartbeats and the leader_id field in AppendEntries RPCs.
 */
void LeaderElection::checkLeaderChange() {
    std::optional<uint32_t> new_leader;

    for (const auto& [id, node] : nodes_) {
        if (node_alive_[id] && node->isLeader()) {
            new_leader = id;
            break;
        }
    }

    std::lock_guard<std::mutex> lock(leader_mutex_);

    if (new_leader != current_leader_id_) {
        current_leader_id_ = new_leader;

        if (new_leader.has_value() && leader_change_callback_) {
            uint64_t term = nodes_[new_leader.value()]->getCurrentTerm();
            leader_change_callback_(new_leader.value(), term);
        }
    }
}

} // namespace minidb
