/**
 * ============================================================================
 * FILE: raft.h
 * ============================================================================
 * PURPOSE:
 *   Raft Consensus State Machine -- the core of our distributed replication
 *   system. Implements the state machine described in the Raft paper:
 *   "In Search of an Understandable Consensus Algorithm" (Ongaro & Ousterhout, 2014)
 *
 * WHAT YOU WILL LEARN:
 *   - How distributed consensus works (agreement among N servers)
 *   - Raft node states: FOLLOWER, CANDIDATE, LEADER
 *   - Term numbers and their role in preventing stale leaders
 *   - Raft log entries and the concept of committed vs uncommitted
 *   - Why randomized election timeouts prevent split votes
 *
 * WHY RAFT EXISTS (THE PROBLEM IT SOLVES):
 *   In a distributed database, data is replicated across multiple servers for
 *   fault tolerance. But who decides the "truth"? If two servers disagree,
 *   which one is correct?
 *
 *   Consensus algorithms solve this: they ensure that all servers agree on the
 *   same sequence of operations, even when some servers crash or are unreachable.
 *
 *   Raft is easier to understand than Paxos (its predecessor) while providing
 *   the same safety guarantees. It decomposes consensus into three sub-problems:
 *     1. Leader election   (who is in charge?)
 *     2. Log replication   (replicate the leader's decisions)
 *     3. Safety            (guarantee consistency)
 *
 * KEY RAFT INVARIANTS (from Section 5.4 of the Raft paper):
 *   1. Election Safety:    At most one leader per term.
 *   2. Leader Append-Only: A leader never overwrites or deletes its log entries.
 *   3. Log Matching:       If two logs have an entry with the same index and term,
 *                          all preceding entries are identical.
 *   4. Leader Completeness: If an entry is committed in a given term, it will be
 *                          present in the logs of all leaders for higher terms.
 *   5. State Machine Safety: If a server has applied a log entry at a given index,
 *                          no other server will ever apply a different entry for
 *                          that same index.
 *
 * COMPARISON WITH REAL SYSTEMS:
 *   - etcd (Kubernetes):     Uses Raft for configuration consensus
 *   - CockroachDB:           Raft for each range of data
 *   - TiKV (TiDB storage):   Raft per region
 *   - Consul (HashiCorp):    Raft for service discovery data
 *   - MongoDB (since 3.2):   Uses a Raft-like protocol for replica sets
 *
 * DESIGN DECISIONS:
 *   1. In-memory log (educational simplicity; production would persist to disk)
 *   2. Simulated RPCs via function calls (no real network in the state machine)
 *   3. Timeouts are configurable and larger than the paper suggests (educational)
 *   4. Single-threaded state machine; external caller manages threading
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "common/logger.h"
#include <cstdint>
#include <string>
#include <vector>
#include <optional>
#include <mutex>
#include <random>
#include <chrono>
#include <functional>
#include <unordered_map>
#include <atomic>

namespace minidb {

// ============================================================================
// RAFT NODE STATES
// ============================================================================

/**
 * RaftNodeState -- the three possible states of a Raft server.
 *
 * From Section 5.1 of the Raft paper:
 *   "At any given time each server is in one of three states:
 *    leader, follower, or candidate."
 *
 * STATE TRANSITIONS:
 *
 *   [Start] --> FOLLOWER
 *                  |
 *          (election timeout, no heartbeat)
 *                  |
 *                  v
 *              CANDIDATE ----(wins election)----> LEADER
 *                  |                                  |
 *          (discovers higher term)          (discovers higher term)
 *                  |                                  |
 *                  v                                  v
 *              FOLLOWER <----(heartbeat)---------- FOLLOWER
 *
 * FOLLOWER:
 *   - Passive: only responds to RPCs from leaders and candidates
 *   - If election timeout elapses without receiving AppendEntries from
 *     current leader or granting vote to candidate -> becomes CANDIDATE
 *
 * CANDIDATE:
 *   - On conversion: increments currentTerm, votes for self, sends
 *     RequestVote RPCs to all other servers
 *   - If votes from majority -> becomes LEADER
 *   - If AppendEntries from new leader -> steps down to FOLLOWER
 *   - If election timeout elapses -> starts new election
 *
 * LEADER:
 *   - Sends periodic heartbeats (empty AppendEntries) to maintain authority
 *   - Handles all client requests (if follower receives request, redirects)
 *   - Steps down to FOLLOWER if discovers a higher term
 */
