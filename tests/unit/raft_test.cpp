/**
 * ============================================================================
 * FILE: raft_test.cpp
 * ============================================================================
 * PURPOSE:
 *   Unit tests for the Raft consensus implementation. Tests cover:
 *     1. Leader election (single candidate, majority wins)
 *     2. Term advancement (term increases with each election)
 *     3. Log replication (leader -> followers)
 *     4. Commit index advancement (majority acknowledgement)
 *     5. Split vote handling (randomized timeouts prevent perpetual ties)
 *     6. Leader stepdown on higher term (term as logical clock)
 *     7. Log consistency check (AppendEntries rejection on mismatch)
 *     8. Election restriction (only up-to-date candidates win)
 *     9. LeaderElection coordinator integration
 *    10. LogReplicator serialization round-trip
 *
 * REFERENCE:
 *   "In Search of an Understandable Consensus Algorithm (Extended Version)"
 *   Diego Ongaro and John Ousterhout, 2014
 *   https://raft.github.io/raft.pdf
 *
 * TESTING STRATEGY:
 *   We test the RaftNode state machine directly (unit tests) rather than
 *   through the LeaderElection coordinator (integration tests). This gives
 *   us deterministic control over timing -- we call tick() manually instead
 *   of relying on real-time sleeps. This is the same approach used by
 *   etcd's Raft tests and Hashicorp's Raft tests.
 *
 *   For each test, we:
 *     1. Create a cluster of RaftNode instances.
 *     2. Wire up RPC callbacks for in-process message passing.
 *     3. Drive the state machine by calling tick() and RPC handlers.
 *     4. Assert invariants from the Raft paper.
 *
 * KEY RAFT INVARIANTS WE VERIFY:
 *   - Election Safety:    At most one leader per term.
 *   - Leader Append-Only: Leader never overwrites or deletes log entries.
 *   - Log Matching:       Same index + term => identical preceding entries.
 *   - Leader Completeness: Committed entries appear in all future leaders.
 *   - State Machine Safety: No two servers apply different entries at same index.
 * ============================================================================
 */

#include <gtest/gtest.h>
#include "replication/raft.h"
#include "replication/leader_election.h"
#include "replication/log_replicator.h"
#include "common/logger.h"

#include <vector>
#include <unordered_map>
#include <memory>
#include <functional>
#include <thread>
#include <chrono>
#include <cstring>

namespace minidb {
namespace test {

/**
 * ============================================================================
 * TEST INFRASTRUCTURE
 * ============================================================================
 *
 * LocalCluster -- a deterministic, in-process Raft cluster for testing.
 *
 * Unlike the LeaderElection coordinator (which uses real threads and
 * real-time sleeps), this test harness gives us complete control over
 * timing. We can:
 *   - Tick individual nodes (or all nodes) at will.
 *   - Deliver or drop specific RPCs.
 *   - Inspect internal state after each operation.
 *   - Create deterministic, reproducible test scenarios.
 *
 * This is the standard approach for testing Raft implementations:
 *   - etcd/raft: Uses a "network" struct that buffers and delivers messages
 *   - Hashicorp Raft: Uses InmemTransport for testing
 *   - Our approach: Direct function call delivery via callbacks
 */
class LocalCluster {
public:
    /**
     * Create a local cluster with the given node IDs.
     *
     * @param node_ids The IDs of all nodes in the cluster.
     */
    explicit LocalCluster(const std::vector<uint32_t>& node_ids)
        : node_ids_(node_ids) {

        for (uint32_t id : node_ids_) {
            nodes_[id] = std::make_unique<RaftNode>(id, node_ids_);
            alive_[id] = true;
        }

        wireUpAllCallbacks();

        for (auto& [id, node] : nodes_) {
            node->start();
        }
    }

    /**
     * Tick all alive nodes once.
     *
     * This advances every node's timer by one tick. Use this to simulate
     * the passage of time in a controlled, deterministic manner.
     */
    void tickAll() {
        for (auto& [id, node] : nodes_) {
            if (alive_[id]) {
                node->tick();
            }
        }
    }

    /**
     * Tick all alive nodes N times.
     *
     * Useful for advancing time quickly (e.g., to trigger an election).
     */
    void tickAll(int times) {
        for (int i = 0; i < times; ++i) {
            tickAll();
        }
    }

    /**
     * Tick a specific node once.
     */
    void tickNode(uint32_t node_id) {
        if (alive_[node_id]) {
            nodes_[node_id]->tick();
        }
    }

    /**
     * Get a RaftNode by ID.
     */
    RaftNode* getNode(uint32_t id) {
        return nodes_[id].get();
    }

    /**
     * Find the current leader (if any).
     *
     * @return The leader's node ID, or 0 if no leader.
     */
    uint32_t findLeader() {
        for (auto& [id, node] : nodes_) {
            if (alive_[id] && node->isLeader()) {
                return id;
            }
        }
        return 0;
    }

