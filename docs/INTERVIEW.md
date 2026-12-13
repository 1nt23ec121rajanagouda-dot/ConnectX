# ConnectX Software Engineering Interview Prep Guide

## 1. 30-Second Elevator Pitch
> "I built **ConnectX**, a multi-user real-time chat server and dual client suite (CLI and Qt 6 desktop) in **C++17**. It runs over **verified TLS** using **Boost.Asio** thread pools with per-connection strands, **libsodium Argon2id** offloaded to a bounded worker pool, and **SQLite WAL** serialized through a single writer thread. It guarantees atomic store-before-ACK durability, idempotent retries via `(sender_id, client_message_id)`, membership-period-gated group history, slow-reader disconnection without losing committed messages, and automated GoogleTest, ASan/UBSan, and TSan verification."

---

## 2. Two-Minute Architecture Explanation
1. **Transport & Framing:** Every connection upgrades to TLS 1.2/1.3 (`OpenSSL`), with clients verifying the local CA and `localhost` SAN hostname. Over TLS, ConnectX frames messages with a **4-byte unsigned big-endian payload length** followed by UTF-8 JSON (`common/src/protocol.cpp`), checking the 64 KiB cap **before** allocating payload memory and handling 1-byte TCP splits and coalesced reads.
2. **Concurrency Model:** Rather than blocking one OS thread per client (demonstrated and critiqued in `examples/posix_echo/`), the server runs a small pool of Boost.Asio `io_context` threads (`Server`). Each socket (`Session`) executes exclusively on its own `boost::asio::strand` with a single-outstanding-write queue and bounded write buffer (`max_pending_out_frames` / `max_pending_out_bytes`).
3. **Offloading Blocking Work:** Argon2id password hashing (~20-60 ms) runs on a fixed `AuthPool` fed by a bounded `std::mutex`/`std::condition_variable` queue, so login bursts never block I/O threads. All SQLite WAL reads/writes serialize through a dedicated `DbExecutor` writer thread (`database/src/db_executor.cpp`), eliminating `SQLITE_BUSY` write contention and giving us strictly monotonic commit order (`messages.id`).
4. **Durability & Semantics:** `SEND_PRIVATE` and `SEND_GROUP` commit message + recipient rows inside one `BEGIN IMMEDIATE` transaction before returning `ACK(STORED)`. Group sends snapshot active members atomically, and `group_membership_periods` tracks exact `(start_after_message_id, end_at_message_id)` windows so removed or rejoined members never see missed or post-removal history. On reconnect, offline messages replay through a paced `Session::replay_queue_` and clients deduplicate by `message_id`.
5. **Dual Clients:** Both `connectx_cli` (non-blocking `termios` + `poll`) and `connectx_gui` (Qt 6 Widgets with `Qt::QueuedConnection` signals and `Qt::PlainText` bubbles) share the exact same `ClientCore` state machine.

---

## 3. Five Key Design Tradeoffs

1. **Single Dedicated SQLite Writer Thread (`DbExecutor`) vs. Multi-Connection Mutex/Pool:**
   - *Choice:* One dedicated thread owning one WAL `SqliteDb` handle (`database/src/db_executor.cpp`).
   - *Why:* SQLite allows only one writer at a time anyway; serializing in memory avoids lock contention/`SQLITE_BUSY` retries and guarantees `MAX(messages.id)` boundaries for group membership periods are race-free.
   - *Tradeoff:* Single-node vertical scaling ceiling (eventually swapped for PostgreSQL/connection pool if multi-server).
2. **Boost.Asio Reactor + Strands vs. One Thread Per Client:**
   - *Choice:* Configurable `io_context` thread pool + per-session `strand` (`server/src/session.cpp`).
   - *Why:* Eliminates ~1-8 MiB stack per client and scheduler thrashing at 1,000+ connections, and cleanly decouples timeouts/shutdown.
   - *Tradeoff:* Explicit async lifetime management (`shared_from_this`, captured `shared_ptr<SslConnection>`).
3. **Server-Terminated TLS vs. End-to-End Encryption (E2EE):**
   - *Choice:* Verified TLS between client and server; server inspects JSON to route, enforce group ACLs, and persist history.
   - *Why:* Keeps server-side history pagination, unread counts, and offline replay simple in a single-process project.
   - *Tradeoff:* Server operator can read message text (explicitly documented in `README.md` and `PROTOCOL.md`; E2EE like Signal Double Ratchet is future work).