enum class RaftNodeState {
    FOLLOWER,
    CANDIDATE,
    LEADER
};

/**
 * Helper: convert RaftNodeState to a human-readable string for logging.
 */
inline std::string raftStateToString(RaftNodeState state) {
    switch (state) {
        case RaftNodeState::FOLLOWER:  return "FOLLOWER";
        case RaftNodeState::CANDIDATE: return "CANDIDATE";
        case RaftNodeState::LEADER:    return "LEADER";
        default:                       return "UNKNOWN";
    }
}

// ============================================================================
// RAFT LOG ENTRY
// ============================================================================

/**
 * RaftLogEntry -- a single entry in the replicated Raft log.
 *
 * From Section 5.3 of the Raft paper:
 *   "Each log entry stores a state machine command along with the term
 *    number when the entry was received by the leader."
 *
 * FIELDS:
 *   term:    The term in which this entry was created. This is critical for
 *            the Log Matching Property: if two entries in different logs have
 *            the same index and term, they store the same command.
 *
 *   index:   The position of this entry in the log (1-based, as in the paper).
 *            Index 0 is a sentinel (no real entry).
 *
 *   command: The actual state machine command (in our case, serialized WAL
 *            data). The Raft algorithm does not interpret this -- it just
 *            ensures all servers agree on the same sequence of commands.
 *
 * WHY TERM NUMBERS MATTER:
 *   Terms act as a logical clock in Raft. They allow servers to detect
 *   obsolete information. If a server's current term is smaller than
 *   another's, it updates its term and reverts to follower state. This
 *   prevents stale leaders from causing inconsistency.
 *
 * EXAMPLE LOG (three servers, leader has index 1-5):
 *   Index:  1    2    3    4    5
 *   Term:   1    1    1    2    2
 *   Cmd:   "x=1" "y=2" "z=3" "x=4" "y=5"
 *
 *   If commitIndex = 3, entries 1-3 are committed (applied to state machine).
 *   Entries 4-5 are tentative (may be rolled back if leader crashes).
 */
struct RaftLogEntry {
    uint64_t term;              // Term when entry was received by leader
    uint64_t index;             // Position in log (1-based)
    std::vector<uint8_t> command;  // Serialized state machine command (WAL data)

    RaftLogEntry()
        : term(0), index(0) {}

    RaftLogEntry(uint64_t term, uint64_t index, const std::vector<uint8_t>& cmd)
        : term(term), index(index), command(cmd) {}
};

// ============================================================================
// RPC STRUCTURES
// ============================================================================

/**
 * RequestVoteRequest -- sent by candidates to gather votes.
 *
 * From Section 5.2 of the Raft paper:
 *   Invoked by candidates to gather votes.
 *
 * FIELDS:
 *   term:          Candidate's term (incremented before election starts).
 *   candidate_id:  The ID of the server requesting the vote.
 *   last_log_index: Index of candidate's last log entry (for up-to-date check).
 *   last_log_term:  Term of candidate's last log entry (for up-to-date check).
 *
 * WHY last_log_index AND last_log_term:
 *   Raft's "Election Restriction" (Section 5.4.1):
 *   A voter denies its vote if the candidate's log is LESS up-to-date than
 *   the voter's own log. "Up-to-date" is defined as:
 *     - Higher last log term wins, OR
 *     - Same last log term: longer log (higher index) wins
 *   This guarantees that any elected leader has all committed entries.
 */
struct RequestVoteRequest {
    uint64_t term;
    uint32_t candidate_id;
    uint64_t last_log_index;
    uint64_t last_log_term;
};