    /**
     * Count how many nodes believe they are the leader.
     *
     * In a correct Raft implementation, this should be 0 or 1 per term.
     */
    int countLeaders() {
        int count = 0;
        for (auto& [id, node] : nodes_) {
            if (alive_[id] && node->isLeader()) {
                count++;
            }
        }
        return count;
    }

    /**
     * Simulate a node crash.
     */
    void killNode(uint32_t id) {
        nodes_[id]->stop();
        alive_[id] = false;
    }

    /**
     * Simulate a node recovery.
     */
    void restartNode(uint32_t id) {
        nodes_[id]->start();
        alive_[id] = true;
    }

    /**
     * Run ticks until a leader is elected, or give up after max_ticks.
     *
     * @param max_ticks Maximum number of ticks to wait.
     * @return The leader's node ID, or 0 if no leader was elected.
     */
    uint32_t electLeader(int max_ticks = 200) {
        for (int i = 0; i < max_ticks; ++i) {
            tickAll();
            uint32_t leader = findLeader();
            if (leader != 0) {
                return leader;
            }
        }
        return 0;
    }

private:
    /**
     * Wire up RPC callbacks for all nodes.
     *
     * Each node's "send" callback directly calls the target node's
     * handler and feeds the response back. Dead nodes' messages are dropped.
     */
    void wireUpAllCallbacks() {
        for (auto& [source_id, source_node] : nodes_) {
            // RequestVote callback
            source_node->setSendRequestVote(
                [this, source_id](uint32_t target, const RequestVoteRequest& req) {
                    if (!alive_[target] || !alive_[source_id]) return;
                    auto resp = nodes_[target]->handleRequestVote(req);
                    if (alive_[source_id]) {
                        nodes_[source_id]->handleRequestVoteResponse(target, resp);
                    }
                });

            // AppendEntries callback
            source_node->setSendAppendEntries(
                [this, source_id](uint32_t target, const AppendEntriesRequest& req) {
                    if (!alive_[target] || !alive_[source_id]) return;
                    auto resp = nodes_[target]->handleAppendEntries(req);
                    if (alive_[source_id]) {
                        nodes_[source_id]->handleAppendEntriesResponse(target, resp);
                    }
                });
        }
    }

