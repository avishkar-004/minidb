/**
 * ============================================================================
 * FILE: raft.cpp
 * ============================================================================
 * PURPOSE:
 *   Implementation of the Raft consensus state machine. This is the heart
 *   of the distributed replication system.
 *
 * REFERENCE:
 *   "In Search of an Understandable Consensus Algorithm (Extended Version)"
 *   Diego Ongaro and John Ousterhout, 2014
 *   https://raft.github.io/raft.pdf
 *
 * IMPLEMENTATION NOTES:
 *
 *   The code follows Figure 2 of the Raft paper as closely as possible.
 *   Each method references the relevant section of the paper so you can
 *   read the paper and code side by side.
 *
 *   IMPORTANT SIMPLIFICATION:
 *   In a production Raft implementation, persistent state (currentTerm,
 *   votedFor, log[]) must be written to stable storage before responding
 *   to any RPC. We skip this for educational clarity -- our state lives
 *   only in memory. This means a crash loses all state. A real system
 *   would use a WAL or LevelDB-like store for Raft metadata.
 *
 * KEY INVARIANT MAINTAINED BY THIS CODE:
 *   At most one leader per term. This is guaranteed by:
 *     1. Each server votes for at most one candidate per term.
 *     2. A candidate needs a majority to win.
 *     3. Majorities of any two sets overlap (pigeonhole principle).
 *   Therefore, two candidates cannot both get majorities in the same term.
 * ============================================================================
 */

#include "replication/raft.h"
#include <algorithm>
#include <cassert>

namespace minidb {

// ============================================================================
// CONSTRUCTOR
// ============================================================================

/**
 * Initialize a Raft node with its identity and cluster membership.
 *
 * The node starts in a "cold" state -- it must be explicitly started via
 * start(). This separation allows the caller to configure callbacks before
 * the node begins participating in elections.
 *
 * LOG INITIALIZATION:
 *   We insert a sentinel entry at index 0 with term 0. This simplifies
 *   boundary conditions throughout the code: every real entry has a
 *   preceding entry (at worst, the sentinel). Many Raft implementations
 *   use this trick (e.g., etcd's Raft library).
 */
RaftNode::RaftNode(uint32_t node_id, const std::vector<uint32_t>& peer_ids)
    : node_id_(node_id),
      peer_ids_(peer_ids),
      current_term_(0),
      voted_for_(std::nullopt),
      commit_index_(0),
      last_applied_(0),
      state_(RaftNodeState::FOLLOWER),
      leader_id_(std::nullopt),
      election_timeout_ticks_(0),
      heartbeat_interval_ticks_(HEARTBEAT_INTERVAL),
      elapsed_ticks_(0),
      rng_(std::random_device{}()),
      running_(false) {

    // Insert sentinel log entry at index 0.
    // This entry is never replicated or committed -- it is a bookkeeping trick.
    // With a sentinel, getLastLogIndex() returns 0 when the log is empty,
    // and we never have to special-case "empty log" in AppendEntries.
    RaftLogEntry sentinel;
    sentinel.term = 0;
    sentinel.index = 0;
    log_.push_back(sentinel);

    LOG_INFO("RaftNode " + std::to_string(node_id_) +
             " created (cluster size: " + std::to_string(peer_ids_.size()) + ")");
}

// ============================================================================
// START / STOP
// ============================================================================

/**
 * Start the Raft node.
 *
 * Section 5.2: "When servers start up, they begin as followers."
 * We initialize the election timer with a randomized timeout so that
 * not all servers start elections at the same time.
 */
void RaftNode::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return;

    running_ = true;
    state_ = RaftNodeState::FOLLOWER;
    resetElectionTimer();

    LOG_INFO("RaftNode " + std::to_string(node_id_) + " started as FOLLOWER");
}

/**
 * Stop the Raft node. Clears running flag so tick() becomes a no-op.
 */
void RaftNode::stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    LOG_INFO("RaftNode " + std::to_string(node_id_) + " stopped");
}

// ============================================================================
// TICK -- the heartbeat of the state machine
// ============================================================================