/**
 * RequestVoteResponse -- reply to a RequestVote RPC.
 *
 * FIELDS:
 *   term:          The responder's currentTerm, for candidate to update itself.
 *   vote_granted:  True if the voter grants its vote.
 *
 * RULES FOR GRANTING A VOTE (Section 5.2 & 5.4.1):
 *   1. Voter's currentTerm <= candidate's term.
 *   2. Voter has not already voted in this term, OR voted for this candidate.
 *   3. Candidate's log is at least as up-to-date as voter's log.
 */
struct RequestVoteResponse {
    uint64_t term;
    bool vote_granted;
};

/**
 * AppendEntriesRequest -- sent by leader for log replication and heartbeats.
 *
 * From Section 5.3 of the Raft paper:
 *   Invoked by leader to replicate log entries; also used as heartbeat.
 *
 * FIELDS:
 *   term:           Leader's term.
 *   leader_id:      So followers can redirect clients.
 *   prev_log_index: Index of log entry immediately preceding new ones.
 *   prev_log_term:  Term of prev_log_index entry.
 *   entries:        Log entries to store (empty for heartbeat).
 *   leader_commit:  Leader's commitIndex.
 *
 * WHY prev_log_index AND prev_log_term:
 *   These implement the "Log Matching Property" consistency check. A follower
 *   rejects AppendEntries if it does not have an entry at prev_log_index with
 *   term prev_log_term. The leader then decrements prev_log_index and retries.
 *   This ensures logs are identical up to the point of new entries.
 *
 * HEARTBEATS:
 *   Heartbeats are AppendEntries RPCs with an empty entries vector. They
 *   prevent followers from starting elections. The leader sends heartbeats
 *   at a fixed interval (heartbeat_interval < election_timeout).
 */
struct AppendEntriesRequest {
    uint64_t term;
    uint32_t leader_id;
    uint64_t prev_log_index;
    uint64_t prev_log_term;
    std::vector<RaftLogEntry> entries;
    uint64_t leader_commit;
};

/**
 * AppendEntriesResponse -- reply to an AppendEntries RPC.
 *
 * FIELDS:
 *   term:    The responder's currentTerm, for leader to update itself.
 *   success: True if follower contained entry matching prev_log_index/term.
 *
 * ON FAILURE (success == false):
 *   The leader knows the follower's log is inconsistent at prev_log_index.
 *   It decrements nextIndex for that follower and retries, walking backward
 *   until it finds the point of agreement.
 *
 * OPTIMIZATION (not implemented here, but in production systems):
 *   Include the conflicting term and the first index of that term so the
 *   leader can skip entire terms instead of decrementing one by one.
 */
struct AppendEntriesResponse {
    uint64_t term;
    bool success;
};

// ============================================================================
// RAFT STATE MACHINE
// ============================================================================

/**
 * RaftNode -- the core Raft consensus state machine for a single server.
 *
 * This class encapsulates ALL persistent and volatile state described in
 * Figure 2 of the Raft paper, plus the state transition logic.
 *
 * PERSISTENT STATE (on all servers -- survives crashes):
 *   currentTerm:  Latest term server has seen (initialized to 0, increases
 *                 monotonically). Analogous to a "logical clock."
 *   votedFor:     CandidateId that received vote in current term (or nullopt).
 *   log[]:        Log entries; each entry contains command for state machine
 *                 and term when entry was received by leader.
 *
 * VOLATILE STATE (on all servers -- lost on crash, rebuilt from log):
 *   commitIndex:  Index of highest log entry known to be committed
 *                 (initialized to 0, increases monotonically).
 *   lastApplied:  Index of highest log entry applied to state machine
 *                 (initialized to 0, increases monotonically).
 *
 * VOLATILE STATE (on leaders -- reinitialized after election):
 *   nextIndex[]:  For each server, index of the next log entry to send to
 *                 that server (initialized to leader's last log index + 1).
 *   matchIndex[]: For each server, index of highest log entry known to be
 *                 replicated on server (initialized to 0, increases monotonically).
 *
 * THREAD SAFETY:
 *   All public methods acquire an internal mutex. The caller is expected to
 *   drive the state machine by calling tick() periodically and dispatching
 *   RPC handlers. The state machine itself does not create threads.
 *
 * USAGE PATTERN:
 *   RaftNode node(1, {1, 2, 3});  // Node 1 in a 3-node cluster
 *   node.start();
 *
 *   // In a loop:
 *   node.tick();  // Advance timers, trigger elections/heartbeats
 *
 *   // On receiving RPCs from other nodes:
 *   auto resp = node.handleRequestVote(request);
 *   auto resp = node.handleAppendEntries(request);
 *
 *   // To propose a new command (only succeeds on leader):
 *   bool ok = node.propose(command_bytes);
 */