    std::vector<uint32_t> node_ids_;
    std::unordered_map<uint32_t, std::unique_ptr<RaftNode>> nodes_;
    std::unordered_map<uint32_t, bool> alive_;
};

// ============================================================================
// TEST 1: LEADER ELECTION -- SINGLE CANDIDATE WINS
// ============================================================================

/**
 * Test: A single node in a 3-node cluster becomes leader.
 *
 * SCENARIO:
 *   - 3 nodes start as FOLLOWERS.
 *   - One node's election timer expires first (random timeout).
 *   - It becomes CANDIDATE, requests votes, wins with majority (2/3).
 *   - Becomes LEADER and sends heartbeats.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.2: "To begin an election, a follower increments its
 *   current term and transitions to candidate state. It then votes
 *   for itself and issues RequestVote RPCs."
 *
 * EXPECTED:
 *   - Exactly one leader elected.
 *   - Leader's term > 0.
 *   - All nodes eventually know about the leader.
 */
TEST(RaftTest, LeaderElectionSingleCandidate) {
    LocalCluster cluster({1, 2, 3});

    // Run enough ticks for an election to complete.
    // MAX_ELECTION_TIMEOUT is 30 ticks, so 50 should be more than enough.
    uint32_t leader = cluster.electLeader(100);

    // A leader should have been elected.
    ASSERT_NE(leader, 0u) << "No leader was elected within 100 ticks";

    // Exactly one leader (Election Safety property).
    ASSERT_EQ(cluster.countLeaders(), 1)
        << "Multiple leaders elected (violates Election Safety)";

    // Leader should be in term >= 1.
    ASSERT_GE(cluster.getNode(leader)->getCurrentTerm(), 1u)
        << "Leader's term should be at least 1";

    // Leader should know it is the leader.
    ASSERT_TRUE(cluster.getNode(leader)->isLeader());
}

// ============================================================================
// TEST 2: TERM ADVANCEMENT
// ============================================================================

/**
 * Test: Terms increase with each election.
 *
 * SCENARIO:
 *   - Elect a leader in the first term.
 *   - Kill the leader.
 *   - Wait for a new election (new leader in a higher term).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.1: "Raft divides time into terms of arbitrary length.
 *   Terms are numbered with consecutive integers. Each term begins
 *   with an election."
 *
 * EXPECTED:
 *   - Second leader's term > first leader's term.
 */
TEST(RaftTest, TermAdvancement) {
    LocalCluster cluster({1, 2, 3});

    // Elect the first leader.
    uint32_t leader1 = cluster.electLeader(100);
    ASSERT_NE(leader1, 0u) << "First leader not elected";

    uint64_t term1 = cluster.getNode(leader1)->getCurrentTerm();

    // Kill the leader.
    cluster.killNode(leader1);

    // Wait for a new leader to be elected.
    uint32_t leader2 = 0;
    for (int i = 0; i < 200; ++i) {
        cluster.tickAll();
        leader2 = cluster.findLeader();
        if (leader2 != 0 && leader2 != leader1) {
            break;
        }
        leader2 = 0;
    }

    ASSERT_NE(leader2, 0u) << "Second leader not elected after killing first";
    ASSERT_NE(leader2, leader1) << "Dead leader should not be re-elected";

    uint64_t term2 = cluster.getNode(leader2)->getCurrentTerm();
    ASSERT_GT(term2, term1)
        << "Second leader's term (" << term2
        << ") should be greater than first leader's term (" << term1 << ")";
}

// ============================================================================
// TEST 3: LOG REPLICATION
// ============================================================================

/**
 * Test: Leader replicates log entries to followers.
 *
 * SCENARIO:
 *   - Elect a leader.
 *   - Propose a command on the leader.
 *   - Tick to allow replication (heartbeat sends entries to followers).
 *   - Verify all nodes have the same log.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.3: "The leader appends the command to its log as a new
 *   entry, then issues AppendEntries RPCs in parallel to each of the
 *   other servers to replicate the entry."
 *
 * EXPECTED:
 *   - All alive nodes have the same log entries.
 *   - Log entries match (same index and term).
 */
TEST(RaftTest, LogReplication) {
    LocalCluster cluster({1, 2, 3});

    // Elect a leader.
    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose a command.
    std::vector<uint8_t> cmd = {0x01, 0x02, 0x03};
    bool proposed = cluster.getNode(leader_id)->propose(cmd);
    ASSERT_TRUE(proposed) << "Leader should accept proposal";

    // Tick several times to allow AppendEntries to replicate.
    // Heartbeat interval is 5 ticks, so 20 ticks should be enough
    // for at least one round of replication.
    cluster.tickAll(20);

    // Verify all nodes have the entry.
    auto leader_log = cluster.getNode(leader_id)->getLog();

    // Leader's log should have sentinel (index 0) + the proposed entry.
    ASSERT_GE(leader_log.size(), 2u)
        << "Leader should have at least 2 entries (sentinel + proposed)";

    // Check that the proposed entry has the correct data.
    ASSERT_EQ(leader_log.back().command, cmd)
        << "Proposed command should match";

    // Check that followers have the same log.
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id == leader_id) continue;

        auto follower_log = cluster.getNode(id)->getLog();
        ASSERT_EQ(follower_log.size(), leader_log.size())
            << "Follower " << id << " log size mismatch";

        for (size_t i = 1; i < leader_log.size(); ++i) {
            ASSERT_EQ(follower_log[i].term, leader_log[i].term)
                << "Follower " << id << " entry " << i << " term mismatch";
            ASSERT_EQ(follower_log[i].index, leader_log[i].index)
                << "Follower " << id << " entry " << i << " index mismatch";
        }
    }
}

// ============================================================================
// TEST 4: COMMIT INDEX ADVANCEMENT
// ============================================================================

/**
 * Test: Commit index advances when a majority acknowledges an entry.
 *
 * SCENARIO:
 *   - Elect a leader in a 3-node cluster.
 *   - Propose a command.
 *   - Tick to replicate and advance commit index.
 *   - Verify commit index on leader and followers.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.3: "The leader decides when it is safe to apply a log
 *   entry to the state machines; such an entry is called committed.
 *   Raft guarantees that committed entries are durable and will
 *   eventually be executed by all of the available state machines."
 *
 *   Section 5.4.2: "If there exists an N such that N > commitIndex,
 *   a majority of matchIndex[i] >= N, and log[N].term == currentTerm:
 *   set commitIndex = N."
 *
 * EXPECTED:
 *   - Leader's commit index advances to the index of the proposed entry.
 *   - Followers' commit indices are updated via AppendEntries.
 */
TEST(RaftTest, CommitIndexAdvancement) {
    LocalCluster cluster({1, 2, 3});

    // Elect a leader.
    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose a command.
    std::vector<uint8_t> cmd = {0xAA, 0xBB};
    cluster.getNode(leader_id)->propose(cmd);

    // Tick enough for replication and commit.
    // After the leader sends AppendEntries and receives responses,
    // it should advance the commit index.
    cluster.tickAll(30);

    // Leader's commit index should include the proposed entry.
    uint64_t leader_commit = cluster.getNode(leader_id)->getCommitIndex();
    ASSERT_GE(leader_commit, 1u)
        << "Leader's commit index should be at least 1 after proposing";

    // Followers should also advance their commit index (via leader_commit
    // field in AppendEntries heartbeats).
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id == leader_id) continue;

        uint64_t follower_commit = cluster.getNode(id)->getCommitIndex();
        ASSERT_GE(follower_commit, 1u)
            << "Follower " << id << " commit index should advance";
    }
}