/**
 * Advance the Raft state machine by one tick.
 *
 * This is the main driver of the Raft protocol. The caller invokes this
 * periodically (e.g., every 10ms). Based on the node's current state,
 * tick() either checks the election timeout or the heartbeat interval.
 *
 * DESIGN RATIONALE (why tick-based, not real timers):
 *   Real timers are non-deterministic and hard to test. A tick-based design
 *   makes the state machine a pure function of inputs (ticks, RPCs), which
 *   enables deterministic unit testing. This is the same approach used by
 *   etcd's Raft library (Go) and Hashicorp's Raft library.
 */
void RaftNode::tick() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return;

    elapsed_ticks_++;

    switch (state_) {
        case RaftNodeState::FOLLOWER:
        case RaftNodeState::CANDIDATE:
            // Section 5.2: "If a follower receives no communication over a
            // period of time called the election timeout, then it assumes
            // there is no viable leader and begins an election."
            //
            // For candidates: "If the election timeout elapses, start a
            // new election" (handles split vote by trying again).
            if (elapsed_ticks_ >= election_timeout_ticks_) {
                LOG_INFO("RaftNode " + std::to_string(node_id_) +
                         " election timeout expired (elapsed=" +
                         std::to_string(elapsed_ticks_) +
                         ", timeout=" + std::to_string(election_timeout_ticks_) +
                         ") -> starting election");
                startElection();
            }
            break;

        case RaftNodeState::LEADER:
            // Section 5.2: Leaders "send periodic heartbeats ... to all
            // followers in order to maintain their authority."
            //
            // Heartbeats are empty AppendEntries RPCs. They serve two purposes:
            //   1. Prevent followers from starting elections.
            //   2. Carry the leader's commitIndex to followers.
            if (elapsed_ticks_ >= heartbeat_interval_ticks_) {
                sendHeartbeats();
                elapsed_ticks_ = 0;  // Reset heartbeat timer
            }
            break;
    }
}

// ============================================================================
// HANDLE REQUEST VOTE
// ============================================================================

/**
 * Handle an incoming RequestVote RPC from a candidate.
 *
 * This implements the receiver logic described in Figure 2 and Section 5.2
 * and 5.4.1 of the Raft paper.
 *
 * CRITICAL SAFETY PROPERTY:
 *   Each server votes for at most one candidate in each term. Combined with
 *   the majority requirement, this ensures at most one leader per term
 *   (Election Safety).
 */
RequestVoteResponse RaftNode::handleRequestVote(const RequestVoteRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);

    RequestVoteResponse response;
    response.term = current_term_;
    response.vote_granted = false;

    if (!running_) return response;

    // Rule 1: "Reply false if term < currentTerm" (Section 5.1)
    //
    // WHY: A candidate with a lower term is stale. It was elected (or tried
    // to be elected) in an old term. We should not give it our vote because
    // there might already be a newer leader.
    if (request.term < current_term_) {
        LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                  " rejecting vote for " + std::to_string(request.candidate_id) +
                  " (stale term " + std::to_string(request.term) +
                  " < " + std::to_string(current_term_) + ")");
        return response;
    }

    // Rule 2: If we see a higher term, update our term and revert to follower.
    //
    // Section 5.1: "If a candidate or leader discovers that its term is out
    // of date, it immediately reverts to follower state."
    //
    // This is one of the most important rules in Raft. Terms act as a
    // logical clock. Seeing a higher term means our information is stale.
    if (request.term > current_term_) {
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " stepping down (RequestVote with higher term " +
                 std::to_string(request.term) + " > " +
                 std::to_string(current_term_) + ")");
        stepDownToFollower(request.term);
    }

    response.term = current_term_;

    // Rule 3: Grant vote if we haven't voted for someone else in this term.
    //
    // Section 5.2: "Each server will vote for at most one candidate in a
    // given term, on a first-come-first-served basis."
    bool can_vote = !voted_for_.has_value() ||
                    voted_for_.value() == request.candidate_id;

    // Rule 4: Check that candidate's log is at least as up-to-date as ours.
    //
    // Section 5.4.1 (Election Restriction): "The voter denies its vote if
    // its own log is more up-to-date than that of the candidate."
    //
    // This restriction ensures that the elected leader's log contains all
    // committed entries. Without it, a leader could be elected that is
    // missing committed entries, violating the Leader Completeness property.
    bool log_ok = isLogUpToDate(request.last_log_term, request.last_log_index);

    if (can_vote && log_ok) {
        voted_for_ = request.candidate_id;
        response.vote_granted = true;

        // Reset election timer: we gave someone a vote, so give them time
        // to win and start heartbeating before we start our own election.
        resetElectionTimer();

        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " voted for " + std::to_string(request.candidate_id) +
                 " in term " + std::to_string(current_term_));
    } else {
        LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                  " denied vote for " + std::to_string(request.candidate_id) +
                  " (can_vote=" + std::to_string(can_vote) +
                  ", log_ok=" + std::to_string(log_ok) + ")");
    }

    return response;
}