class RaftNode {
public:
    /**
     * Construct a Raft node.
     *
     * @param node_id   Unique identifier for this server in the cluster.
     * @param peer_ids  IDs of all servers in the cluster (including this one).
     *
     * WHY node_id AND peer_ids:
     *   Raft requires knowing the cluster membership to calculate majorities.
     *   A majority is (N/2 + 1) where N = total servers. For a 3-node cluster,
     *   majority = 2; for 5 nodes, majority = 3.
     *
     *   Example: peer_ids = {1, 2, 3}
     *   Node 1 knows it needs votes from at least 2 servers (including itself)
     *   to win an election.
     */
    RaftNode(uint32_t node_id, const std::vector<uint32_t>& peer_ids);

    /**
     * Start the Raft node. Initializes as FOLLOWER with a fresh election timer.
     *
     * WHY START AS FOLLOWER:
     *   Section 5.2 of the Raft paper: "Servers start up as followers."
     *   No server assumes it is the leader. This prevents split-brain on startup
     *   when multiple servers boot simultaneously.
     */
    void start();

    /**
     * Stop the Raft node. Resets state for clean shutdown.
     */
    void stop();

    // ========================================================================
    // TIMER / TICK
    // ========================================================================

    /**
     * Advance the Raft state machine by one "tick."
     *
     * The caller should invoke tick() at a regular interval (e.g., every 10ms).
     * tick() checks whether election or heartbeat timeouts have expired and
     * triggers the appropriate actions.
     *
     * WHY A TICK-BASED DESIGN:
     *   Rather than using real OS timers (which are tricky to test), we use a
     *   logical tick counter. The caller controls the passage of time. This
     *   makes the state machine deterministic and easy to unit test.
     *
     *   etcd's Raft implementation uses the same pattern:
     *     https://github.com/etcd-io/raft (see raft.go tickElection/tickHeartbeat)
     *
     * ACTIONS ON TICK:
     *   - FOLLOWER/CANDIDATE: Increment elapsed ticks. If >= election timeout,
     *     start a new election.
     *   - LEADER: Increment elapsed ticks. If >= heartbeat interval, send
     *     heartbeats (empty AppendEntries) to all followers.
     */
    void tick();

    // ========================================================================
    // RPC HANDLERS
    // ========================================================================

    /**
     * Handle an incoming RequestVote RPC.
     *
     * @param request The RequestVote request from a candidate.
     * @return Response indicating whether vote was granted.
     *
     * ALGORITHM (from Section 5.2 and 5.4.1 of the Raft paper):
     *
     *   1. If request.term < currentTerm:
     *        Reply false (reject stale candidate)
     *
     *   2. If request.term > currentTerm:
     *        Update currentTerm, revert to FOLLOWER, clear votedFor
     *        (Raft's "terms as logical clocks" rule)
     *
     *   3. If votedFor is null or votedFor == candidateId:
     *        Check if candidate's log is at least as up-to-date as ours:
     *          a. Compare last log terms first (higher term = more up-to-date)
     *          b. If terms equal, compare last log indexes (longer = more up-to-date)
     *        If up-to-date: grant vote, reset election timer
     *        Else: deny vote
     *
     *   4. Reply with currentTerm and vote_granted
     *
     * WHY RESET ELECTION TIMER ON GRANTING VOTE:
     *   If we grant a vote, we give the candidate time to win the election
     *   and start sending heartbeats. Without the reset, we might time out
     *   and start our own election, splitting the vote.
     */
    RequestVoteResponse handleRequestVote(const RequestVoteRequest& request);