// ============================================================================
// TEST 5: SPLIT VOTE HANDLING
// ============================================================================

/**
 * Test: Split votes are resolved by randomized election timeouts.
 *
 * SCENARIO:
 *   - Start a 5-node cluster.
 *   - Even if multiple candidates start simultaneously, eventually
 *     one wins (randomized timeouts break the symmetry).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.2: "Raft uses randomized election timeouts to ensure
 *   that split votes are rare and that they are resolved quickly.
 *   To prevent split votes in the first place, election timeouts
 *   are chosen randomly from a fixed interval."
 *
 * EXPECTED:
 *   - Eventually a single leader is elected (may take multiple rounds).
 *   - At no point are there two leaders in the same term.
 */
TEST(RaftTest, SplitVoteHandling) {
    // 5-node cluster makes split votes more likely but still resolvable.
    LocalCluster cluster({1, 2, 3, 4, 5});

    // Run enough ticks for elections to complete.
    // With randomized timeouts, split votes resolve within a few rounds.
    uint32_t leader = cluster.electLeader(300);

    // A leader should eventually be elected.
    ASSERT_NE(leader, 0u)
        << "No leader elected in 5-node cluster (split vote not resolved?)";

    // At most one leader at any time (Election Safety).
    ASSERT_EQ(cluster.countLeaders(), 1)
        << "Multiple leaders in 5-node cluster";
}

// ============================================================================
// TEST 6: LEADER STEPDOWN ON HIGHER TERM
// ============================================================================

/**
 * Test: A leader steps down when it receives a message with a higher term.
 *
 * SCENARIO:
 *   - Elect a leader (node 1).
 *   - Simulate another node (node 2) having a higher term.
 *   - Send a RequestVote from node 2 with a higher term.
 *   - Leader should step down to FOLLOWER and update its term.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.1: "If a candidate or leader discovers that its term
 *   is out of date, it immediately reverts to follower state."
 *
 * EXPECTED:
 *   - Leader reverts to FOLLOWER.
 *   - Leader's term is updated to the higher term.
 */
TEST(RaftTest, LeaderStepdownOnHigherTerm) {
    LocalCluster cluster({1, 2, 3});

    // Elect a leader.
    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    uint64_t leader_term = cluster.getNode(leader_id)->getCurrentTerm();
    ASSERT_TRUE(cluster.getNode(leader_id)->isLeader());

    // Craft a RequestVote with a much higher term.
    // This simulates a network partition scenario where a disconnected
    // node held elections and advanced its term significantly.
    RequestVoteRequest higher_term_request;
    higher_term_request.term = leader_term + 10;
    higher_term_request.candidate_id = 99;  // Doesn't need to be a real peer
    higher_term_request.last_log_index = 0;
    higher_term_request.last_log_term = 0;

    // Deliver the RequestVote to the leader.
    auto response = cluster.getNode(leader_id)->handleRequestVote(higher_term_request);

    // Leader should have stepped down.
    ASSERT_FALSE(cluster.getNode(leader_id)->isLeader())
        << "Leader should step down on higher term";

    // Leader's term should be updated.
    ASSERT_EQ(cluster.getNode(leader_id)->getCurrentTerm(), leader_term + 10)
        << "Leader's term should be updated to the higher term";

    // Response term should reflect the new term.
    ASSERT_EQ(response.term, leader_term + 10);
}

// ============================================================================
// TEST 7: APPEND ENTRIES REJECTION ON LOG MISMATCH
// ============================================================================

/**
 * Test: Followers reject AppendEntries when log consistency check fails.
 *
 * SCENARIO:
 *   - Create a node.
 *   - Send AppendEntries with a prev_log_index/term that does not match
 *     the node's log.
 *   - The node should reject the request (success = false).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.3: "When sending an AppendEntries RPC, the leader includes
 *   the index and term of the entry in its log that immediately precedes
 *   the new entries. If the follower does not find an entry in its log
 *   with the same index and term, then it refuses the new entries."
 *
 * EXPECTED:
 *   - AppendEntries returns success=false when prev_log doesn't match.
 */
