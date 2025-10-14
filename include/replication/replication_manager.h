/**
 * ============================================================================
 * FILE: replication_manager.h
 * ============================================================================
 * Replication Manager - Master-slave replication for high availability
 *
 * WHAT YOU'LL LEARN:
 *   - Database replication architectures
 *   - WAL-based replication (log shipping)
 *   - Synchronous vs asynchronous replication
 *   - Replication lag and consistency trade-offs
 *
 * KEY CONCEPTS:
 *
 * 1. MASTER-SLAVE ARCHITECTURE:
 *    Master: Accepts all writes → generates WAL → sends to slaves
 *    Slaves: Receive WAL → replay changes → serve reads
 *
 *    EXAMPLE:
 *      Client → Master: INSERT key=10
 *      Master: Writes to WAL, sends WAL entry to Slave1, Slave2
 *      Slaves: Apply WAL entry, now have key=10
 *      Read clients can query any slave for key=10
 *
 * 2. WAL-BASED REPLICATION:
 *    - Master sends WAL records (not raw data)
 *    - Slaves replay WAL to reconstruct state
 *    - Same WAL used for crash recovery
 *    - Used by PostgreSQL, MySQL
 *
 * 3. REPLICATION MODES:
 *    Synchronous:
 *      - Master waits for slave ACK before commit
 *      - Slower writes, zero data loss
 *      - Example: Financial transactions
 *
 *    Asynchronous:
 *      - Master doesn't wait for slave ACK
 *      - Faster writes, may lose recent commits
 *      - Example: Social media feeds
 *
 * 4. REPLICATION LAG:
 *    - Time delay between master and slave
 *    - Async: Can have seconds/minutes of lag
 *    - Sync: Near-zero lag (ACK required)
 * ============================================================================
 */

#pragma once

#include "common/types.h"
#include "transaction/wal.h"
#include <string>
#include <vector>

namespace minidb {

/**
 * Replication role for this database instance
 */
enum class ReplicationRole {
    MASTER,  // Accepts writes, sends WAL to slaves
    SLAVE    // Receives WAL, replays changes, serves reads
};

/**
 * Replication configuration
 *
 * EXAMPLE CONFIG:
 *   Master:
 *     role = MASTER
 *     slave_hosts = ["slave1:5432", "slave2:5432"]
 *     synchronous_replication = true
 *
 *   Slave:
 *     role = SLAVE
 *     master_host = "master:5432"
 */
struct ReplicationConfig {
    ReplicationRole role;             // Am I master or slave?
    std::string master_host;          // Master address (for slaves)
    uint16_t master_port;             // Master port
    bool synchronous_replication;     // Wait for slave ACK?
    std::vector<std::string> slave_hosts;  // Slave addresses (for master)

    ReplicationConfig()
        : role(ReplicationRole::MASTER),
          master_port(5432),
          synchronous_replication(false) {}
};

/**
 * Replication Manager - coordinates master-slave replication
 */
class ReplicationManager {
public:
    /**
     * Constructor
     *
     * PARAMETERS:
     *   config: Replication settings (role, hosts, mode)
     *   wal: Write-ahead log (source of replication data)
     */
    explicit ReplicationManager(const ReplicationConfig& config,
                               WriteAheadLog* wal);

    /**
     * Start replication
     *
     * MASTER MODE:
     *   - Listen for slave connections
     *   - Prepare to send WAL records
     *
     * SLAVE MODE:
     *   - Connect to master
     *   - Start receiving WAL stream
     */
    void start();

    /**
     * Stop replication
     *
     * CLEANUP:
     *   - Close network connections
     *   - Flush pending WAL
     *   - Mark as unhealthy
     */
    void stop();

    /**
     * Send WAL record to slaves (master only)
     *
     * ALGORITHM:
     *   1. Serialize WAL record
     *   2. Send to all connected slaves
     *   3. If synchronous: Wait for ACKs
     *   4. Return success/failure
     *
     * SYNCHRONOUS MODE:
     *   Blocks until slaves confirm receipt
     *   Ensures durability on multiple nodes
     *
     * ASYNCHRONOUS MODE:
     *   Fire-and-forget, returns immediately
     *   Faster but slaves may lag
     */
    void replicateLog(const LogRecord& record);

    /**
     * Check if replication is healthy
     *
     * HEALTHY means:
     *   - Master: All slaves connected
     *   - Slave: Connected to master
     *   - Network errors: false
     */
    bool isHealthy() const { return is_healthy_; }

    /**
     * Get replication lag (slave only)
     *
     * RETURNS:
     *   LSN difference between master and slave
     *
     * EXAMPLE:
     *   Master LSN: 1000
     *   Slave LSN: 950
     *   Lag: 50 log records behind
     *
     * ZERO LAG = fully caught up
     */
    lsn_t getReplicationLag() const;

private:
    ReplicationConfig config_;  // Replication settings
    WriteAheadLog* wal_;       // Source of replication data
    bool is_healthy_;          // Connection status

    // TODO: Add network connections to slaves/master
    // std::vector<TcpConnection*> slave_connections_;
    // TcpConnection* master_connection_;
};

} // namespace minidb
