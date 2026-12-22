# Networked Storage Engine

A Linux-focused key-value storage engine written from scratch in C. The project combines a nonblocking TCP server, a compact binary wire protocol, an in-memory hash cache, and a page-managed on-disk B-tree prototype.

This repository is intended to demonstrate low-level systems engineering: socket programming, event-driven I/O, binary protocol design, fixed-size page storage, explicit disk synchronization, and manual memory management.

## What It Does

- Accepts TCP client connections on port `8080`.
- Uses `epoll` with nonblocking sockets to multiplex client I/O.
- Parses a custom binary protocol with network-byte-order fields.
- Supports `SET` and `GET` operations through the test client.
- Stores hot values in an in-memory hash table cache.
- Persists values to `engine.db` through a fixed-size 4 KB pager.
- Indexes persisted values with a B-tree-inspired page layout.
- Recovers previously written data from disk on restart for supported values.

## Architecture

```text
TCP clients
    |
    v
Nonblocking socket server
    |
    v
epoll event loop
    |
    v
Binary protocol parser
    |
    +--> In-memory hash cache
    |
    +--> B-tree index
              |
              v
          4 KB pager
              |
              v
          engine.db
```

### Core Components

| Component | Files | Responsibility |
| --- | --- | --- |
| Network layer | `src/network.c`, `src/network.h`, `src/main.c` | Uses edge-triggered `epoll`, per-connection bounded input/output buffers, incremental request parsing, and queued partial writes. |
| Wire protocol | `src/protocol.c`, `src/protocol.h` | Defines and validates the binary request header, including endian conversion for multi-byte fields. |
| Server orchestration | `src/main.c` | Runs the event loop, accepts clients, parses requests, coordinates cache and disk access, and sends responses. |
| Cache | `src/cache.c`, `src/cache.h` | Provides an in-memory chained hash table for fast key lookups. |
| Pager | `src/pager.c`, `src/pager.h` | Reads and writes fixed-size 4 KB pages with `pread`, `pwrite`, and `fsync`. |
| B-tree storage | `src/btree.c`, `src/btree.h`, `src/btree_format.c`, `src/btree_format.h` | Maintains a versioned, multi-level page-backed B-tree with byte-based splits and original-key comparisons. |
| Test client | `test_client.py` | Sends binary `SET` and `GET` requests to the server for local smoke testing. |

## Binary Wire Protocol

Each request starts with an 8-byte packed header followed by the key bytes and optional value bytes. The server buffers partial requests and can process multiple requests sent on one connection.

| Field | Size | Description |
| --- | ---: | --- |
| Magic byte | 1 byte | Protocol identifier. Must be `0x32`. |
| Opcode | 1 byte | `0x01` = `GET`, `0x02` = `SET`, `0x03` = `DEL` reserved. |
| Key length | 2 bytes | Unsigned 16-bit length encoded in network byte order. |
| Value length | 4 bytes | Unsigned 32-bit length encoded in network byte order. |
| Payload | Variable | Key bytes followed by value bytes. `GET` requests send only a key. |

The current implementation accepts keys up to `MAX_KEY` (1024 bytes) and
values up to `MAX_VAL` (4096 bytes). Values up to 256 bytes are stored inline;
larger values use a validated overflow page chain. Requests beyond either bound
or with invalid opcode/length combinations are rejected before payload allocation.

Example Python packing format:

```python
struct.pack("!BBHI", 0x32, opcode, key_len, value_len)
```

Each response is framed as a one-byte status, a four-byte unsigned payload
length in network byte order, and exactly that many payload bytes. Status `0`
means success, `1` means not found, and `2` means an internal error. Successful
SET responses have an empty payload; successful GET responses contain the
stored binary value. Invalid request headers or opcode/length combinations are
rejected by closing the connection.

```python
status, value_len = struct.unpack("!BI", recv_exact(sock, 5))
value = recv_exact(sock, value_len)
```

## Build Requirements

This project currently depends on Linux `epoll`, so build and run it on Linux or inside a Linux VM/container.

Required tools:

- `gcc`
- `make`
- `python3` for the test client

## Build

```bash
make
```

This produces the `engine_server` executable.

To remove build artifacts:

```bash
make clean
```

Run the integration tests and sanitizer build with:

```bash
make test
make sanitize
```

`make test-btree` runs the 10k-key split, restart, and 4 KiB value harness.

## Run

Start the server:

```bash
./engine_server
```

In another terminal, send a `SET` followed by a `GET`:

```bash
python3 test_client.py
```

Expected client behavior:

- The `SET` request receives status `0` with an empty payload.
- The `GET` request receives status `0` with the stored value as its payload.

## Implementation Notes

- Keys are hashed to 64-bit integers before being written to the B-tree layer.
- The in-memory cache stores full key strings and full value buffers.
- Values up to 256 bytes are inline; larger values use overflow pages up to `MAX_VAL`.
- The pager writes fixed 4 KB pages and calls `fsync` after disk mutations.
- `engine.db` is the local backing file used by the storage engine.

## Current Limitations

This is a systems prototype, not a production database. The most important limitations are:

- `DEL` is defined in the protocol but not implemented in the server.
- Old overflow chains leak on update because there is no free list yet.
- A crash during a multi-page insert or split can leave the tree inconsistent because there is no WAL yet.
- Per-client input and output buffers are capped at 64 KiB; a client that cannot drain responses is backpressured and may be disconnected if the peer closes.
- There is no authentication, encryption, replication, crash-recovery log, or concurrency control.
- The build is Linux-specific because it uses `epoll`.

## B-tree Format

The B-tree uses 4 KB versioned pages with explicit big-endian fields. Metadata
stores the root page ID and a reserved free-list head. Leaf and internal nodes
use slotted pages with cells packed from the end. Keys are ordered by
`(hash, original key bytes)`; internal separators route equality to the right.
Leaf splits copy the first right-side key upward, while internal splits promote
and remove a byte-balanced median. Descent, split propagation, and invariant
checking support multiple levels. Legacy or unknown database files are
rejected without modification. Checksum and LSN fields are reserved, but
checksums and WAL recovery are not active.

Leaf values up to 256 bytes are inline. Larger values up to 4096 bytes use
overflow chains with exactly sized chunks and cycle/type/length validation on
reads. Updates write a new chain before switching the leaf reference; old
pages remain allocated and leak until free-list reclamation is implemented.
A crash during a multi-page insert or split can leave the tree inconsistent
until a WAL exists.

## Roadmap

High-impact next steps:

1. Add a free list to reclaim unreachable overflow pages.
2. Add a WAL and crash-recovery integration tests.
3. Implement `DEL` with tombstones or page compaction.
4. Add a Linux CI workflow for build and smoke-test coverage.

## Repository Layout

```text
.
├── Makefile
├── README.md
├── engine.db
├── test_client.py
└── src
    ├── btree.c
    ├── btree.h
    ├── btree_format.c
    ├── btree_format.h
    ├── cache.c
    ├── cache.h
    ├── main.c
    ├── network.c
    ├── network.h
    ├── pager.c
    ├── pager.h
    ├── protocol.c
    └── protocol.h
```