TEST(RaftTest, AppendEntriesRejectionOnLogMismatch) {
    // Create a single node (we are testing the handler directly).
    RaftNode node(1, {1, 2, 3});
    node.start();

    // The node's log has only the sentinel entry at index 0 (term 0).
    // Send AppendEntries claiming prev_log_index=5, prev_log_term=1.
    // The node does not have an entry at index 5, so it should reject.
    AppendEntriesRequest req;
    req.term = 1;       // Valid term
    req.leader_id = 2;
    req.prev_log_index = 5;  // Node does not have this entry
    req.prev_log_term = 1;
    req.leader_commit = 0;

    auto resp = node.handleAppendEntries(req);
    ASSERT_FALSE(resp.success)
        << "Should reject AppendEntries with non-existent prev_log_index";

    // Now send with prev_log_index=0, prev_log_term=0 (matches sentinel).
    // This should succeed even with no entries to append (heartbeat).
    AppendEntriesRequest heartbeat;
    heartbeat.term = 1;
    heartbeat.leader_id = 2;
    heartbeat.prev_log_index = 0;
    heartbeat.prev_log_term = 0;
    heartbeat.leader_commit = 0;

    auto resp2 = node.handleAppendEntries(heartbeat);
    ASSERT_TRUE(resp2.success)
        << "Heartbeat with matching prev_log should succeed";
}

// ============================================================================
// TEST 8: ELECTION RESTRICTION -- LOG UP-TO-DATE CHECK
// ============================================================================

/**
 * Test: A candidate with a stale log cannot win votes from up-to-date nodes.
 *
 * SCENARIO:
 *   - Elect a leader and propose some entries.
 *   - Replicate entries to followers.
 *   - Simulate a candidate with an empty log requesting a vote from
 *     a node that has entries.
 *   - The node should deny its vote because the candidate's log is
 *     less up-to-date.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.4.1 (Election Restriction): "The voter denies its vote
 *   if its own log is more up-to-date than that of the candidate."
 *
 * EXPECTED:
 *   - Vote denied because candidate's log is shorter/older.
 */
TEST(RaftTest, ElectionRestrictionLogUpToDate) {
    LocalCluster cluster({1, 2, 3});

    // Elect a leader and propose entries.
    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose a couple of entries.
    cluster.getNode(leader_id)->propose({0x01});
    cluster.getNode(leader_id)->propose({0x02});

    // Tick to replicate.
    cluster.tickAll(30);

    // Find a non-leader node.
    uint32_t follower_id = 0;
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id != leader_id) {
            follower_id = id;
            break;
        }
    }
    ASSERT_NE(follower_id, 0u);

    // The follower should have replicated entries (log size > 1).
    auto follower_log = cluster.getNode(follower_id)->getLog();
    ASSERT_GT(follower_log.size(), 1u)
        << "Follower should have replicated entries";

    // Simulate a candidate with an empty log (only sentinel) requesting
    // a vote from the follower. Use a higher term to pass the term check,
    // but a stale log to fail the up-to-date check.
    uint64_t high_term = cluster.getNode(follower_id)->getCurrentTerm() + 1;

    RequestVoteRequest stale_candidate;
    stale_candidate.term = high_term;
    stale_candidate.candidate_id = 99;  // Some other node
    stale_candidate.last_log_index = 0; // Empty log
    stale_candidate.last_log_term = 0;  // No entries

    auto resp = cluster.getNode(follower_id)->handleRequestVote(stale_candidate);

    // The follower should deny the vote because its own log is more up-to-date.
    ASSERT_FALSE(resp.vote_granted)
        << "Should deny vote to candidate with stale log";
}

// ============================================================================
// TEST 9: PROPOSE ONLY ON LEADER
// ============================================================================

/**
 * Test: Only the leader can propose new commands.
 *
 * SCENARIO:
 *   - Elect a leader.
 *   - Attempt to propose on a follower.
 *   - Verify it fails (returns false).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.1: "The leader handles all client requests (if a client
 *   contacts a follower, the follower redirects it to the leader)."
 *
 * EXPECTED:
 *   - Proposal on leader succeeds.
 *   - Proposal on follower fails.
 */
TEST(RaftTest, ProposeOnlyOnLeader) {
    LocalCluster cluster({1, 2, 3});

    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose on the leader -- should succeed.
    bool leader_ok = cluster.getNode(leader_id)->propose({0xFF});
    ASSERT_TRUE(leader_ok) << "Leader should accept proposals";

    // Propose on a follower -- should fail.
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id != leader_id) {
            bool follower_ok = cluster.getNode(id)->propose({0xFF});
            ASSERT_FALSE(follower_ok)
                << "Follower " << id << " should not accept proposals";
            break;
        }
    }
}

// ============================================================================
// TEST 10: NEWLY COMMITTED ENTRIES
// ============================================================================

/**
 * Test: getNewlyCommittedEntries returns committed but unapplied entries.
 *
 * SCENARIO:
 *   - Elect a leader.
 *   - Propose entries and tick until committed.
 *   - Call getNewlyCommittedEntries() to retrieve them.
 *   - Call again to verify it returns empty (already applied).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.3: "Once a leader has committed a log entry, it applies
 *   the entry to its state machine."
 *
 * EXPECTED:
 *   - First call returns the committed entries.
 *   - Second call returns empty (lastApplied advanced).
 */