4. **Keyset Cursor Pagination (`id < before_id`) vs. `OFFSET / LIMIT`:**
   - *Choice:* Keyset pagination on indexed `messages.id` (`Store::fetch_history`).
   - *Why:* $O(\log N + K)$ seek regardless of depth, and immune to row shifts when new messages arrive.
   - *Tradeoff:* Cannot jump directly to arbitrary "page 47" without a cursor ID.
5. **Slow-Reader Disconnect Policy vs. Unbounded Server Buffering:**
   - *Choice:* Bound `write_queue_` by frame count and bytes; disconnect backlogged consumers while keeping messages durable in SQLite (`status = 0`).
   - *Why:* One stalled client cannot exhaust server RAM or affect healthy users.
   - *Tradeoff:* Disconnected slow client must reconnect and replay pending messages.

---

## 4. Real Bugs Diagnosed & Fixed During Development

### Bug A — macOS `<sys/socket.h>` `::connectx` Namespace Collision
- **Symptom:** Compiling `examples/posix_echo` failed with `error: redefinition of 'connectx' as different kind of symbol` pointing to `/usr/include/sys/socket.h:740:5`.
- **Diagnosis:** Apple's macOS SDK defines a C syscall wrapper `int connectx(int, const sa_endpoints_t *, ...)` in the global namespace.
- **Fix:** Renamed the C++ root namespace from `connectx` to `cx` across all modules (`common`, `database`, `server`, `client`, `gui`, `tests`).

### Bug B — `ClientCore` `SslSocket` Heap-Use-After-Free Caught by AddressSanitizer
- **Symptom:** ASan reported `heap-use-after-free` in `boost::asio::ssl::detail::io_op::operator()` during `IntegrationChatTest` teardown.
- **Diagnosis:** `ClientCore::disconnect()` called `socket_.reset()` immediately after `lowest_layer().cancel()`, freeing the `ssl::stream` while an already-queued cancelled `async_read_some` completion handler still held a reference to it on `strand_`.
- **Fix:** Bundled `ssl_ctx` and `socket` (in declaration order so `socket` destroys before `ssl_ctx`) into `struct SslConnection` managed by `std::shared_ptr<SslConnection>` (`client/include/cx/client/client_core.hpp`), and captured `auto conn = conn_` inside every Asio lambda (`client/src/client_core.cpp`). Also used `std::shared_ptr<boost::asio::io_context>` captured by `io_thread_` and guarded `io_thread_.join()` against self-join (`EDEADLK`).

### Bug C — Login Burst Replay Triggering Slow-Reader Disconnect
- **Symptom:** Under strict `max_pending_out_bytes = 1024`, reconnecting with 100+ pending offline messages disconnected the recovering client during `LOGIN` before `AUTH_OK` flushed.
- **Diagnosis:** `Server::handle_login` pushed `AUTH_OK` (with full 3.8 KiB `last_preview` strings) plus every pending replay frame into `write_queue_` synchronously in one burst.
- **Fix:** Truncated `last_preview` to UTF-8-safe 120 bytes in `Store::get_conversations_summary()`, enforced slow-reader limits only when `!write_queue_.empty()`, and added a paced `Session::replay_queue_` (`server/src/session.cpp`) that feeds pending messages one-by-one as `async_write` completes.

---

## 5. Thirty Technical Interview Questions & Answers

### Networking & Wire Protocol
1. **Why TCP instead of UDP for ConnectX?**
   TCP gives in-order, reliable byte delivery, congestion control, and native OpenSSL TLS support. Building reliability, retransmission, ordering, and encryption over UDP (like QUIC) would duplicate TCP+TLS unnecessarily for a single-server chat app.
2. **Why do you need length-prefixed framing on top of TCP?**
   TCP is an unstructured byte stream, not message-delimited (`send()` of 200 bytes can arrive as two `recv()` calls of 70 and 130 bytes, or two frames can coalesce). Our 4-byte big-endian header (`FrameDecoder` in `common/src/protocol.cpp`) reconstructs exact message boundaries.
3. **Why check the 4-byte length against 64 KiB before allocating?**
   To prevent memory-exhaustion DoS: an attacker sending `0xFFFFFFFF` in the header would otherwise trigger a 4 GiB `vector::reserve` / `resize` before authentication.
