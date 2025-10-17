#pragma once

#include "common/types.h"
#include <map>
#include <vector>
#include <string>

namespace minidb {

/**
 * Consistent Hashing for data distribution across shards.
 *
 * Benefits:
 * - Minimal data movement when nodes added/removed
 * - Load balancing with virtual nodes
 *
 * Implementation:
 * - Hash ring (sorted map)
 * - Virtual nodes (150-200 per physical node)
 */

class ConsistentHash {
public:
    /**
     * Constructor.
     * @param num_virtual_nodes Number of virtual nodes per physical node
     */
    explicit ConsistentHash(uint32_t num_virtual_nodes = 150);

    /**
     * Add a node to the hash ring.
     * @param node_id Identifier for the node
     */
    void addNode(const std::string& node_id);

    /**
     * Remove a node from the hash ring.
     * @param node_id Identifier for the node
     */
    void removeNode(const std::string& node_id);

    /**
     * Get the node responsible for a key.
     * @param key The key to hash
     * @return Node ID
     */
    std::string getNode(int64_t key) const;

    /**
     * Get all nodes in the ring.
     */
    std::vector<std::string> getAllNodes() const;

private:
    uint64_t hash(const std::string& str) const;

    uint32_t num_virtual_nodes_;
    std::map<uint64_t, std::string> ring_;  // Hash -> node ID
    std::vector<std::string> nodes_;         // All physical nodes
};

} // namespace minidb