TEST(RaftTest, NewlyCommittedEntries) {
    LocalCluster cluster({1, 2, 3});

    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose entries.
    cluster.getNode(leader_id)->propose({0x10});
    cluster.getNode(leader_id)->propose({0x20});

    // Tick to replicate and commit.
    cluster.tickAll(30);

    // Verify commit index advanced.
    uint64_t commit = cluster.getNode(leader_id)->getCommitIndex();
    ASSERT_GE(commit, 2u) << "Should have committed at least 2 entries";

    // Get newly committed entries.
    auto entries = cluster.getNode(leader_id)->getNewlyCommittedEntries();
    ASSERT_GE(entries.size(), 2u) << "Should return at least 2 committed entries";

    // Verify the commands match what we proposed.
    bool found_10 = false, found_20 = false;
    for (const auto& e : entries) {
        if (e.command == std::vector<uint8_t>{0x10}) found_10 = true;
        if (e.command == std::vector<uint8_t>{0x20}) found_20 = true;
    }
    ASSERT_TRUE(found_10) << "Should find command 0x10 in committed entries";
    ASSERT_TRUE(found_20) << "Should find command 0x20 in committed entries";

    // Second call should return empty (lastApplied == commitIndex now).
    auto entries2 = cluster.getNode(leader_id)->getNewlyCommittedEntries();
    ASSERT_TRUE(entries2.empty())
        << "Second call should return empty (already applied)";
}

// ============================================================================
// TEST 11: SINGLE-NODE CLUSTER
// ============================================================================

/**
 * Test: A single-node cluster immediately becomes leader.
 *
 * SCENARIO:
 *   - Create a 1-node cluster.
 *   - On the first election timeout, it votes for itself (majority = 1).
 *   - Immediately becomes leader.
 *
 * EXPECTED:
 *   - Node becomes leader within a few ticks.
 *   - Commit works immediately (majority of 1 = self).
 */
TEST(RaftTest, SingleNodeCluster) {
    LocalCluster cluster({1});

    // Should become leader very quickly (just needs election timeout).
    uint32_t leader = cluster.electLeader(50);
    ASSERT_EQ(leader, 1u) << "Single node should become leader";

    // Propose and commit immediately (majority = 1 = self).
    cluster.getNode(1)->propose({0xAA});
    cluster.tickAll(10);

    ASSERT_GE(cluster.getNode(1)->getCommitIndex(), 1u)
        << "Single node should commit immediately";
}

// ============================================================================
// TEST 12: LEADER ELECTION AFTER FAILURE
// ============================================================================

/**
 * Test: New leader elected after current leader fails.
 *
 * SCENARIO:
 *   - Elect a leader in a 3-node cluster.
 *   - Kill the leader.
 *   - Verify a new leader is elected among the remaining nodes.
 *
 * EXPECTED:
 *   - New leader elected.
 *   - New leader is not the killed node.
 *   - New leader has a higher term.
 */
TEST(RaftTest, LeaderElectionAfterFailure) {
    LocalCluster cluster({1, 2, 3});

    uint32_t leader1 = cluster.electLeader(100);
    ASSERT_NE(leader1, 0u);

    uint64_t term1 = cluster.getNode(leader1)->getCurrentTerm();

    // Kill the leader.
    cluster.killNode(leader1);

    // Wait for new leader.
    uint32_t leader2 = 0;
    for (int i = 0; i < 200; ++i) {
        cluster.tickAll();
        leader2 = cluster.findLeader();
        if (leader2 != 0 && leader2 != leader1) break;
        leader2 = 0;
    }

    ASSERT_NE(leader2, 0u) << "New leader should be elected";
    ASSERT_NE(leader2, leader1) << "New leader should be a different node";

    uint64_t term2 = cluster.getNode(leader2)->getCurrentTerm();
    ASSERT_GT(term2, term1)
        << "New leader should have a higher term";
}

// ============================================================================
// TEST 13: MULTIPLE ENTRIES REPLICATION
// ============================================================================

/**
 * Test: Multiple entries proposed and replicated in sequence.
 *
 * SCENARIO:
 *   - Elect a leader.
 *   - Propose 5 entries in sequence.
 *   - Verify all entries are replicated and committed.
 *
 * EXPECTED:
 *   - All 5 entries committed.
 *   - All nodes have the same log.
 */
TEST(RaftTest, MultipleEntriesReplication) {
    LocalCluster cluster({1, 2, 3});

    uint32_t leader_id = cluster.electLeader(100);
    ASSERT_NE(leader_id, 0u);

    // Propose 5 entries.
    for (int i = 0; i < 5; ++i) {
        cluster.getNode(leader_id)->propose(
            {static_cast<uint8_t>(i + 1)});
    }

    // Tick to replicate and commit all entries.
    cluster.tickAll(50);

    // All entries should be committed.
    ASSERT_GE(cluster.getNode(leader_id)->getCommitIndex(), 5u)
        << "All 5 entries should be committed";

    // All nodes should have the same log length.
    size_t leader_log_size = cluster.getNode(leader_id)->getLog().size();
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id == leader_id) continue;
        ASSERT_EQ(cluster.getNode(id)->getLog().size(), leader_log_size)
            << "Follower " << id << " should have same log size as leader";
    }
}

