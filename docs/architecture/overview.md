# Architecture Overview

This document provides a high-level overview of MiniDB's architecture, explaining how all components fit together.

## Table of Contents

1. [System Architecture](#system-architecture)
2. [Layered Design](#layered-design)
3. [Data Flow](#data-flow)
4. [Component Interaction](#component-interaction)
5. [Design Principles](#design-principles)
6. [Comparison with Production Databases](#comparison-with-production-databases)

## System Architecture

MiniDB follows a classic layered database architecture, similar to PostgreSQL and MySQL.

```
┌─────────────────────────────────────────────────────────┐
│                    CLIENT APPLICATIONS                   │
│                  (SQL Queries via Network)               │
└────────────────────────┬────────────────────────────────┘
                         │
                         │ TCP/IP (Port 5432)
                         │
┌────────────────────────▼────────────────────────────────┐
│                     NETWORK LAYER                        │
│  ┌──────────────┐  ┌──────────────┐  ┌──────────────┐  │
│  │  TCP Server  │  │   Protocol   │  │  Connection  │  │
│  │              │  │  Serializer  │  │   Handler    │  │
│  │ • Accept     │  │ • Encode     │  │ • Per-client │  │
│  │ • Listen     │  │ • Decode     │  │ • Threading  │  │
│  └──────────────┘  └──────────────┘  └──────────────┘  │
└────────────────────────┬────────────────────────────────┘
                         │
                         │ Query Requests
                         │
┌────────────────────────▼────────────────────────────────┐
│                   QUERY PROCESSING LAYER                 │
│  ┌──────────────┐  ┌──────────────┐  ┌──────────────┐  │
│  │    Parser    │→ │  Optimizer   │→ │   Executor   │  │
│  │              │  │              │  │              │  │
│  │ • Tokenize   │  │ • Cost-based │  │ • SeqScan    │  │
│  │ • Parse SQL  │  │ • Plan gen   │  │ • IndexScan  │  │
│  │ • Build AST  │  │ • Scan       │  │ • Modify ops │  │
│  │              │  │   selection  │  │              │  │
│  └──────────────┘  └──────────────┘  └──────────────┘  │
└────────────────────────┬────────────────────────────────┘
                         │
                         │ Read/Write Operations
                         │
┌────────────────────────▼────────────────────────────────┐
│                   TRANSACTION LAYER                      │
│  ┌─────────────────┐  ┌─────────────────┐              │
│  │  Transaction    │  │  Lock Manager   │              │
│  │  Manager        │  │                 │              │
│  │ • BEGIN         │  │ • 2PL Protocol  │              │
│  │ • COMMIT        │  │ • Shared/Excl   │              │
│  │ • ROLLBACK      │  │ • Deadlock Det  │              │
│  │ • MVCC          │  │                 │              │
│  └─────────────────┘  └─────────────────┘              │
│                                                          │
│  ┌─────────────────┐  ┌─────────────────┐              │
│  │  MVCC Store     │  │  Write-Ahead    │              │
│  │                 │  │  Log (WAL)      │              │
│  │ • Versioning    │  │ • Durability    │              │
│  │ • Snapshots     │  │ • Recovery      │              │
│  │ • GC            │  │ • Redo/Undo     │              │
│  └─────────────────┘  └─────────────────┘              │
└────────────────────────┬────────────────────────────────┘
                         │
                         │ Page Operations
                         │
┌────────────────────────▼────────────────────────────────┐
│                    STORAGE ENGINE                        │
│  ┌──────────────┐  ┌──────────────┐  ┌──────────────┐  │
│  │  B+ Tree     │  │ Buffer Pool  │  │ Disk Manager │  │
│  │  Index       │  │              │  │              │  │
│  │ • Insert     │  │ • LRU Cache  │  │ • Page I/O   │  │
│  │ • Search     │  │ • Pin/Unpin  │  │ • Allocation │  │
│  │ • Delete     │  │ • Dirty      │  │ • File Mgmt  │  │
│  │ • Range Scan │  │   Tracking   │  │              │  │
│  └──────────────┘  └──────────────┘  └──────────────┘  │
└────────────────────────┬────────────────────────────────┘
                         │
                         │ File System Calls
                         │
┌────────────────────────▼────────────────────────────────┐
│                     OPERATING SYSTEM                     │
│              (File System, Memory, Network)              │
└─────────────────────────────────────────────────────────┘
```

## Layered Design

MiniDB is organized into distinct layers, each with specific responsibilities:

### Layer 1: Network Layer
**Purpose**: Accept client connections and handle network communication

**Components**:
- **TCP Server** (`network/server.h`): Listens for connections, manages threads
- **Protocol Handler** (`network/protocol.h`): Serializes/deserializes messages
- **Connection Manager**: One thread per client

**Responsibilities**:
- Accept incoming TCP connections
- Parse wire protocol messages
- Route queries to query processing layer
- Send responses back to clients
- Handle connection lifecycle

**Technology**: POSIX sockets, multi-threading

---

### Layer 2: Query Processing Layer
**Purpose**: Parse, optimize, and execute SQL queries

**Components**:
- **Parser** (`query/parser.h`): SQL string → Abstract Syntax Tree (AST)
- **Optimizer** (`query/optimizer.h`): AST → Optimized execution plan
- **Executor** (`query/executor.h`): Execute plan → Results

**Query Pipeline**:
```
SQL String
    ↓
Parser: "SELECT * FROM users WHERE key = 42"
    ↓
AST: {type: SELECT, table: "users", where_key: 42}
    ↓
Optimizer: Choose scan method (IndexScan vs SeqScan)
    ↓
Plan: IndexScanPlan("users", key=42)
    ↓
Executor: Execute plan against storage
    ↓
ResultSet: [{key: 42, value: "Alice"}]
```

**Optimization Strategy**:
- **Point queries** (WHERE key = value) → Index scan (O(log n))
- **Full table scans** (no WHERE) → Sequential scan (O(n))
- **Modifications** (INSERT/UPDATE/DELETE) → Direct plans

---

### Layer 3: Transaction Layer
**Purpose**: Ensure ACID properties and handle concurrency

**Components**:
1. **Transaction Manager** (`transaction/transaction_manager.h`)
   - BEGIN/COMMIT/ABORT operations
   - Transaction state tracking
   - Coordinates with other components

2. **Lock Manager** (`transaction/lock_manager.h`)
   - Two-Phase Locking (2PL) protocol
   - Shared and exclusive locks
   - Deadlock detection (wait-for graph)

3. **MVCC Store** (`transaction/mvcc.h`)
   - Multi-version concurrency control
   - Version chains per key
   - Snapshot isolation
   - Garbage collection

4. **Write-Ahead Log** (`transaction/wal.h`)
   - Durability guarantee
   - Crash recovery (redo/undo)
   - Checkpoint mechanism

**ACID Guarantees**:
- **Atomicity**: WAL ensures all-or-nothing
- **Consistency**: Locks prevent conflicts
- **Isolation**: MVCC provides snapshot isolation
- **Durability**: WAL persists before commit

---

### Layer 4: Storage Engine
**Purpose**: Efficiently store and retrieve data

**Components**:
1. **B+ Tree Index** (`storage/bplustree.h`)
   - Primary data structure
   - O(log n) search, insert, delete
   - Range scan support
   - Self-balancing

2. **Buffer Pool Manager** (`storage/buffer_pool.h`)
   - In-memory page cache
   - LRU eviction policy
   - Pin/unpin reference counting
   - Dirty page tracking

3. **Disk Manager** (`storage/disk_manager.h`)
   - Page-level file I/O
   - Page allocation
   - File organization

4. **Page** (`storage/page.h`)
   - Fixed-size (4 KB) data unit
   - Page header with metadata
   - Slot array for records

**Storage Hierarchy**:
```
Memory (Buffer Pool) ←→ Disk (Files)
     Fast, volatile          Slow, persistent
     O(1) access            O(1000s) access
```

## Data Flow

### Query Execution Flow (SELECT)

```
1. Client sends: "SELECT * FROM users WHERE key = 42"
                  ↓
2. Network Layer receives bytes, deserializes to QueryRequest
                  ↓
3. Parser converts SQL string to ParsedStatement AST
                  ↓
4. Optimizer analyzes WHERE clause, chooses IndexScanPlan
                  ↓
5. Executor dispatches to executeIndexScan()
                  ↓
6. Executor calls table->get(42)
                  ↓
7. Table delegates to B+ Tree search
                  ↓
8. B+ Tree traverses: root → internal nodes → leaf
                  ↓
9. Leaf node lookup in buffer pool
                  ↓
10. If page not in buffer pool, Disk Manager loads from file
                  ↓
11. B+ Tree returns value: "Alice"
                  ↓
12. Executor builds ResultSet: {rows: [{42, "Alice"}]}
                  ↓
13. Network Layer serializes to QueryResponse
                  ↓
14. TCP send() transmits bytes to client
```

### Write Operation Flow (INSERT)

```
1. Client sends: "INSERT INTO users VALUES (42, 'Alice')"
                  ↓
2. Network Layer deserializes
                  ↓
3. Parser creates InsertPlan
                  ↓
4. Transaction Manager: BEGIN (if not in transaction)
                  ↓
5. Lock Manager: Acquire exclusive lock on key 42
                  ↓
6. WAL: Write log record (LSN=100, type=INSERT, key=42, value='Alice')
                  ↓
7. WAL: Flush log to disk (durability)
                  ↓
8. B+ Tree: Insert (42, 'Alice') - may trigger node split
                  ↓
9. Buffer Pool: Mark page as dirty
                  ↓
10. Transaction Manager: COMMIT
                  ↓
11. Lock Manager: Release lock
                  ↓
12. Return success to client
```

## Component Interaction

### Inter-Component Communication

```
┌─────────────┐
│   Network   │──┐
└─────────────┘  │
                 │ QueryRequest
                 ↓
┌─────────────┐  ┌──────────┐  ┌───────────┐
│   Parser    │→ │Optimizer │→ │ Executor  │
└─────────────┘  └──────────┘  └─────┬─────┘
                                      │
                       ┌──────────────┴─────────────┐
                       │                            │
                       ↓                            ↓
              ┌─────────────────┐         ┌─────────────┐
              │ Transaction Mgr │←────────│   Table     │
              └────────┬────────┘         └──────┬──────┘
                       │                         │
         ┌─────────────┼─────────────┐          │
         │             │             │          │
         ↓             ↓             ↓          ↓
   ┌─────────┐  ┌──────────┐  ┌─────────┐  ┌──────────┐
   │   WAL   │  │  Lock    │  │  MVCC   │  │ B+ Tree  │
   │         │  │ Manager  │  │  Store  │  │          │
   └─────────┘  └──────────┘  └─────────┘  └────┬─────┘
                                                 │
                                                 ↓
                                          ┌─────────────┐
                                          │Buffer Pool  │
                                          └──────┬──────┘
                                                 │
                                                 ↓
                                          ┌─────────────┐
                                          │Disk Manager │
                                          └─────────────┘
```

### Key Interactions

1. **Query Path**: Network → Query Processing → Transaction → Storage
2. **Lock Coordination**: Executor ↔ Lock Manager ↔ Transaction Manager
3. **Durability**: Executor → WAL → Disk before commit
4. **Caching**: B+ Tree ↔ Buffer Pool ↔ Disk Manager

## Design Principles

### 1. Separation of Concerns
Each layer has a single, well-defined responsibility:
- Network handles I/O
- Query layer processes SQL
- Transaction layer ensures ACID
- Storage layer manages data

### 2. Modularity
Components can be understood and tested independently:
- Parser doesn't know about storage
- Storage doesn't know about SQL
- Clear interfaces between layers

### 3. Abstraction
Higher layers use lower layers through clean interfaces:
- Executor uses Table, not B+ Tree directly
- Table uses Buffer Pool, not Disk Manager directly
- Clients use SQL, not B+ Tree API

### 4. Performance
- Buffer pool caches hot pages (reduce I/O)
- B+ Tree provides O(log n) operations
- MVCC allows concurrent reads
- WAL batches writes

### 5. Reliability
- WAL ensures durability
- 2PL prevents conflicts
- Deadlock detection prevents hangs
- Error handling at every layer

## Comparison with Production Databases

### PostgreSQL

**Similarities**:
- Layered architecture (Network → Query → Transaction → Storage)
- MVCC for concurrency
- WAL for durability
- B-tree indexes

**Differences**:
- PostgreSQL: Process-per-connection (we use threads)
- PostgreSQL: More complex optimizer (joins, aggregates)
- PostgreSQL: Advanced features (triggers, procedures, etc.)
- PostgreSQL: ~1 million lines of code (we have ~12,000)

### MySQL (InnoDB)

**Similarities**:
- Thread-per-connection model
- B+ Tree storage
- MVCC (in InnoDB)
- WAL (called redo log)

**Differences**:
- MySQL: Pluggable storage engines
- MySQL: More SQL features
- MySQL: Replication built-in
- MySQL: More mature optimizer

### Redis

**Similarities**:
- Key-value model
- Network protocol

**Differences**:
- Redis: In-memory only (we persist to disk)
- Redis: Single-threaded event loop (we use threads)
- Redis: Simpler data model
- Redis: Different use case (cache vs database)

## Architecture Benefits

### For Users
- **Simple**: Easy to understand and use
- **Fast**: Efficient indexing and caching
- **Reliable**: ACID guarantees
- **Concurrent**: Multiple clients supported

### For Developers
- **Modular**: Easy to modify one component
- **Testable**: Each layer can be tested independently
- **Extensible**: Clear extension points
- **Educational**: Learn database internals

### For Operators
- **Monitorable**: Clear metrics at each layer
- **Debuggable**: Logging at component boundaries
- **Configurable**: Tunable parameters
- **Maintainable**: Clean code structure

## Next Steps

To understand specific components in detail:

- **Storage Engine**: [storage-engine.md](storage-engine.md)
- **Transaction System**: [transaction-system.md](transaction-system.md)
- **Query Processing**: [query-processing.md](query-processing.md)
- **Network Layer**: [network-layer.md](network-layer.md)

---

For API-level details, see [API Reference](../api-reference/).
For usage examples, see [Examples](../examples/).