    /**
     * Handle an incoming AppendEntries RPC.
     *
     * @param request The AppendEntries request from the leader.
     * @return Response indicating success or failure.
     *
     * ALGORITHM (from Section 5.3 of the Raft paper):
     *
     *   1. If request.term < currentTerm:
     *        Reply false (reject stale leader)
     *
     *   2. If request.term >= currentTerm:
     *        Recognize the sender as a legitimate leader.
     *        Update currentTerm if needed, revert to FOLLOWER, reset election timer.
     *
     *   3. Log consistency check:
     *        If log does not contain an entry at prev_log_index with term
     *        prev_log_term, reply false. (The leader will retry with a
     *        lower prev_log_index.)
     *
     *   4. Conflict resolution:
     *        If an existing entry conflicts with a new one (same index,
     *        different terms), delete the existing entry and all that follow it.
     *
     *   5. Append any new entries not already in the log.
     *
     *   6. Update commitIndex:
     *        If leader_commit > commitIndex, set commitIndex to
     *        min(leader_commit, index of last new entry).
     *
     *   7. Reply true.
     *
     * HEARTBEATS:
     *   When entries is empty, this is a heartbeat. Steps 3-5 become no-ops
     *   (prev_log_index/term still checked, but no entries appended). Step 6
     *   may still advance commitIndex.
     */
    AppendEntriesResponse handleAppendEntries(const AppendEntriesRequest& request);

    // ========================================================================
    // CLIENT INTERFACE
    // ========================================================================

    /**
     * Propose a new command to the Raft log (leader only).
     *
     * @param command Serialized state machine command.
     * @return true if this node is the leader and the command was appended
     *         to the log; false if this node is not the leader.
     *
     * NOTE: Returning true does NOT mean the command is committed. It only
     * means the leader has appended it to its local log and will attempt to
     * replicate it. The command is committed once a majority of servers have
     * replicated it (checked in tick() via advanceCommitIndex).
     *
     * WHY ONLY LEADER CAN PROPOSE:
     *   Raft guarantees consistency by funneling all state changes through
     *   the leader. If a client contacts a follower, the follower should
     *   redirect to the leader. This ensures a total ordering of commands.
     */
    bool propose(const std::vector<uint8_t>& command);

    // ========================================================================
    // STATE ACCESSORS (for testing, monitoring, and wiring)
    // ========================================================================

    RaftNodeState getState() const;
    uint64_t getCurrentTerm() const;
    uint32_t getNodeId() const { return node_id_; }
    std::optional<uint32_t> getVotedFor() const;
    uint64_t getCommitIndex() const;
    uint64_t getLastApplied() const;
    uint64_t getLastLogIndex() const;
    uint64_t getLastLogTerm() const;
    std::optional<uint32_t> getLeaderId() const;
    const std::vector<RaftLogEntry>& getLog() const;
    bool isLeader() const;

    /**
     * Get the list of entries that have been committed but not yet applied.
     * After calling this, lastApplied is advanced to commitIndex.
     *
     * This is the interface between Raft and the application state machine.
     * The caller (ReplicationManager) retrieves newly committed entries and
     * applies them to the WAL / storage engine.
     *
     * WHY SEPARATE COMMIT AND APPLY:
     *   Raft commits entries (majority agreement) but the application may
     *   need to do its own processing before marking them as applied. This
     *   two-phase design allows the application to batch or order the apply
     *   step as needed.
     */
    std::vector<RaftLogEntry> getNewlyCommittedEntries();

    // ========================================================================
    // CALLBACKS -- how the state machine communicates with the network layer
    // ========================================================================

    /**
     * Callback type for sending RequestVote RPCs.
     * Signature: (target_node_id, request) -> void
     *
     * The RaftNode does not implement networking. When it needs to send an
     * RPC, it invokes this callback. The network layer (ReplicationManager)
     * registers a callback that actually transmits the message.
     */
    using SendRequestVoteFn =
        std::function<void(uint32_t target, const RequestVoteRequest& req)>;

