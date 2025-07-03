cmake_minimum_required(VERSION 3.15)
project(MiniDB VERSION 1.0.0 LANGUAGES CXX)

# Set C++ standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Compiler flags
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Werror -pedantic")
set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} -g -O0 -fsanitize=address -fsanitize=undefined")
set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -O3 -DNDEBUG")

# Include directories
include_directories(${PROJECT_SOURCE_DIR}/include)

# Find packages
find_package(Threads REQUIRED)

# Option to build tests
option(BUILD_TESTS "Build unit tests" ON)
option(BUILD_BENCHMARKS "Build benchmarks" OFF)

# Source files
set(COMMON_SOURCES
    src/common/config.cpp
    src/common/logger.cpp
)

set(STORAGE_SOURCES
    src/storage/page.cpp
    src/storage/disk_manager.cpp
    src/storage/buffer_pool.cpp
    src/storage/bplustree.cpp
    src/storage/table.cpp
    src/storage/record.cpp
)

set(TRANSACTION_SOURCES
    src/transaction/transaction_manager.cpp
    src/transaction/lock_manager.cpp
    src/transaction/mvcc.cpp
    src/transaction/wal.cpp
)

set(QUERY_SOURCES
    src/query/parser.cpp
    src/query/optimizer.cpp
    src/query/executor.cpp
    src/query/plan.cpp
)

set(REPLICATION_SOURCES
    src/replication/replication_manager.cpp
    src/replication/log_shipper.cpp
    src/replication/raft.cpp
    src/replication/leader_election.cpp
    src/replication/log_replicator.cpp
)

set(SHARDING_SOURCES
    src/sharding/consistent_hash.cpp
    src/sharding/shard_manager.cpp
    src/sharding/query_router.cpp
    src/sharding/rebalancer.cpp
)

set(MONITORING_SOURCES
    src/monitoring/metrics.cpp
    src/monitoring/health.cpp
    src/monitoring/http_server.cpp
)

set(NETWORK_SOURCES
    src/network/server.cpp
    src/network/connection.cpp
    src/network/protocol.cpp
)

# MiniDB library
add_library(minidb_lib STATIC
    ${COMMON_SOURCES}
    ${STORAGE_SOURCES}
    ${TRANSACTION_SOURCES}
    ${QUERY_SOURCES}
    ${REPLICATION_SOURCES}
    ${SHARDING_SOURCES}
    ${MONITORING_SOURCES}
    ${NETWORK_SOURCES}
)

target_link_libraries(minidb_lib PUBLIC Threads::Threads)

# MiniDB server executable
add_executable(minidb src/main.cpp)
target_link_libraries(minidb minidb_lib)

# Client library
add_library(minidb_client STATIC
    client/minidb_client.cpp
)

# Tests
if(BUILD_TESTS)
    enable_testing()

    # Download and configure GoogleTest
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG release-1.12.1
    )
    FetchContent_MakeAvailable(googletest)

    # Unit tests
    add_executable(run_tests
        tests/unit/page_test.cpp
        tests/unit/bplustree_test.cpp
        tests/unit/buffer_pool_test.cpp
        tests/unit/transaction_test.cpp
        tests/unit/raft_test.cpp
        tests/unit/shard_test.cpp
        tests/unit/metrics_test.cpp
        tests/unit/query_test.cpp
    )

    target_link_libraries(run_tests
        minidb_lib
        gtest
        gtest_main
    )

    add_test(NAME UnitTests COMMAND run_tests)
endif()

# Benchmarks
if(BUILD_BENCHMARKS)
    FetchContent_Declare(
        benchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG v1.8.0
    )
    FetchContent_MakeAvailable(benchmark)

    add_executable(run_benchmarks
        tests/benchmark/insert_bench.cpp
        tests/benchmark/query_bench.cpp
    )

    target_link_libraries(run_benchmarks
        minidb_lib
        benchmark::benchmark
    )
endif()

# Installation
install(TARGETS minidb minidb_lib minidb_client
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

install(DIRECTORY include/ DESTINATION include)
