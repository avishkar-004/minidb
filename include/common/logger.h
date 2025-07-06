#pragma once

#include <string>
#include <iostream>
#include <fstream>
#include <mutex>
#include <memory>
#include <sstream>
#include <ctime>
#include <iomanip>

namespace minidb {

enum class LogLevel {
    DEBUG,
    INFO,
    WARN,
    ERROR,
    FATAL
};

class Logger {
public:
    static Logger& getInstance() {
        static Logger instance;
        return instance;
    }

    void setLevel(LogLevel level) {
        level_ = level;
    }

    void setLogFile(const std::string& filename) {
        std::lock_guard<std::mutex> lock(mutex_);
        log_file_.open(filename, std::ios::app);
        log_to_file_ = log_file_.is_open();
    }

    void setLogToConsole(bool enable) {
        log_to_console_ = enable;
    }

    void log(LogLevel level, const std::string& message,
             const char* file = nullptr, int line = 0) {
        if (level < level_) return;

        std::lock_guard<std::mutex> lock(mutex_);

        std::ostringstream oss;
        oss << getCurrentTime() << " "
            << levelToString(level) << " ";

        if (file && line > 0) {
            oss << "[" << file << ":" << line << "] ";
        }

        oss << message;

        std::string log_line = oss.str();

        if (log_to_console_) {
            std::cout << log_line << std::endl;
        }

        if (log_to_file_ && log_file_.is_open()) {
            log_file_ << log_line << std::endl;
            log_file_.flush();
        }
    }

    ~Logger() {
        if (log_file_.is_open()) {
            log_file_.close();
        }
    }

private:
    Logger() : level_(LogLevel::INFO), log_to_console_(true), log_to_file_(false) {}

    std::string levelToString(LogLevel level) {
        switch (level) {
            case LogLevel::DEBUG: return "[DEBUG]";
            case LogLevel::INFO:  return "[INFO ]";
            case LogLevel::WARN:  return "[WARN ]";
            case LogLevel::ERROR: return "[ERROR]";
            case LogLevel::FATAL: return "[FATAL]";
            default: return "[UNKNOWN]";
        }
    }

    std::string getCurrentTime() {
        auto now = std::time(nullptr);
        auto tm = *std::localtime(&now);
        std::ostringstream oss;
        oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S");
        return oss.str();
    }

    LogLevel level_;
    bool log_to_console_;
    bool log_to_file_;
    std::ofstream log_file_;
    std::mutex mutex_;
};

// Convenience macros
#define LOG_DEBUG(msg) Logger::getInstance().log(LogLevel::DEBUG, msg, __FILE__, __LINE__)
#define LOG_INFO(msg) Logger::getInstance().log(LogLevel::INFO, msg, __FILE__, __LINE__)
#define LOG_WARN(msg) Logger::getInstance().log(LogLevel::WARN, msg, __FILE__, __LINE__)
#define LOG_ERROR(msg) Logger::getInstance().log(LogLevel::ERROR, msg, __FILE__, __LINE__)
#define LOG_FATAL(msg) Logger::getInstance().log(LogLevel::FATAL, msg, __FILE__, __LINE__)

} // namespace minidb