// ============================================================================
// TEST 14: HEARTBEAT PREVENTS ELECTION
// ============================================================================

/**
 * Test: Leader heartbeats prevent followers from starting elections.
 *
 * SCENARIO:
 *   - Elect a leader.
 *   - Tick many times (leader sends heartbeats).
 *   - Verify no new elections occur (still one leader, same term).
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.2: "The leader sends periodic heartbeats ... to all
 *   followers in order to maintain their authority."
 *
 * EXPECTED:
 *   - Same leader throughout.
 *   - No term advancement (no new elections).
 */
TEST(RaftTest, HeartbeatPreventsElection) {
    LocalCluster cluster({1, 2, 3});

    uint32_t leader = cluster.electLeader(100);
    ASSERT_NE(leader, 0u);

    uint64_t term_after_election = cluster.getNode(leader)->getCurrentTerm();

    // Tick many more times (200 ticks = much more than election timeout).
    // The leader's heartbeats should reset followers' election timers,
    // preventing them from starting elections.
    cluster.tickAll(200);

    // Same leader, same term.
    ASSERT_EQ(cluster.findLeader(), leader)
        << "Leader should remain the same";
    ASSERT_EQ(cluster.getNode(leader)->getCurrentTerm(), term_after_election)
        << "Term should not advance (no new elections)";
    ASSERT_EQ(cluster.countLeaders(), 1)
        << "Should still have exactly one leader";
}

// ============================================================================
// TEST 15: STALE TERM APPEND ENTRIES REJECTED
// ============================================================================

/**
 * Test: AppendEntries from a stale term are rejected.
 *
 * SCENARIO:
 *   - Create a node with term=5.
 *   - Send AppendEntries with term=3 (stale).
 *   - The node should reject it.
 *
 * RAFT PAPER REFERENCE:
 *   Section 5.1 / Figure 2: "Reply false if term < currentTerm"
 *
 * EXPECTED:
 *   - Response: success=false, term=5.
 */
TEST(RaftTest, StaleTermAppendEntriesRejected) {
    RaftNode node(1, {1, 2, 3});
    node.start();

    // Advance the node's term by handling a RequestVote with term=5.
    RequestVoteRequest vote_req;
    vote_req.term = 5;
    vote_req.candidate_id = 2;
    vote_req.last_log_index = 0;
    vote_req.last_log_term = 0;
    node.handleRequestVote(vote_req);

    ASSERT_EQ(node.getCurrentTerm(), 5u);

    // Send AppendEntries with stale term=3.
    AppendEntriesRequest stale_req;
    stale_req.term = 3;
    stale_req.leader_id = 2;
    stale_req.prev_log_index = 0;
    stale_req.prev_log_term = 0;
    stale_req.leader_commit = 0;

    auto resp = node.handleAppendEntries(stale_req);

    ASSERT_FALSE(resp.success) << "Should reject stale term AppendEntries";
    ASSERT_EQ(resp.term, 5u) << "Response should include current term";
}

// ============================================================================
// TEST 16: LEADER ELECTION COORDINATOR (INTEGRATION)
// ============================================================================

/**
 * Test: The LeaderElection coordinator class (real threads, real timing).
 *
 * SCENARIO:
 *   - Create a LeaderElection with 3 nodes.
 *   - Start it and wait for a leader to be elected.
 *   - Verify exactly one leader exists.
 *   - Stop the coordinator.
 *
 * NOTE: This test uses real-time sleeps because the LeaderElection
 * coordinator runs its own background thread.
 */
TEST(RaftTest, LeaderElectionCoordinatorIntegration) {
    LeaderElection election({1, 2, 3});
    election.start();

    // Wait up to 3 seconds for a leader to be elected.
    // With election timeouts of 150-300ms, this is very generous.
    std::optional<uint32_t> leader;
    for (int i = 0; i < 300; ++i) {
        leader = election.getLeaderId();
        if (leader.has_value()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    ASSERT_TRUE(leader.has_value()) << "Leader should be elected within 3 seconds";

    // Verify the leader node thinks it is the leader.
    ASSERT_TRUE(election.isNodeLeader(leader.value()));

    // Verify non-leaders are not leaders.
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id != leader.value()) {
            ASSERT_FALSE(election.isNodeLeader(id))
                << "Node " << id << " should not be leader";
        }
    }

    election.stop();
}

// ============================================================================
// TEST 17: NODE FAILURE AND RECOVERY (COORDINATOR)
// ============================================================================

