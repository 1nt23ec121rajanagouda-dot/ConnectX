# ConnectX | Build a real-time multi-user chat system in C++17

Act as my senior C++ engineer and interview mentor. Build a complete, runnable project in this workspace. I am an engineering student preparing for software engineering placements. I want to demonstrate real private and group chats between separate processes, explain the code from first principles, and defend design decisions with reproducible tests.

Start by inspecting the workspace, OS, compiler, packages and existing work. Summarize your implementation plan briefly, then start coding in the same session. Create the actual files, configure dependencies, compile, launch, test, debug and document the system. Continue through all required milestones without waiting for me to type “next”. Preserve unrelated files and existing changes. Use the current folder if it is already the project root, otherwise create ConnectX/. Keep all work local. Do not publish, push, open public ports or change system security settings.

Keep a PROGRESS.md checklist with evidence, failures and the next concrete step. If interrupted, resume from that file after checking the code. If a dependency is unavailable, complete independent work and give the exact remaining commands. Distinguish implemented, tested, failed and unverified work. Never invent output or mark a mock as a working feature.

## 1. Define success through a live demo

I should be able to start a server, launch three clients, and register Raj, Rahul and Sneha. Raj privately messages Rahul while Sneha sees nothing. Raj creates a group with Rahul. Sneha cannot see its history or post until admitted. Rahul disconnects. Raj sends a second private message, the server restarts, and Rahul signs back in. The message appears once, the unread count updates and Raj can see the delivery status. Repeat this as an automated integration test with assertions on all three clients. Use isolated test data and generated credentials.

Deliver a terminal client and a Qt 6 desktop client using the same C++ networking core. The terminal client must remain fully usable without Qt. Include the server, a test suite, a local load generator, a Linux Docker build, beginner documentation and an interview preparation guide.

## 2. Use a focused stack

- Target macOS with Apple Clang and Linux with GCC or Clang. Use C++17, CMake, CTest and GoogleTest. Provide reproducible dependency setup for Homebrew and Ubuntu, with versions actually tested. Avoid machine-specific absolute paths.
- Use TCP, Boost.Asio for asynchronous I/O, OpenSSL for TLS, nlohmann/json, SQLite, libsodium for Argon2id and Qt 6 Widgets. Keep server dependencies independent of the GUI.
- First create a small, separate POSIX loopback echo example in examples/ to teach socket, bind, listen, accept, connect, send, recv and close. Handle partial transfers and cleanup. Demonstrate it with two connections and explain the limitations of one thread per client. Use Boost.Asio for the final server.
- Use a single server process and a single persistent database. Keep deployment simple. Defer distributed infrastructure and unrelated features.

## 3. Organize the implementation

Use coherent CMake targets for shared protocol code, client core, server, CLI, desktop, tests and benchmark. Organize source under common/, server/, client/, gui/, database/, tests/, benchmarks/, examples/, scripts/ and docs/ as appropriate. Supply CMakePresets.json, .gitignore, configuration examples, Dockerfile and compose.yaml. Keep generated secrets, database files and build products outside version control.

Separate session management, routing, authentication, group permissions, message persistence and delivery. Use RAII for resources, clear ownership and small interfaces. Explain why each shared pointer is needed. Avoid global mutable state and unnecessary class hierarchies.

### Concurrency and resilience

- Use a configurable pool of I/O threads running an io_context. Serialize per-connection state through an Asio strand and use one outstanding write per socket. Keep buffers alive until completion. Protect the online registry and avoid holding locks during network or database work.
- Use a bounded worker queue and a fixed number of workers for expensive password operations. Serialize SQLite writes through a dedicated database executor. Return results to the correct strand. Ensure a stale disconnect cannot remove a newer session. Demonstrate mutex, condition_variable and clean worker shutdown where appropriate.
- Bound pending work and outgoing bytes per connection. Define and test a slow-reader policy. Disconnect overloaded consumers cleanly and allow durable messages to be recovered. Never silently discard acknowledged messages.
- Add configurable heartbeat and idle timeouts, reconnect with capped exponential backoff and jitter, and controlled shutdown on SIGINT/SIGTERM. Cancel timers, stop accepting connections, drain or reject work explicitly, close resources and join threads. No busy waiting or detached threads with unsafe lifetimes.

## 4. Specify the wire protocol

