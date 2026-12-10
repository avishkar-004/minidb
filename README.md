# MiniDB — A Database Engine Built from Scratch

**MiniDB** is a C++17 database project focused on understanding how database systems work internally. It explores storage management, indexing, transaction processing, and the foundations of distributed databases.

The project is being developed incrementally, with an emphasis on implementing core database components and understanding the design decisions behind them.

## Overview

Traditional database systems hide many complex operations behind simple queries. MiniDB explores some of these internal mechanisms by implementing database components directly.

The current implementation focuses on:

- Page-based storage and disk management.
- B+ Tree indexing for efficient key lookups.
- Buffer pool management with LRU page eviction.
- Transaction processing using MVCC and locking.
- Write-Ahead Logging (WAL) for recovery support.
- Early-stage query processing and distributed database components.

## Features

### 1. Storage Engine

- Fixed-size 4 KB pages with page metadata.
- Disk manager for reading and writing pages.
- Buffer pool manager with LRU eviction.
- Page pinning, unpinning, and dirty-page tracking.
- B+ Tree index supporting insertion, point searches, and range scans.
- Table abstraction for key-value operations.

### 2. Transaction Management

- Transaction lifecycle management.
- Write-Ahead Logging (WAL).
- Multi-Version Concurrency Control (MVCC).
- Shared and exclusive locking.
- Two-Phase Locking (2PL).
- Deadlock detection using a wait-for graph.
- Transaction recovery support through log replay.

### 3. Query Processing

The query-processing layer is under development.

Current work includes:

- Basic SQL tokenization and statement identification.
- Query plan structures.
- Initial index scan and insert execution.
- Basic selection between index and sequential scan approaches.

Full SQL grammar, joins, aggregation, and advanced query optimization are planned improvements.

### 4. Distributed Database Foundations

The project also explores concepts required for distributed databases:

- Consistent hashing for key distribution.
- Initial replication and shard-management interfaces.
- Raft consensus as a planned component.

Replication, automatic failover, and multi-node query routing are not yet implemented.

## Architecture

The intended processing flow is:

```text
              Client / CLI
                   |
                   v
          Query Processing Layer
                   |
                   v
          Transaction Manager
             /         \
            v           v
       Lock Manager    MVCC
            \           /
             v         v
             Storage Engine
             /    |     \
            v     v      v
          B+ Tree Buffer  Disk
                  Pool  Manager
                    |
                    v
                 WAL
```

The storage and transaction components form the primary implemented part of the project. Query processing and distributed components are being developed incrementally.

## Technology Stack

| Component | Technology |
|---|---|
| Programming Language | C++17 |
| Build System | CMake |
| Testing | GoogleTest |
| Indexing | B+ Tree |
| Transaction Processing | MVCC, 2PL |
| Recovery | Write-Ahead Logging |
| Storage | Page-based disk storage |

## Project Structure

```text
minidb/
├── include/
│   ├── common/
│   ├── storage/
│   ├── transaction/
│   ├── query/
│   ├── replication/
│   └── sharding/
│
├── src/
│   ├── common/
│   ├── storage/
│   ├── transaction/
│   ├── query/
│   ├── replication/
│   ├── sharding/
│   └── main.cpp
│
├── client/
├── tests/
│   └── unit/
│
├── docs/
├── CMakeLists.txt
├── BUILD.md
├── PROJECT_SUMMARY.md
└── README.md
```

## Getting Started

### Prerequisites

- C++17 compatible compiler
- CMake
- Make or another supported build tool
- Git

For Ubuntu/Debian:

```bash
sudo apt-get update
sudo apt-get install cmake build-essential git
```

### Clone the Repository

```bash
git clone https://github.com/avishkar-004/minidb.git
cd minidb
```

### Build

```bash
mkdir build
cd build

cmake ..
make -j4
```

The build generates the available project executables and libraries.

### Run

Start the database executable:

```bash
./minidb
```

### Run Tests

```bash
./run_tests
```

To run a specific test suite:

```bash
./run_tests --gtest_filter=BPlusTreeTest.*
```

For additional build options and troubleshooting, see [BUILD.md](BUILD.md).

## Example Usage

The current command-line interface supports basic key-value operations.

```text
minidb> INSERT 1 hello
OK

minidb> INSERT 2 world
OK

minidb> GET 1
hello

minidb> SCAN 1 2
Found 2 results:
  1 -> hello
  2 -> world
```

*Note: The command examples represent the basic key-value interface, not full SQL support.*

## Implementation Status

| Component | Status |
|---|---|
| Page Management | Implemented |
| Disk Manager | Implemented |
| Buffer Pool | Implemented |
| B+ Tree Index | Implemented |
| Table Operations | Implemented |
| WAL | Implemented |
| Transaction Manager | Implemented |
| MVCC | Implemented |
| Lock Manager | Implemented |
| Query Processing | Partial |
| Replication / Raft | Planned / Stub |
| Consistent Hashing | Basic implementation |
| Shard Management | Planned |
| Monitoring | Planned |

## Future Work

- Complete SQL parsing and execution.
- Add update, delete, join, and aggregation operators.
- Improve query optimization and cost estimation.
- Complete replication using Raft consensus.
- Implement multi-node shard management and query routing.
- Add integration tests and performance benchmarks.
- Improve monitoring and operational tooling.

## Learning Objectives

This project provides practical experience with:

- Database storage engines and indexing.
- Memory and buffer management.
- Transaction isolation and concurrency control.
- Logging and crash recovery.
- Query execution and optimization.
- Distributed systems fundamentals.
- Systems programming in modern C++.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE) for details.

---

**Author:** [Avishkar Pawar](https://github.com/avishkar-004)