// ============================================================================
// HANDLE APPEND ENTRIES
// ============================================================================

/**
 * Handle an incoming AppendEntries RPC from the leader.
 *
 * This implements the receiver logic described in Figure 2, Section 5.3
 * of the Raft paper. It handles both heartbeats (empty entries) and
 * actual log replication.
 *
 * KEY CONCEPT -- LOG MATCHING PROPERTY:
 *   "If two entries in different logs have the same index and term, then
 *    the logs are identical in all preceding entries."
 *
 *   This is enforced by the consistency check in step 3 below. If the check
 *   fails, the leader retries with a lower prev_log_index until it finds the
 *   point where the logs agree.
 */
AppendEntriesResponse RaftNode::handleAppendEntries(const AppendEntriesRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);

    AppendEntriesResponse response;
    response.term = current_term_;
    response.success = false;

    if (!running_) return response;

    // Step 1: "Reply false if term < currentTerm" (Figure 2)
    //
    // WHY: A message from a leader in an old term is stale. There might be
    // a newer leader. We must not accept entries from stale leaders because
    // it could cause log divergence.
    if (request.term < current_term_) {
        LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                  " rejecting AppendEntries from " +
                  std::to_string(request.leader_id) +
                  " (stale term " + std::to_string(request.term) +
                  " < " + std::to_string(current_term_) + ")");
        return response;
    }

    // Step 2: Recognize this as a legitimate leader.
    //
    // If we see a term >= ours, this is a valid leader. We should:
    //   a. Update our term if theirs is higher.
    //   b. Revert to FOLLOWER if we are a CANDIDATE (someone else won).
    //   c. Reset election timer (leader is alive, no need to start election).
    //   d. Record the leader's ID (for redirecting clients).
    if (request.term > current_term_) {
        stepDownToFollower(request.term);
    } else if (state_ == RaftNodeState::CANDIDATE) {
        // We are a candidate in the same term, but someone else became leader.
        // Section 5.2: "While waiting for votes, a candidate may receive an
        // AppendEntries RPC from another server claiming to be leader. If the
        // leader's term ... is at least as large as the candidate's current
        // term, then the candidate recognizes the leader as legitimate."
        state_ = RaftNodeState::FOLLOWER;
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " stepping down from CANDIDATE -> FOLLOWER (leader " +
                 std::to_string(request.leader_id) + " in term " +
                 std::to_string(request.term) + ")");
    }

    // We have a valid leader -- reset election timer and record leader ID.
    resetElectionTimer();
    leader_id_ = request.leader_id;
    response.term = current_term_;

    // Step 3: Log consistency check.
    //
    // "Reply false if log doesn't contain an entry at prevLogIndex whose
    //  term matches prevLogTerm" (Figure 2)
    //
    // This is how Raft maintains the Log Matching Property. If the follower's
    // log doesn't match at prev_log_index, the leader knows it needs to send
    // earlier entries too.
    //
    // EDGE CASE: prev_log_index == 0 means "start from the beginning."
    // This always succeeds because every log has the sentinel at index 0.
    if (request.prev_log_index > 0) {
        // Check if we even have an entry at prev_log_index.
        if (request.prev_log_index >= log_.size()) {
            LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                      " rejecting AppendEntries: no entry at prevLogIndex " +
                      std::to_string(request.prev_log_index) +
                      " (log size: " + std::to_string(log_.size()) + ")");
            return response;
        }

        // Check if the term matches at prev_log_index.
        if (log_[request.prev_log_index].term != request.prev_log_term) {
            LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                      " rejecting AppendEntries: term mismatch at prevLogIndex " +
                      std::to_string(request.prev_log_index) +
                      " (ours=" + std::to_string(log_[request.prev_log_index].term) +
                      ", theirs=" + std::to_string(request.prev_log_term) + ")");
            return response;
        }
    }

    // Step 4 & 5: Append new entries.
    //
    // "If an existing entry conflicts with a new one (same index but
    //  different terms), delete the existing entry and all that follow it."
    // "Append any new entries not already in the log."
    //
    // IMPORTANT: We must not blindly truncate. If the follower already has
    // entries that match (same index and term), we skip them. We only truncate
    // when we find a conflict (same index, different term). This is important
    // because AppendEntries can be retried, and we don't want to delete
    // entries that are already correct.
    for (size_t i = 0; i < request.entries.size(); ++i) {
        uint64_t entry_index = request.prev_log_index + 1 + i;
        const auto& new_entry = request.entries[i];

        if (entry_index < log_.size()) {
            // We have an entry at this index. Check for conflict.
            if (log_[entry_index].term != new_entry.term) {
                // CONFLICT: delete this entry and everything after it.
                // This happens when a previous leader appended entries that
                // were never committed (e.g., the leader crashed before
                // replicating to a majority). The new leader's entries take
                // precedence.
                LOG_INFO("RaftNode " + std::to_string(node_id_) +
                         " truncating log from index " + std::to_string(entry_index) +
                         " (conflict: our term " +
                         std::to_string(log_[entry_index].term) +
                         " vs new term " + std::to_string(new_entry.term) + ")");
                log_.resize(entry_index);
            } else {
                // No conflict -- entry already matches. Skip it.
                continue;
            }
        }

        // Append the new entry.
        log_.push_back(new_entry);
    }

    // Step 6: Update commitIndex.
    //
    // "If leaderCommit > commitIndex, set commitIndex =
    //  min(leaderCommit, index of last new entry)"
    //
    // WHY min(): The leader might have committed entries beyond what this
    // follower has received. We can only commit up to the entries we actually
    // have in our log.
    if (request.leader_commit > commit_index_) {
        uint64_t last_new_index = log_.size() - 1;  // Index of last entry we have
        commit_index_ = std::min(request.leader_commit, last_new_index);

        LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                  " updated commitIndex to " + std::to_string(commit_index_));
    }

    response.success = true;

    LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
              " accepted AppendEntries from " + std::to_string(request.leader_id) +
              " (entries: " + std::to_string(request.entries.size()) +
              ", commitIndex: " + std::to_string(commit_index_) + ")");

    return response;
}