Use a four-byte unsigned big-endian payload length followed by that many bytes of UTF-8 JSON. Cap frames at 64 KiB before allocating, and chat text at 4 KiB. Read exactly the header then exactly the payload. Handle fragmented frames, multiple frames in one read, partial writes, invalid UTF-8, malformed JSON, unknown types and disconnects mid-frame. Document which errors close a connection.

Use a version field, message type, request ID for correlating responses and a stable client_message_id for retryable sends. Use server-generated message IDs and UTC timestamps. Derive sender identity exclusively from the authenticated session. Document requests, responses, unsolicited events, error codes and state transitions in docs/PROTOCOL.md.

Example payloads after login, excluding the binary length header

~~~json
{"v":1,"type":"SEND_PRIVATE","request_id":"r1","client_message_id":"m101","to":"Rahul","text":"Hello Rahul!"}
~~~

~~~json
{"v":1,"type":"ACK","request_id":"r1","client_message_id":"m101","message_id":501,"status":"STORED"}
~~~

Implement registration, login, logout, user presence, private messages, broadcast, group actions, history, unread counts, receipt updates, heartbeat and typed errors. Document the distinction between a request ID and a persistent message ID.

## 5. Implement product behavior and data integrity

- Enforce unique usernames with documented normalization. Use one active session per user and define how a repeated login behaves. Provide an online user list and join/leave notifications. Broadcast goes to currently connected authenticated users only. Clearly label broadcasts as transient.
- Support private chats and named groups. Implement creation, invitation, acceptance, membership listing, posting, leaving, member removal, ownership transfer and deletion. Only authorized owners/admins may manage membership. Define the last-owner rule. Enforce permissions on every relevant server operation, including history and receipt access.
- Show only group messages sent during a user's membership. Deny group history after removal and prevent access to missed periods after rejoining. Snapshot eligible recipients when storing a group message. Stop pending group delivery to removed members.
- Store users, groups, membership periods, invitations, messages and per-recipient receipts in SQLite. Use versioned migrations, prepared statements, foreign keys, unique constraints, indexes, transactions and a documented busy timeout. Enable WAL where supported. Provide schema and an entity relationship diagram. Use stable cursor pagination for chat history.
- Commit each durable message and its intended recipients atomically before replying STORED. DELIVERED means the recipient client acknowledged receipt. READ means the recipient opened the conversation or explicitly marked it read. Keep status transitions monotonic. Persist unread state across restarts.
- Enforce uniqueness on sender ID plus client_message_id. On retry of identical content return the original message ID. Reject reuse for a different payload. Replay pending messages on reconnect, merge live and replayed events by server message ID and deduplicate in both clients. Define ordering by server commit sequence within each conversation. Explain why retries can cause repeated network deliveries.
- Require verified TLS for the real application. Generate a local development CA and localhost certificate with valid host names for the demo. Keep private keys private and out of Git. Clients must reject untrusted certificates and incorrect host names. State clearly that the server can read messages.
- Use libsodium Argon2id password hashes with unique salts. Never log credentials, tokens or chat bodies. Use hidden password entry. Add configurable login and message rate limits, bounded input validation and structured logs with request IDs, event type, latency and outcome.

## 6. Make both clients easy to demonstrate

The CLI must receive incoming events while the user types. Include /help and clear errors. Support commands such as /register Raj, /login Raj, /online, /msg Rahul Hello, /all Hello, /group create team, /group invite team Rahul, /group accept team, /g team Hello, /history, /read, /logout and /quit. Prompt for passwords separately. Document the exact final syntax for every action, including admin commands.

Design the Qt desktop client with a clean sign-in screen, conversation sidebar, unread badges, active chat header, scrollable message bubbles, timestamps, delivery indicators, group controls, composer and reconnect banner. Include empty, loading, failure and offline states. Support keyboard navigation, Enter to send and Shift+Enter for a new line. Render incoming text safely as plain text. Keep networking off the UI thread and pass updates through queued signals. Use real server data. Verify with multiple client instances when a display is available.

## 7. Build in working increments