4. **How do you handle partial reads, coalesced frames, and partial writes?**
   `FrameDecoder::feed()` uses a two-state machine (`ReadingHeader` / `ReadingPayload`) that loops over arbitrary chunk sizes (even 1 byte at a time) and emits 0, 1, or $N$ frames per read. On writes, `Session::do_write()` uses `boost::asio::async_write` (which loops internally until all bytes flush) with one in-flight write queued on `strand_`.
5. **What happens if a client disconnects mid-frame?**
   `Session::do_read()` checks `decoder_.in_mid_frame()`, logs `disconnect_mid_frame`, increments `protocol_errors`, and closes the session cleanly without corrupting other clients.
6. **Why validate UTF-8 separately from `nlohmann::json`?**
   Checking `is_valid_utf8()` (`common/src/protocol.cpp`) before JSON parsing enforces strict RFC 3629 compliance (rejecting overlong encodings and lone UTF-16 surrogates) consistently across both wire frames and chat text.
7. **What is the difference between `request_id`, `client_message_id`, and `message_id`?**
   `request_id` correlates a transient RPC response on one TCP connection. `client_message_id` is the client's durable idempotency key per `(sender_id, client_message_id)`. `message_id` is the server's persistent monotonic SQLite primary key defining conversation order and dedup identity.
8. **Why does the server verify sender identity from the session instead of the JSON `from` field?**
   Trusting client-supplied `from` would allow trivial impersonation. `Server::handle_send_private` and `handle_send_group` ignore any `from` field and read `session->user_id()` / `session->username()`.

### Concurrency, Boost.Asio & C++17
9. **Why use Boost.Asio instead of one thread per client?**
   Thread-per-client (`examples/posix_echo/`) wastes ~1-8 MiB stack per client, suffers context-switch overhead, and complicates timeouts/cancellation. Asio multiplexes thousands of sockets via `kqueue`/`epoll` on a small thread pool (`io_threads`).
10. **How does `boost::asio::strand` prevent data races without mutexes inside `Session`?**
    A `strand` guarantees non-concurrent execution of handlers posted to it across all I/O pool threads, acting as a serialized execution queue for `write_queue_`, `decoder_`, and socket operations.
11. **Why must only one `async_write` be outstanding per socket at a time?**
    In Boost.Asio, overlapping `async_write` calls on the same stream interleave TLS records/TCP bytes and trigger undefined behavior. `Session::writing_` ensures the next `async_write` starts only inside the previous write's completion handler.
12. **How do you prevent deadlocks in ConnectX?**
    We never hold `OnlineRegistry::mu_` across socket writes or DB work (we snapshot `shared_ptr<Session>` and release the lock immediately), serialize all SQLite calls onto one `DbExecutor` thread, and never synchronously block I/O threads on DB or Argon2id.
13. **Why does `Session` inherit `std::enable_shared_from_this`?**
    Async reads, writes, and timers execute after the initiating function returns; capturing `self = shared_from_this()` guarantees the `Session` object and its buffers remain alive until every pending handler finishes.
14. **Why does `OnlineRegistry` store `std::weak_ptr<Session>` instead of `std::shared_ptr<Session>`?**
    A `shared_ptr` in the global registry would keep closed sessions alive if cleanup lagged; `weak_ptr` lets `Session` destruct immediately when its async I/O ends, while `find_session()` safely promotes via `.lock()`.
15. **How do you prevent a stale socket disconnect from kicking a newly logged-in session?**
    `OnlineRegistry` stores a monotonic `session_id` alongside `user_id`. `unregister_if_match(user_id, session_id)` removes the entry only if the stored `session_id` matches (`server/src/online_registry.cpp`).
16. **Why run Argon2id on a separate `AuthPool` with a `BoundedQueue`?**
    Argon2id takes tens of milliseconds and 16 MiB RAM per hash. Running it on I/O threads would freeze heartbeats and message routing for everyone. Bounding the queue protects against memory exhaustion under login floods (`SERVER_BUSY`).
17. **What happens during graceful shutdown (`SIGINT`/`SIGTERM`)?**
    `Server::stop()` closes the acceptor, notifies and closes all active `Session`s, resets `work_guard_`, stops `io_ctx_`, joins `io_threads_`, closes and drains `AuthPool` and `DbExecutor`, and closes SQLite cleanly.
