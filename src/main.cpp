#include "common/logger.h"
#include "common/config.h"
#include "storage/disk_manager.h"
#include "storage/buffer_pool.h"
#include "storage/table.h"
#include <iostream>
#include <string>
#include <memory>

using namespace minidb;

void printBanner() {
    std::cout << R"(
╔═══════════════════════════════════════════════════════╗
║                     MiniDB v1.0                       ║
║        Distributed Key-Value Database System          ║
╚═══════════════════════════════════════════════════════╝
)" << std::endl;
}

void printHelp() {
    std::cout << "\nAvailable commands:" << std::endl;
    std::cout << "  INSERT <key> <value>  - Insert a key-value pair" << std::endl;
    std::cout << "  GET <key>             - Get value for a key" << std::endl;
    std::cout << "  SCAN <start> <end>    - Range scan from start to end" << std::endl;
    std::cout << "  HELP                  - Show this help" << std::endl;
    std::cout << "  EXIT                  - Exit the database" << std::endl;
    std::cout << std::endl;
}

int main(int argc, char* argv[]) {
    printBanner();

    // Initialize logger
    Logger& logger = Logger::getInstance();
    logger.setLevel(LogLevel::INFO);
    logger.setLogToConsole(true);
    logger.setLogFile("./logs/minidb.log");

    LOG_INFO("Starting MiniDB server...");

    try {
        // Initialize storage engine
        auto& config = Config::getInstance();

        std::string db_file = config.data_dir + "/minidb.db";
        auto disk_manager = std::make_unique<DiskManager>(db_file);
        auto buffer_pool = std::make_unique<BufferPoolManager>(
            config.buffer_pool_size, disk_manager.get());

        // Create default table
        auto table = std::make_unique<Table>("default", buffer_pool.get());

        LOG_INFO("MiniDB server started successfully");
        std::cout << "MiniDB ready. Type HELP for commands.\n" << std::endl;

        // Simple command loop
        std::string line;
        while (true) {
            std::cout << "minidb> ";
            std::getline(std::cin, line);

            if (line.empty()) continue;

            // Parse command
            std::istringstream iss(line);
            std::string command;
            iss >> command;

            // Convert to uppercase
            std::transform(command.begin(), command.end(), command.begin(), ::toupper);

            if (command == "EXIT" || command == "QUIT") {
                std::cout << "Shutting down MiniDB..." << std::endl;
                break;
            }
            else if (command == "HELP") {
                printHelp();
            }
            else if (command == "INSERT") {
                int64_t key;
                std::string value;
                if (iss >> key >> value) {
                    Status status = table->insert(key, value);
                    if (status == Status::OK) {
                        std::cout << "OK" << std::endl;
                    } else {
                        std::cout << "ERROR: " << statusToString(status) << std::endl;
                    }
                } else {
                    std::cout << "ERROR: Invalid syntax. Usage: INSERT <key> <value>" << std::endl;
                }
            }
            else if (command == "GET") {
                int64_t key;
                if (iss >> key) {
                    auto result = table->get(key);
                    if (result.has_value()) {
                        std::cout << result.value() << std::endl;
                    } else {
                        std::cout << "(null)" << std::endl;
                    }
                } else {
                    std::cout << "ERROR: Invalid syntax. Usage: GET <key>" << std::endl;
                }
            }
            else if (command == "SCAN") {
                int64_t start, end;
                if (iss >> start >> end) {
                    auto results = table->scan(start, end);
                    std::cout << "Found " << results.size() << " results:" << std::endl;
                    for (const auto& pair : results) {
                        std::cout << "  " << pair.key << " -> " << pair.value << std::endl;
                    }
                } else {
                    std::cout << "ERROR: Invalid syntax. Usage: SCAN <start> <end>" << std::endl;
                }
            }
            else {
                std::cout << "ERROR: Unknown command. Type HELP for available commands." << std::endl;
            }
        }

        // Cleanup
        LOG_INFO("MiniDB server stopped");

    } catch (const std::exception& e) {
        LOG_ERROR(std::string("Fatal error: ") + e.what());
        std::cerr << "Fatal error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