// ============================================================================
// PROPOSE (CLIENT INTERFACE)
// ============================================================================

/**
 * Propose a new command to the Raft log.
 *
 * Only the leader can accept new proposals. This is fundamental to Raft:
 * all state changes flow through the leader, which ensures a total ordering
 * of commands across all servers.
 *
 * IMPORTANT: propose() does NOT guarantee the command is committed. It only
 * appends it to the leader's local log. The command becomes committed once
 * the leader replicates it to a majority via AppendEntries RPCs. This
 * happens asynchronously in subsequent tick() calls.
 *
 * In a real system, you would use a future/promise or callback to notify
 * the client when the command is committed. For educational purposes,
 * the apply loop in LogReplicator handles this.
 */
bool RaftNode::propose(const std::vector<uint8_t>& command) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!running_ || state_ != RaftNodeState::LEADER) {
        return false;
    }

    // Create a new log entry with the current term and the next index.
    uint64_t new_index = log_.size();  // Next available index
    RaftLogEntry entry(current_term_, new_index, command);
    log_.push_back(entry);

    // Update our own matchIndex (leader always has its own entries).
    match_index_[node_id_] = new_index;

    LOG_INFO("RaftNode " + std::to_string(node_id_) +
             " (LEADER) proposed entry at index " + std::to_string(new_index) +
             " term " + std::to_string(current_term_));

    // Immediately try to send the new entry to all peers.
    // This reduces latency by not waiting for the next heartbeat tick.
    for (uint32_t peer : peer_ids_) {
        if (peer != node_id_) {
            sendAppendEntriesToPeer(peer);
        }
    }

    return true;
}

// ============================================================================
// STATE ACCESSORS
// ============================================================================

RaftNodeState RaftNode::getState() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

uint64_t RaftNode::getCurrentTerm() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_term_;
}

std::optional<uint32_t> RaftNode::getVotedFor() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return voted_for_;
}

uint64_t RaftNode::getCommitIndex() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return commit_index_;
}

uint64_t RaftNode::getLastApplied() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_applied_;
}

uint64_t RaftNode::getLastLogIndex() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // log_[0] is the sentinel, so last real entry is at log_.size() - 1.
    // For an empty log (only sentinel), this returns 0.
    return log_.size() - 1;
}