18. **Why use `std::chrono::steady_clock` for rate limiting and timeouts instead of `system_clock`?**
    `system_clock` can jump forward/backward on NTP updates or DST/manual clock changes, whereas `steady_clock` is monotonic and strictly measures elapsed intervals.
19. **How does Qt 6 GUI avoid blocking or crashing from background network callbacks?**
    `ClientCore` runs on its own Asio thread and invokes callbacks that emit Qt signals connected with `Qt::QueuedConnection` (`gui/src/chat_window.cpp`), marshaling all widget updates safely onto the Qt main UI thread.
20. **How does the Qt UI prevent HTML/XSS injection in chat bubbles?**
    Every message `QLabel` explicitly sets `setTextFormat(Qt::PlainText)` instead of `AutoText` or `RichText`.

### Persistence, Reliability & Scalability
21. **Why SQLite with WAL mode and `BEGIN IMMEDIATE`?**
    WAL allows concurrent readers without blocking writers and improves fsync throughput. `BEGIN IMMEDIATE` acquires the write lock up front so two writers never deadlock upgrading from read to write locks.
22. **Why commit before replying `ACK(STORED)`?**
    If the server ACKed first and crashed before disk commit, the sender would believe the message is durable when it was lost. Atomic commit-before-ACK guarantees durability.
23. **How do idempotent retries work and why can retries still produce repeated network deliveries?**
    `messages` enforces `UNIQUE(sender_id, client_message_id)` and stores `body_sha256`. Retrying the same payload returns the existing `message_id`; reusing the key with different text/target fails with `IDEMPOTENCY_CONFLICT`. Repeated network deliveries can still occur if the recipient disconnects before sending `ACK_DELIVERED` (so the server replays `status = 0` on reconnect), which is why `ClientCore` deduplicates by `message_id`.
24. **How do you enforce group membership periods (no pre-join, post-removal, or gap-period history)?**
    `group_membership_periods` records `(start_after_message_id, end_at_message_id)` using the monotonic `messages.id` sequence inside `DbExecutor`. `Store::fetch_history` checks current active membership (`left_at_ms IS NULL`) and filters `m.id > p.start_after_message_id AND (p.end_at_message_id IS NULL OR m.id <= p.end_at_message_id)`.
25. **Why snapshot group recipients on send and cancel rows on member removal?**
    Snapshotting active members into `message_recipients` atomically avoids missing offline members or leaking to future joiners. Setting `cancelled = 1` where `status = 0` when removing a member stops pending offline deliveries immediately.
26. **How does the last-owner rule work?**
    `Store::leave_group` rejects leaving (`OWNER_TRANSFER_REQUIRED`) if the caller is `owner` and other active members remain; if they are the sole member, leaving closes the period and marks the group deleted.
27. **What are SQLite's write limits and how does ConnectX mitigate them?**
    SQLite allows only one writer at a time (~thousands of individual fsync transactions/sec depending on disk). `DbExecutor` eliminates multi-thread contention, uses `PRAGMA synchronous = NORMAL` in WAL mode, and uses composite B-tree indexes. *(Hypothetical scaling: batching multiple messages per commit or moving to PostgreSQL partitioned by conversation ID.)*
28. **How does reconnect work without thundering-herd storms?**
    `ClientCore::schedule_reconnect()` uses capped exponential backoff (`min(max_ms, base_ms * 2^attempt)`) plus cryptographic full jitter (`randombytes_uniform`), spreading reconnect storms across time.
29. **How do you test slow readers deterministically?**
    `tests/test_resilience.cpp` sets `max_pending_out_frames = 2`, connects a raw SSL socket that reads `AUTH_OK` and stops reading, floods 3.8 KiB messages until `slow_reader_disconnects >= 1`, verifies healthy `PING` latency, then reconnects and verifies zero message loss.
30. ***(Hypothetical)* How would you scale ConnectX across multiple servers?**
    Place stateless TLS gateway nodes behind a Layer-4/TLS load balancer, keep user-to-gateway session routing in Redis/consistent-hash registry + NATS/Kafka pub-sub for cross-node message fan-out, and move persistence from SQLite to PostgreSQL/CockroachDB sharded by conversation/group ID while preserving the same `client_message_id` idempotency constraint and `DbExecutor`-style repository interface.
