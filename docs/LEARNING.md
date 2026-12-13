# ConnectX Systems & C++17 Learning Guide

This guide explains the core networking, concurrency, and persistence concepts behind ConnectX and points directly to working code in this repository.

## 1. IP Addresses, Ports, and the TCP Handshake
- An **IP address** (e.g. `127.0.0.1` loopback) identifies a host interface; a **16-bit TCP port** (e.g. `8443`) identifies a listening socket on that host.
- Before application bytes flow, the kernel performs a **3-way TCP handshake** (`SYN` -> `SYN-ACK` -> `ACK`), establishing bidirectional reliable byte streams with sequence numbers and flow control.
- See: [`examples/posix_echo/echo_server.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/examples/posix_echo/echo_server.cpp) (`socket`, `setsockopt(SO_REUSEADDR)`, `bind`, `listen`, `accept`) and [`examples/posix_echo/echo_client.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/examples/posix_echo/echo_client.cpp) (`inet_pton`, `connect`).

## 2. TCP Stream Semantics & Length-Prefixed Framing
- TCP is a **byte stream**, not a message protocol: one `send()` of 100 bytes can arrive across three `recv()` calls (`30 + 50 + 20`), or two messages can coalesce into one `recv()`.
- ConnectX solves message boundaries with a **4-byte unsigned big-endian length header** followed by UTF-8 JSON.
- See: `cx::examples::send_all` / `recv_exact` in [`examples/posix_echo/echo_common.hpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/examples/posix_echo/echo_common.hpp) and the incremental state machine `cx::protocol::FrameDecoder::feed` in [`common/src/protocol.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/common/src/protocol.cpp).

## 3. Blocking Thread-Per-Client vs. Asynchronous Event Loops (Boost.Asio)
- **Blocking (`posix_echo`):** Simple to read, but each client consumes an OS thread (~1-8 MiB stack), blocking inside `recv()`. At 1,000+ connections, memory and context switching explode, and shutdown requires timeout/socket shutdown tricks.
- **Asynchronous (`Boost.Asio`):** A small pool of I/O threads (`io_threads`, e.g., 4 threads) multiplexes thousands of sockets via OS readiness (`kqueue` on macOS, `epoll` on Linux). When a socket has data, Asio invokes the registered completion handler.
- **Strands:** Because multiple I/O threads run `io_context::run()`, per-socket handlers are bound to a `boost::asio::strand` in [`server/src/session.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/server/src/session.cpp), ensuring sequential execution per connection without lock contention.

## 4. RAII and Smart Pointers
- **RAII (Resource Acquisition Is Initialization):** Resources are tied to object lifetimes so destructors clean up even on early returns or exceptions:
  - `UniqueFd` closes POSIX socket FDs ([`examples/posix_echo/echo_common.hpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/examples/posix_echo/echo_common.hpp)).
  - `SqliteDb`, `Statement`, and `Transaction` close handles, finalize prepared statements, and auto-rollback uncommitted SQLite transactions ([`database/src/sqlite_db.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/database/src/sqlite_db.cpp)).
- **`std::shared_ptr` + `enable_shared_from_this`:** Async I/O outlives the initiating stack frame. Capturing `self = shared_from_this()` guarantees `Session` and `ClientCore` stay alive until handlers finish ([`server/src/session.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/server/src/session.cpp), [`client/src/client_core.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/client/src/client_core.cpp)).

## 5. Thread Pools, Bounded Queues, and Backpressure
- **Argon2id Worker Pool:** Password hashing deliberately costs CPU and memory. `AuthPool` offloads it onto fixed worker threads reading from `BoundedQueue<T>` (`std::mutex` + `std::condition_variable`), rejecting overflows immediately with `SERVER_BUSY` ([`common/include/cx/common/bounded_queue.hpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/common/include/cx/common/bounded_queue.hpp), [`server/src/auth_pool.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/server/src/auth_pool.cpp)).
- **Slow-Reader Backpressure:** If a client stops reading, `Session::send_json` bounds `write_queue_` by frame count and byte size and disconnects slow consumers cleanly while keeping durable messages safe in SQLite.

## 6. Database Transactions, Indexes, and Algorithmic Complexity
- **Atomic Commits (`BEGIN IMMEDIATE`):** Storing a message and all recipient receipt rows happens inside one transaction before replying `ACK(STORED)` ([`database/src/store.cpp`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/database/src/store.cpp)).
- **Time Complexity:**
  - **Online user lookup (`OnlineRegistry::find_session`):** $O(1)$ average via `std::unordered_map<int64_t, OnlineEntry>`.
  - **Group fan-out (`Store::store_group_message` + delivery):** $O(M)$ where $M$ is active group member count (`idx_group_active_member` partial index).
  - **History query (`Store::fetch_history` with keyset cursor `id < before_id`):** $O(\log N + K)$ where $N$ is conversation messages and $K$ is page limit (`idx_msg_private`, `idx_msg_group`), avoiding $O(\text{OFFSET} + K)$ scans.