    /**
     * Callback type for sending AppendEntries RPCs.
     * Signature: (target_node_id, request) -> void
     */
    using SendAppendEntriesFn =
        std::function<void(uint32_t target, const AppendEntriesRequest& req)>;

    void setSendRequestVote(SendRequestVoteFn fn) { send_request_vote_ = std::move(fn); }
    void setSendAppendEntries(SendAppendEntriesFn fn) { send_append_entries_ = std::move(fn); }

    // ========================================================================
    // RESPONSE HANDLERS -- called when RPC responses arrive asynchronously
    // ========================================================================

    /**
     * Handle the response to a RequestVote RPC we sent as a candidate.
     *
     * @param from_node  The node that responded.
     * @param response   The RequestVote response.
     *
     * ALGORITHM:
     *   1. If response.term > currentTerm: step down to FOLLOWER.
     *   2. If we are no longer a CANDIDATE (state changed): ignore.
     *   3. If vote_granted: record vote. If we have a majority, become LEADER.
     */
    void handleRequestVoteResponse(uint32_t from_node,
                                    const RequestVoteResponse& response);

    /**
     * Handle the response to an AppendEntries RPC we sent as a leader.
     *
     * @param from_node  The node that responded.
     * @param response   The AppendEntries response.
     *
     * ALGORITHM:
     *   1. If response.term > currentTerm: step down to FOLLOWER.
     *   2. If success: update nextIndex and matchIndex for that follower.
     *      Then try to advance commitIndex.
     *   3. If failure: decrement nextIndex for that follower (will retry on
     *      next heartbeat tick with an earlier prev_log_index).
     */
    void handleAppendEntriesResponse(uint32_t from_node,
                                      const AppendEntriesResponse& response);

private:
    // ========================================================================
    // INTERNAL HELPERS
    // ========================================================================

    /**
     * Start a new election: transition to CANDIDATE, increment term,
     * vote for self, reset election timer, send RequestVote to all peers.
     *
     * From Section 5.2: "To begin an election, a follower increments its
     * current term and transitions to candidate state. It then votes for
     * itself and issues RequestVote RPCs in parallel to each of the other
     * servers in the cluster."
     */
    void startElection();

    /**
     * Become leader: transition to LEADER state, initialize nextIndex[]
     * and matchIndex[], send initial heartbeats.
     *
     * From Section 5.2: "(upon election) send initial empty AppendEntries
     * RPCs (heartbeat) to each server; repeat during idle periods to
     * prevent election timeouts."
     *
     * nextIndex[i]  is initialized to the leader's last log index + 1.
     * matchIndex[i] is initialized to 0.
     */
    void becomeLeader();

    /**
     * Step down to FOLLOWER state, updating term if a higher term is seen.
     *
     * From the Raft paper: "If a candidate or leader discovers that its
     * term is out of date, it immediately reverts to follower state."
     *
     * @param new_term The term to adopt (must be >= currentTerm).
     */
    void stepDownToFollower(uint64_t new_term);

    /**
     * Send heartbeats (empty AppendEntries) to all peers.
     * Also sends any un-replicated log entries that each peer needs.
     *
     * This is called periodically by tick() when the node is LEADER, and
     * also called immediately upon becoming leader.
     */
    void sendHeartbeats();

    /**
     * Send AppendEntries RPC to a specific peer with the entries they need.
     *
     * @param peer_id The target peer.
     *
     * Uses nextIndex[peer_id] to determine which entries to send.
     */
    void sendAppendEntriesToPeer(uint32_t peer_id);

    /**
     * Attempt to advance commitIndex based on matchIndex values.
     *
     * From Section 5.3 and 5.4.2:
     *   "If there exists an N such that N > commitIndex, a majority of
     *    matchIndex[i] >= N, and log[N].term == currentTerm:
     *    set commitIndex = N."
     *
     * WHY CHECK log[N].term == currentTerm:
     *   A leader can only commit entries from its own term (not from previous
     *   terms). Entries from earlier terms become committed indirectly when
     *   a later entry from the current term is committed.
     *   See Figure 8 in the Raft paper for a subtle counterexample.
     */
    void advanceCommitIndex();

