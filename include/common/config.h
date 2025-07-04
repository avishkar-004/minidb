#pragma once

#include <string>
#include <cstdint>

namespace minidb {

class Config {
public:
    // Server configuration
    uint16_t port = 5432;
    std::string data_dir = "./data";
    std::string log_dir = "./logs";

    // Storage configuration
    size_t buffer_pool_size = 1000;  // Number of pages
    size_t page_size = 4096;          // 4KB pages

    // Transaction configuration
    bool enable_wal = true;
    size_t wal_buffer_size = 1024 * 1024;  // 1MB
    uint32_t checkpoint_interval_ms = 60000;  // 1 minute

    // Concurrency configuration
    uint32_t num_worker_threads = 4;
    uint32_t max_connections = 100;

    // Replication configuration
    bool enable_replication = false;
    std::string master_host;
    uint16_t master_port = 5432;
    bool is_master = true;

    // Sharding configuration
    bool enable_sharding = false;
    uint32_t num_shards = 1;
    uint32_t virtual_nodes_per_shard = 150;

    // Logging
    std::string log_level = "INFO";  // DEBUG, INFO, WARN, ERROR
    bool log_to_file = true;
    bool log_to_console = true;

    // Performance
    bool use_mmap = true;  // Use memory-mapped files
    size_t max_file_size = 1024 * 1024 * 1024;  // 1GB

    static Config& getInstance() {
        static Config instance;
        return instance;
    }

    // Load configuration from file
    bool loadFromFile(const std::string& config_file);

    // Save configuration to file
    bool saveToFile(const std::string& config_file);

private:
    Config() = default;
};

} // namespace minidb