uint64_t RaftNode::getLastLogTerm() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return log_.back().term;
}

std::optional<uint32_t> RaftNode::getLeaderId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return leader_id_;
}

const std::vector<RaftLogEntry>& RaftNode::getLog() const {
    // NOTE: Not mutex-protected. Caller should use this only from tests
    // or when they know the node is not being driven concurrently.
    return log_;
}

bool RaftNode::isLeader() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_ == RaftNodeState::LEADER;
}

/**
 * Get entries that have been committed but not yet applied to the state machine.
 *
 * This is the bridge between Raft (consensus) and the application (WAL).
 * The Raft algorithm decides the ordering; the application applies the
 * operations. After this call, lastApplied is advanced to commitIndex.
 *
 * WHY THIS SEPARATION:
 *   The Raft paper (Section 5.3): "Once a leader has committed a log entry,
 *   it applies the entry to its state machine and returns the result to clients."
 *
 *   But the application needs to control WHEN and HOW entries are applied.
 *   This method lets the application pull committed entries at its own pace.
 */
std::vector<RaftLogEntry> RaftNode::getNewlyCommittedEntries() {
    std::lock_guard<std::mutex> lock(mutex_);

    std::vector<RaftLogEntry> entries;

    while (last_applied_ < commit_index_) {
        last_applied_++;
        if (last_applied_ < log_.size()) {
            entries.push_back(log_[last_applied_]);
        }
    }

    return entries;
}

// ============================================================================
// HANDLE RPC RESPONSES
// ============================================================================

/**
 * Handle the response to a RequestVote RPC we sent.
 *
 * Called when a peer responds to our vote request. If we collect a majority
 * of votes, we become the leader.
 *
 * SUBTLE POINT: We must check that we are still a CANDIDATE and still in
 * the same term. Between sending the RPC and receiving the response, we
 * might have already stepped down (discovered higher term) or won the
 * election (from another response). Ignoring stale responses is critical
 * for correctness.
 */
void RaftNode::handleRequestVoteResponse(uint32_t from_node,
                                          const RequestVoteResponse& response) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!running_) return;

    // If the response has a higher term, step down.
    // This handles the case where we started an election but another server
    // has already moved to a higher term.
    if (response.term > current_term_) {
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " stepping down (vote response from " +
                 std::to_string(from_node) + " with higher term " +
                 std::to_string(response.term) + ")");
        stepDownToFollower(response.term);
        return;
    }

    // If we are no longer a candidate, ignore the response.
    // This can happen if we already won the election or stepped down.
    if (state_ != RaftNodeState::CANDIDATE) {
        return;
    }

    // Record the vote.
    if (response.vote_granted) {
        votes_received_[from_node] = true;
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " received vote from " + std::to_string(from_node) +
                 " (total votes: " + std::to_string(votes_received_.size()) +
                 "/" + std::to_string(getMajority()) + " needed)");

        // Check if we have a majority.
        // getMajority() = floor(N/2) + 1 where N = cluster size.
        if (votes_received_.size() >= getMajority()) {
            LOG_INFO("RaftNode " + std::to_string(node_id_) +
                     " won election in term " + std::to_string(current_term_) +
                     " with " + std::to_string(votes_received_.size()) + " votes");
            becomeLeader();
        }
    }
}

/**
 * Handle the response to an AppendEntries RPC we sent.
 *
 * Called when a follower responds to our AppendEntries. On success, we
 * advance that follower's nextIndex and matchIndex. On failure, we
 * decrement nextIndex and will retry on the next heartbeat.
 *
 * ADVANCING commitIndex:
 *   After updating matchIndex, we try to advance commitIndex. An entry
 *   is committed when a majority of matchIndex values are >= its index.
 */