    /**
     * Reset the election timer with a new randomized timeout.
     *
     * WHY RANDOMIZED TIMEOUTS (Section 5.2):
     *   If all servers used the same election timeout, they would all start
     *   elections simultaneously after the leader fails, resulting in
     *   perpetual split votes (no one gets a majority). Randomization
     *   ensures that in most cases, one server times out before the others
     *   and wins election before others start.
     *
     *   The paper recommends 150-300ms. We use larger values (500-1000ms)
     *   for educational clarity and because we have no real network latency.
     */
    void resetElectionTimer();

    /**
     * Check if a candidate's log is at least as up-to-date as ours.
     *
     * From Section 5.4.1: "Raft determines which of two logs is more
     * up-to-date by comparing the index and term of the last entries in
     * the logs. If the logs have last entries with different terms, then
     * the log with the later term is more up-to-date. If the logs end
     * with the same term, then whichever log is longer is more up-to-date."
     *
     * @param candidate_last_log_term  The candidate's last log entry term.
     * @param candidate_last_log_index The candidate's last log entry index.
     * @return true if the candidate's log is at least as up-to-date as ours.
     */
    bool isLogUpToDate(uint64_t candidate_last_log_term,
                       uint64_t candidate_last_log_index) const;

    /**
     * Get the majority count needed for this cluster.
     * majority = floor(N/2) + 1 where N = total servers.
     *
     * Examples:
     *   3 nodes -> majority = 2
     *   5 nodes -> majority = 3
     *   7 nodes -> majority = 4
     */
    size_t getMajority() const;

    // ========================================================================
    // STATE
    // ========================================================================

    // --- Identity ---
    uint32_t node_id_;                      // This server's unique ID
    std::vector<uint32_t> peer_ids_;        // All server IDs in the cluster

    // --- Persistent state (Figure 2 of the Raft paper) ---
    uint64_t current_term_;                 // Latest term this server has seen
    std::optional<uint32_t> voted_for_;     // CandidateId we voted for in current term
    std::vector<RaftLogEntry> log_;         // Log entries (index 0 is sentinel)

    // --- Volatile state on all servers ---
    uint64_t commit_index_;                 // Highest log entry known to be committed
    uint64_t last_applied_;                 // Highest log entry applied to state machine
    RaftNodeState state_;                   // Current state: FOLLOWER/CANDIDATE/LEADER

    // --- Volatile state on leaders (reinitialized after election) ---
    std::unordered_map<uint32_t, uint64_t> next_index_;   // For each peer: next entry to send
    std::unordered_map<uint32_t, uint64_t> match_index_;  // For each peer: highest replicated

    // --- Election bookkeeping ---
    std::unordered_map<uint32_t, bool> votes_received_;   // Votes received in current election
    std::optional<uint32_t> leader_id_;                    // Known leader ID (for redirecting clients)

    // --- Timers (tick-based) ---
    uint64_t election_timeout_ticks_;       // Randomized election timeout in ticks
    uint64_t heartbeat_interval_ticks_;     // Heartbeat interval in ticks
    uint64_t elapsed_ticks_;                // Ticks since last relevant event

    // --- Timer configuration (in ticks) ---
    static constexpr uint64_t MIN_ELECTION_TIMEOUT = 15;   // ~150ms if tick = 10ms
    static constexpr uint64_t MAX_ELECTION_TIMEOUT = 30;   // ~300ms if tick = 10ms
    static constexpr uint64_t HEARTBEAT_INTERVAL = 5;      // ~50ms if tick = 10ms

    // --- RNG for election timeout randomization ---
    std::mt19937 rng_;

    // --- Network callbacks ---
    SendRequestVoteFn send_request_vote_;
    SendAppendEntriesFn send_append_entries_;

    // --- Thread safety ---
    mutable std::mutex mutex_;

    // --- Running flag ---
    bool running_;
};

} // namespace minidb
// raft: persistent vote tracking across restarts
