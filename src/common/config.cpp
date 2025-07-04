#include "common/config.h"
#include <fstream>
#include <sstream>

namespace minidb {

bool Config::loadFromFile(const std::string& config_file) {
    std::ifstream file(config_file);
    if (!file.is_open()) {
        return false;
    }

    // Simple key-value parser (in production, use JSON or YAML)
    std::string line;
    while (std::getline(file, line)) {
        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') {
            continue;
        }

        std::istringstream iss(line);
        std::string key, value;
        if (std::getline(iss, key, '=') && std::getline(iss, value)) {
            // Trim whitespace
            key.erase(0, key.find_first_not_of(" \t"));
            key.erase(key.find_last_not_of(" \t") + 1);
            value.erase(0, value.find_first_not_of(" \t"));
            value.erase(value.find_last_not_of(" \t") + 1);

            // Parse key-value pairs
            if (key == "port") {
                port = static_cast<uint16_t>(std::stoi(value));
            } else if (key == "data_dir") {
                data_dir = value;
            } else if (key == "log_dir") {
                log_dir = value;
            } else if (key == "buffer_pool_size") {
                buffer_pool_size = std::stoull(value);
            } else if (key == "log_level") {
                log_level = value;
            }
            // Add more configuration options as needed
        }
    }

    file.close();
    return true;
}

bool Config::saveToFile(const std::string& config_file) {
    std::ofstream file(config_file);
    if (!file.is_open()) {
        return false;
    }

    file << "# MiniDB Configuration File\n";
    file << "port=" << port << "\n";
    file << "data_dir=" << data_dir << "\n";
    file << "log_dir=" << log_dir << "\n";
    file << "buffer_pool_size=" << buffer_pool_size << "\n";
    file << "log_level=" << log_level << "\n";

    file.close();
    return true;
}

} // namespace minidb
