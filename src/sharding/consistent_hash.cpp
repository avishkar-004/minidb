#include "sharding/consistent_hash.h"
#include "common/logger.h"
#include <functional>

namespace minidb {

ConsistentHash::ConsistentHash(uint32_t num_virtual_nodes)
    : num_virtual_nodes_(num_virtual_nodes) {

    LOG_INFO("ConsistentHash created with " +
             std::to_string(num_virtual_nodes_) + " virtual nodes per physical node");
}

void ConsistentHash::addNode(const std::string& node_id) {
    nodes_.push_back(node_id);

    // Add virtual nodes to the ring
    for (uint32_t i = 0; i < num_virtual_nodes_; i++) {
        std::string virtual_node = node_id + "#" + std::to_string(i);
        uint64_t hash_value = hash(virtual_node);
        ring_[hash_value] = node_id;
    }

    LOG_INFO("Added node " + node_id + " to consistent hash ring");
}

void ConsistentHash::removeNode(const std::string& node_id) {
    // Remove from nodes list
    nodes_.erase(std::remove(nodes_.begin(), nodes_.end(), node_id),
                nodes_.end());

    // Remove virtual nodes from ring
    for (auto it = ring_.begin(); it != ring_.end(); ) {
        if (it->second == node_id) {
            it = ring_.erase(it);
        } else {
            ++it;
        }
    }

    LOG_INFO("Removed node " + node_id + " from consistent hash ring");
}

std::string ConsistentHash::getNode(int64_t key) const {
    if (ring_.empty()) {
        return "";
    }

    // Hash the key
    uint64_t hash_value = std::hash<int64_t>{}(key);

    // Find the first node clockwise from the hash
    auto it = ring_.lower_bound(hash_value);

    if (it == ring_.end()) {
        // Wrap around to the beginning
        it = ring_.begin();
    }

    return it->second;
}

std::vector<std::string> ConsistentHash::getAllNodes() const {
    return nodes_;
}

uint64_t ConsistentHash::hash(const std::string& str) const {
    return std::hash<std::string>{}(str);
}

} // namespace minidb