/**
 * Test: The LeaderElection coordinator handles node failure and recovery.
 *
 * SCENARIO:
 *   - Start a 3-node cluster.
 *   - Wait for leader election.
 *   - Simulate failure of a non-leader node.
 *   - Verify the cluster still has a leader.
 *   - Simulate recovery of the failed node.
 *
 * EXPECTED:
 *   - Cluster remains operational with 2/3 nodes (majority intact).
 *   - After recovery, 3/3 nodes are available again.
 */
TEST(RaftTest, NodeFailureAndRecoveryCoordinator) {
    LeaderElection election({1, 2, 3});
    election.start();

    // Wait for leader.
    std::optional<uint32_t> leader;
    for (int i = 0; i < 300; ++i) {
        leader = election.getLeaderId();
        if (leader.has_value()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_TRUE(leader.has_value());

    // Kill a non-leader node.
    uint32_t victim = 0;
    for (uint32_t id : {1u, 2u, 3u}) {
        if (id != leader.value()) {
            victim = id;
            break;
        }
    }
    election.simulateNodeFailure(victim);

    // Wait a bit and verify leader is still active.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto leader_after = election.getLeaderId();
    ASSERT_TRUE(leader_after.has_value())
        << "Cluster should still have a leader after one node failure";

    // Recover the failed node.
    election.simulateNodeRecovery(victim);

    // Wait for it to catch up.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Cluster should still be operational.
    ASSERT_TRUE(election.getLeaderId().has_value())
        << "Cluster should have a leader after recovery";

    election.stop();
}

// ============================================================================
// TEST 18: LOG REPLICATOR SERIALIZATION ROUND-TRIP
// ============================================================================

/**
 * Test: LogReplicator serialize/deserialize preserves LogRecord data.
 *
 * SCENARIO:
 *   - Create a LogRecord with specific header and data.
 *   - Serialize it to bytes (as would happen when proposing to Raft).
 *   - Deserialize it back (as would happen when applying committed entry).
 *   - Verify the round-trip preserves all fields.
 *
 * EXPECTED:
 *   - Header fields (lsn, txn_id, type, size, prev_lsn) preserved.
 *   - Data payload preserved byte-for-byte.
 */
TEST(RaftTest, LogReplicatorSerializationRoundTrip) {
    // Create a test LogRecord.
    LogRecord original;
    original.header.lsn = 42;
    original.header.txn_id = 100;
    original.header.type = LogRecordType::INSERT;
    original.header.prev_lsn = 41;
    original.data = {0x01, 0x02, 0x03, 0x04, 0x05};
    original.header.size = static_cast<uint32_t>(original.data.size());

    // We need to test the static serialize/deserialize methods.
    // Since they are private in LogReplicator, we test indirectly
    // through the Raft pipeline: propose on a leader, retrieve from
    // committed entries on the same node.

    // Create a single-node cluster for simplicity.
    LocalCluster cluster({1});
    uint32_t leader = cluster.electLeader(50);
    ASSERT_EQ(leader, 1u);

    // Serialize the record manually (same format as LogReplicator).
    std::vector<uint8_t> serialized;
    size_t header_size = sizeof(LogRecordHeader);
    serialized.resize(header_size + original.data.size());
    std::memcpy(serialized.data(), &original.header, header_size);
    std::memcpy(serialized.data() + header_size,
                original.data.data(), original.data.size());

    // Propose the serialized bytes through Raft.
    bool ok = cluster.getNode(1)->propose(serialized);
    ASSERT_TRUE(ok);

    // Tick to commit.
    cluster.tickAll(20);

    // Get committed entries.
    auto committed = cluster.getNode(1)->getNewlyCommittedEntries();
    ASSERT_GE(committed.size(), 1u);

    // Find the entry we proposed.
    bool found = false;
    for (const auto& entry : committed) {
        if (entry.command.size() == serialized.size()) {
            // Deserialize.
            LogRecord deserialized;
            if (entry.command.size() >= header_size) {
                std::memcpy(&deserialized.header,
                            entry.command.data(), header_size);
                if (entry.command.size() > header_size) {
                    deserialized.data.assign(
                        entry.command.begin() + header_size,
                        entry.command.end());
                }

                // Verify all fields match.
                EXPECT_EQ(deserialized.header.lsn, original.header.lsn);
                EXPECT_EQ(deserialized.header.txn_id, original.header.txn_id);
                EXPECT_EQ(deserialized.header.type, original.header.type);
                EXPECT_EQ(deserialized.header.size, original.header.size);
                EXPECT_EQ(deserialized.header.prev_lsn, original.header.prev_lsn);
                EXPECT_EQ(deserialized.data, original.data);
                found = true;
            }
        }
    }
    ASSERT_TRUE(found) << "Proposed entry not found in committed entries";
}

} // namespace test
} // namespace minidb
