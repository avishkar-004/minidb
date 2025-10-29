#pragma once

#include <string>
#include <optional>
#include <vector>

namespace minidb {

/**
 * MiniDB Client Library
 * Provides a simple C++ interface to connect to MiniDB server
 * TODO: Implement network communication
 */
class MiniDBClient {
public:
    MiniDBClient(const std::string& host, uint16_t port);
    ~MiniDBClient();

    // Connect to server
    bool connect();

    // Disconnect from server
    void disconnect();

    // Insert key-value pair
    bool insert(int64_t key, const std::string& value);

    // Get value by key
    std::optional<std::string> get(int64_t key);

    // Range scan
    std::vector<std::pair<int64_t, std::string>> scan(int64_t start_key, int64_t end_key);

    // Delete key
    bool remove(int64_t key);

    // Check if connected
    bool isConnected() const { return connected_; }

private:
    std::string host_;
    uint16_t port_;
    bool connected_;

    // TODO: Add socket/connection members
};

} // namespace minidb