| Milestone | Required evidence before marking complete |
|---|---|
| 1. Toolchain and echo | Clean build and two real clients exchanging echo messages |
| 2. Protocol and async sessions | Framing tests and concurrent clients on loopback |
| 3. TLS, identity and SQLite | Login survives restart, wrong passwords and invalid certificates fail |
| 4. CLI messaging | Three-client privacy, broadcast and group permission tests pass |
| 5. Reliable delivery | Offline replay, duplicate retry, unread and restart tests pass |
| 6. Resilience | Slow clients, queue saturation, connection loss, timeout and shutdown tested |
| 7. Desktop | Two GUI instances exchange messages, or record precise verification limits |
| 8. Release | Clean rebuild, automated tests, benchmark, container smoke test and documentation |

After each milestone, run relevant tests, fix failures and rerun. Include a short beginner explanation of what changed and why. If time or environment limits arise, preserve a runnable CLI and server first. Keep unfinished requirements visible.

## 8. Verify correctness and measure performance

Use GoogleTest and CTest for unit and integration tests, including real TLS loopback sockets, temporary databases, ephemeral ports and deterministic readiness checks. Use explicit timeouts. Include negative tests for spoofed sender IDs, unauthorized group access, duplicate usernames, malformed and oversized frames, invalid certificates, stale sessions, failed commits, lost acknowledgements and duplicate retries. Check that reconnecting during live traffic causes no missing or duplicate displayed messages. Test that the server remains responsive when a client stops reading.

Run AddressSanitizer with UndefinedBehaviorSanitizer and a separate ThreadSanitizer build where supported. Report exact configurations, failures and unsupported checks. Include a reproducible clean build and Linux CI configuration.

Build a local-only load generator. Start at 10 clients and increase to 100, 500 and 1,000 when resources allow. Distinguish idle connections from active senders. Separate connection setup from steady-state messaging. Use a warm-up, a timed run and a drain period. Report machine and build details, TLS and database settings, message size, concurrency, duration, offered rate, committed messages/sec, unique recipient deliveries/sec, p50/p95/p99 latency, CPU, peak memory, errors, missing IDs and duplicates. Measure send-to-recipient latency with a common monotonic clock in the harness. Save raw results and a readable summary.

The stretch goals are 1,000 concurrent connections, 1,000 messages/sec and p95 delivery below 50 ms on loopback. Report whether these were achieved together. Never substitute targets for measurements. Explain bottlenecks and any limits of the test.

## 9. Deliver documentation I can use in an interview

Write the following in simple English with exact commands matching the finished project.

1. README.md with prerequisites, fresh setup on macOS and Linux, certificate generation, build, tests, server startup, CLI and GUI startup, Docker, troubleshooting and safe demo reset. Include a quick-start path using separate terminal windows.
2. docs/ARCHITECTURE.md with Mermaid component, database and message-sequence diagrams. Trace a message through actual file names and functions from send to storage to delivery. Describe thread ownership, synchronization, failure recovery and tradeoffs.
3. docs/LEARNING.md teaching IP, ports, TCP handshake, sockets, framing, blocking vs asynchronous I/O, thread pools, RAII, smart pointers, queues, database transactions and indexes. Point to working code for each concept. Explain time complexity for lookup, group fan-out and history queries.
4. docs/DEMO.md with a three-minute script for Raj, Rahul and Sneha, exact commands, expected screens and a fallback terminal-only demonstration. Include a restart and one rejected unauthorized request.
5. docs/TEST_REPORT.md and docs/BENCHMARKS.md with commands, real results, raw evidence locations, untested assumptions and reproducible steps.
6. docs/INTERVIEW.md with a 30-second pitch, a two-minute explanation, 30 technical questions with answers grounded in the code, five design tradeoffs and one actual bug with its diagnosis and fix if encountered. Cover TCP vs UDP, thread-per-client vs Asio, deadlocks, partial reads, SQLite write limits, offline delivery and scaling to multiple servers. Label hypothetical improvements clearly.
7. docs/RESUME.md with three concise, truthful resume bullets using only verified features and measured metrics. Include a version without performance numbers if benchmarking was blocked.

Keep file sharing, typing indicators, editing, search, monitoring dashboards and cloud deployment in a separate future-work section. Do not let them delay the required system.

## 10. Close the task with evidence

Finish with the project path, working feature checklist, exact commands to launch the server and three clients, test counts, measured performance, known limitations and the best demo sequence. State which operating systems and interfaces you actually ran. If something remains blocked, identify the exact failure and the smallest next action. Start implementing now.
