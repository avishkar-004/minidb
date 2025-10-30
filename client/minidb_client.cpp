#include "minidb_client.h"

namespace minidb {

MiniDBClient::MiniDBClient(const std::string& host, uint16_t port)
    : host_(host), port_(port), connected_(false) {
}

MiniDBClient::~MiniDBClient() {
    disconnect();
}

bool MiniDBClient::connect() {
    // TODO: Implement TCP connection
    connected_ = false;
    return connected_;
}

void MiniDBClient::disconnect() {
    // TODO: Implement disconnect
    connected_ = false;
}

bool MiniDBClient::insert(int64_t key, const std::string& value) {
    // TODO: Send INSERT command to server
    (void)key;
    (void)value;
    return false;
}

std::optional<std::string> MiniDBClient::get(int64_t key) {
    // TODO: Send GET command to server
    (void)key;
    return std::nullopt;
}

std::vector<std::pair<int64_t, std::string>> MiniDBClient::scan(int64_t start_key, int64_t end_key) {
    // TODO: Send SCAN command to server
    (void)start_key;
    (void)end_key;
    return {};
}

bool MiniDBClient::remove(int64_t key) {
    // TODO: Send DELETE command to server
    (void)key;
    return false;
}

} // namespace minidb