void RaftNode::handleAppendEntriesResponse(uint32_t from_node,
                                            const AppendEntriesResponse& response) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!running_) return;

    // Higher term -> step down.
    if (response.term > current_term_) {
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " stepping down (AppendEntries response from " +
                 std::to_string(from_node) + " with higher term " +
                 std::to_string(response.term) + ")");
        stepDownToFollower(response.term);
        return;
    }

    // If we are no longer the leader, ignore.
    if (state_ != RaftNodeState::LEADER) {
        return;
    }

    if (response.success) {
        // The follower has accepted our entries. Update tracking.
        //
        // nextIndex[from_node] was the index we sent starting from.
        // matchIndex[from_node] = nextIndex[from_node] - 1 + entries_sent.
        // Since we sent all entries from nextIndex to the end of our log:
        uint64_t new_match = log_.size() - 1;
        match_index_[from_node] = new_match;
        next_index_[from_node] = new_match + 1;

        LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                  " updated matchIndex[" + std::to_string(from_node) +
                  "] = " + std::to_string(new_match));

        // Try to advance commitIndex now that we have updated match info.
        advanceCommitIndex();
    } else {
        // The follower rejected our AppendEntries (log inconsistency).
        //
        // Section 5.3: "After a rejection, the leader decrements nextIndex
        // and retries the AppendEntries RPC."
        //
        // The follower's log at prev_log_index didn't match (different term
        // or missing entry). We decrement nextIndex to try an earlier point.
        // On the next heartbeat, we will send entries starting from the new
        // nextIndex, with a matching prev_log_index/term.
        //
        // OPTIMIZATION (not implemented): The follower could return the
        // conflicting term and the first index of that term, allowing the
        // leader to skip entire terms at once instead of decrementing by 1.
        if (next_index_[from_node] > 1) {
            next_index_[from_node]--;
            LOG_DEBUG("RaftNode " + std::to_string(node_id_) +
                      " decremented nextIndex[" + std::to_string(from_node) +
                      "] to " + std::to_string(next_index_[from_node]) +
                      " (will retry)");
        }
    }
}

// ============================================================================
// INTERNAL: ELECTION
// ============================================================================

/**
 * Start a new election.
 *
 * Section 5.2: "To begin an election, a follower increments its current
 * term and transitions to candidate state. It then votes for itself and
 * issues RequestVote RPCs in parallel to each of the other servers in
 * the cluster."
 *
 * NOTE: This is called with the mutex already held (from tick()).
 */
void RaftNode::startElection() {
    // Transition to CANDIDATE and increment term.
    state_ = RaftNodeState::CANDIDATE;
    current_term_++;
    voted_for_ = node_id_;  // Vote for ourselves
    leader_id_ = std::nullopt;  // No known leader during election

    // Clear and initialize vote tracking. We start with our own vote.
    votes_received_.clear();
    votes_received_[node_id_] = true;

    // Reset election timer with a new random timeout.
    // If we don't win this election (split vote), we will time out and
    // start another election. The random timeout makes it likely that
    // different candidates start at different times.
    resetElectionTimer();

    LOG_INFO("RaftNode " + std::to_string(node_id_) +
             " starting election for term " + std::to_string(current_term_));

    // Check if we already have a majority (single-node cluster).
    if (votes_received_.size() >= getMajority()) {
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " immediately wins election (single-node cluster)");
        becomeLeader();
        return;
    }

    // Send RequestVote RPCs to all peers.
    // We include our last log info so voters can apply the Election Restriction.
    if (send_request_vote_) {
        RequestVoteRequest request;
        request.term = current_term_;
        request.candidate_id = node_id_;
        request.last_log_index = log_.size() - 1;
        request.last_log_term = log_.back().term;

        for (uint32_t peer : peer_ids_) {
            if (peer != node_id_) {
                send_request_vote_(peer, request);
            }
        }
    }
}

/**
 * Become leader after winning an election.
 *
 * Section 5.2: "(upon election): send initial empty AppendEntries RPCs
 * (heartbeat) to each server; repeat during idle periods to prevent
 * election timeouts."
 *
 * Also from Figure 2: "nextIndex[] initialized to leader last log index + 1,
 * matchIndex[] initialized to 0."
 *
 * NOTE: This is called with the mutex already held.
 */
void RaftNode::becomeLeader() {
    state_ = RaftNodeState::LEADER;
    leader_id_ = node_id_;

    // Initialize nextIndex and matchIndex for all peers.
    //
    // nextIndex[i] = leader's last log index + 1
    //   This is optimistic: we assume followers are up-to-date and will
    //   only send new entries. If they're behind, the AppendEntries will
    //   fail and we'll decrement nextIndex until we find the match point.
    //
    // matchIndex[i] = 0
    //   We don't know what any follower has. This will be updated as
    //   AppendEntries responses arrive.
    uint64_t last_index = log_.size() - 1;
    for (uint32_t peer : peer_ids_) {
        next_index_[peer] = last_index + 1;
        match_index_[peer] = 0;
    }
    // Leader always has its own entries matched.
    match_index_[node_id_] = last_index;

    LOG_INFO("RaftNode " + std::to_string(node_id_) +
             " became LEADER for term " + std::to_string(current_term_));

    // Immediately send heartbeats to establish authority and prevent
    // other servers from starting elections.
    elapsed_ticks_ = 0;
    sendHeartbeats();
}

/**
 * Step down to follower state.
 *
 * Called whenever we discover a higher term (from any RPC or response).
 * This is a fundamental Raft rule: if you see a higher term, you are
 * out of date. Step down and update.
 *
 * NOTE: This is called with the mutex already held.
 */
void RaftNode::stepDownToFollower(uint64_t new_term) {
    RaftNodeState old_state = state_;
    state_ = RaftNodeState::FOLLOWER;
    current_term_ = new_term;
    voted_for_ = std::nullopt;  // Can vote in the new term
    leader_id_ = std::nullopt;  // Don't know who the leader is yet

    resetElectionTimer();

    if (old_state != RaftNodeState::FOLLOWER) {
        LOG_INFO("RaftNode " + std::to_string(node_id_) +
                 " stepped down from " + raftStateToString(old_state) +
                 " to FOLLOWER (term " + std::to_string(new_term) + ")");
    }
}

// ============================================================================
// INTERNAL: HEARTBEATS AND REPLICATION
// ============================================================================

/**
 * Send heartbeats (and pending entries) to all peers.
 *
 * Called periodically by tick() when we are the LEADER, and also
 * immediately upon becoming leader.
 *
 * Each peer gets a customized AppendEntries RPC based on its nextIndex:
 * - If nextIndex == leader's last log index + 1: empty heartbeat
 * - If nextIndex < leader's last log index + 1: includes missing entries
 *
 * NOTE: Called with mutex held.
 */
void RaftNode::sendHeartbeats() {
    if (state_ != RaftNodeState::LEADER) return;

    for (uint32_t peer : peer_ids_) {
        if (peer != node_id_) {
            sendAppendEntriesToPeer(peer);
        }
    }
}

/**
 * Send AppendEntries to a specific peer.
 *
 * Constructs the RPC with the correct prev_log_index/term and the entries
 * that this specific peer needs (based on nextIndex).
 *
 * NOTE: Called with mutex held.
 */
void RaftNode::sendAppendEntriesToPeer(uint32_t peer_id) {
    if (!send_append_entries_) return;

    AppendEntriesRequest request;
    request.term = current_term_;
    request.leader_id = node_id_;
    request.leader_commit = commit_index_;

    // Determine which entries this peer needs.
    uint64_t next = next_index_.count(peer_id) ? next_index_[peer_id] : log_.size();

    // prev_log_index is the entry just before the ones we are sending.
    // prev_log_term is the term of that entry.
    if (next > 0 && next <= log_.size()) {
        request.prev_log_index = next - 1;
        request.prev_log_term = log_[request.prev_log_index].term;
    } else {
        request.prev_log_index = 0;
        request.prev_log_term = 0;
    }

    // Include entries from nextIndex to end of log.
    for (uint64_t i = next; i < log_.size(); ++i) {
        request.entries.push_back(log_[i]);
    }

    send_append_entries_(peer_id, request);
}

/**
 * Attempt to advance commitIndex based on matchIndex values.
 *
 * Section 5.3 and 5.4.2: "If there exists an N such that N > commitIndex,
 * a majority of matchIndex[i] >= N, and log[N].term == currentTerm:
 * set commitIndex = N."
 *
 * WHY THE TERM CHECK (log[N].term == currentTerm):
 *   Figure 8 in the Raft paper shows a subtle scenario where committing
 *   entries from a PREVIOUS term can lead to those entries being overwritten
 *   by a future leader. To prevent this, a leader only commits entries from
 *   its own term. Entries from previous terms are committed indirectly when
 *   a current-term entry following them is committed.
 *
 * ALGORITHM:
 *   For each N from the end of the log down to commitIndex + 1:
 *     Count how many servers have matchIndex >= N
 *     If count >= majority AND log[N].term == currentTerm:
 *       Set commitIndex = N
 *       Break (we found the highest such N)
 *
 * NOTE: Called with mutex held.
 */
void RaftNode::advanceCommitIndex() {
    if (state_ != RaftNodeState::LEADER) return;

    // Try each possible commit point from highest to lowest.
    for (uint64_t n = log_.size() - 1; n > commit_index_; --n) {
        // Only commit entries from the current term.
        if (log_[n].term != current_term_) continue;

        // Count how many servers have this entry.
        size_t count = 0;
        for (uint32_t peer : peer_ids_) {
            if (match_index_.count(peer) && match_index_[peer] >= n) {
                count++;
            }
        }

        // If a majority has this entry, commit it.
        if (count >= getMajority()) {
            uint64_t old_commit = commit_index_;
            commit_index_ = n;
            LOG_INFO("RaftNode " + std::to_string(node_id_) +
                     " (LEADER) advanced commitIndex from " +
                     std::to_string(old_commit) + " to " +
                     std::to_string(commit_index_));
            break;
        }
    }
}

// ============================================================================
// INTERNAL: HELPERS
// ============================================================================

/**
 * Reset the election timer with a new randomized timeout.
 *
 * Section 5.2: "Raft uses randomized election timeouts to ensure that
 * split votes are rare and that they are resolved quickly."
 *
 * The paper recommends 150-300ms. Our tick-based system uses 15-30 ticks
 * (each tick ~10ms). Randomization is done uniformly in [MIN, MAX].
 *
 * WHY UNIFORM RANDOM:
 *   Simple and effective. The probability that two servers choose the same
 *   timeout is approximately 1/(MAX-MIN), which is small enough that
 *   split votes resolve within one or two retries in practice.
 *
 * NOTE: Called with mutex held.
 */
void RaftNode::resetElectionTimer() {
    std::uniform_int_distribution<uint64_t> dist(MIN_ELECTION_TIMEOUT,
                                                   MAX_ELECTION_TIMEOUT);
    election_timeout_ticks_ = dist(rng_);
    elapsed_ticks_ = 0;
}

/**
 * Check if a candidate's log is at least as up-to-date as ours.
 *
 * Section 5.4.1: "Raft determines which of two logs is more up-to-date by
 * comparing the index and term of the last entries in the logs."
 *
 * COMPARISON RULES:
 *   1. The log with the later last term is more up-to-date.
 *   2. If terms are equal, the longer log is more up-to-date.
 *
 * EXAMPLE:
 *   Our log:       [1, 1, 2]       last_term=2, last_index=3
 *   Candidate A:   [1, 1, 2, 3]    last_term=3, last_index=4  -> MORE up-to-date (higher term)
 *   Candidate B:   [1, 1]          last_term=1, last_index=2  -> LESS up-to-date (lower term)
 *   Candidate C:   [1, 1, 2, 2]    last_term=2, last_index=4  -> MORE up-to-date (longer, same term)
 *
 * NOTE: Called with mutex held.
 */
bool RaftNode::isLogUpToDate(uint64_t candidate_last_log_term,
                              uint64_t candidate_last_log_index) const {
    uint64_t our_last_term = log_.back().term;
    uint64_t our_last_index = log_.size() - 1;

    // Compare terms first (terms are more significant than length).
    if (candidate_last_log_term != our_last_term) {
        return candidate_last_log_term > our_last_term;
    }

    // Terms equal: compare lengths (longer = more up-to-date).
    return candidate_last_log_index >= our_last_index;
}

/**
 * Get the majority count needed for this cluster.
 *
 * FORMULA: floor(N/2) + 1
 *
 * EXAMPLES:
 *   1 node  -> majority = 1 (trivial)
 *   3 nodes -> majority = 2 (can tolerate 1 failure)
 *   5 nodes -> majority = 3 (can tolerate 2 failures)
 *   7 nodes -> majority = 4 (can tolerate 3 failures)
 *
 * WHY ODD CLUSTER SIZES:
 *   Clusters of 2k and 2k+1 nodes tolerate the same number of failures (k),
 *   but the odd-sized cluster uses one fewer server. So odd sizes are strictly
 *   more efficient. That is why real Raft deployments use 3, 5, or 7 nodes.
 */
size_t RaftNode::getMajority() const {
    return (peer_ids_.size() / 2) + 1;
}

} // namespace minidb
// raft: randomized election timeout between 150-300ms
// raft: log consistency check on AppendEntries
