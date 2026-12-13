# ConnectX Resume Bullets

## Version A — With Verified Benchmark Metrics
- **ConnectX Real-Time Chat System (C++17, Boost.Asio, OpenSSL, SQLite, Qt 6):** Engineered a verified-TLS multi-user chat server and dual CLI/Qt 6 desktop client sharing a common networking core, using per-connection Asio strands, bounded write/replay queues for slow-reader isolation, and a dedicated Argon2id worker pool.
- **Durability & Access Control:** Implemented length-prefixed UTF-8 JSON framing, atomic SQLite WAL commits before `ACK(STORED)`, `(sender_id, client_message_id)` idempotency, monotonic delivery/read receipts, and membership-period-gated group history enforced across server restarts.
- **Verification & Scale:** Verified 14 GoogleTest unit, integration, and resilience suites cleanly under AddressSanitizer/UBSan and ThreadSanitizer; sustained **1,000 concurrent TLS connections** at **1,000 messages/sec** with **4.11 ms p95** delivery latency and zero dropped or duplicate messages on loopback.

---

## Version B — Without Performance Metrics (Feature & Architecture Focus)
- **ConnectX Real-Time Chat System (C++17, Boost.Asio, OpenSSL, SQLite, Qt 6):** Built a verified-TLS multi-user chat server and dual CLI/Qt 6 desktop client sharing a common async networking core with per-socket strands, bounded slow-reader queues, and offloaded Argon2id password authentication.
- **Reliable Messaging & Group Semantics:** Implemented binary length-prefixed UTF-8 JSON framing, atomic SQLite WAL transactions before acknowledgment, idempotent retry handling, offline message replay with client deduplication, monotonic delivery/read receipts, and membership-period-gated group history.
- **Quality & Testing:** Authored automated GoogleTest integration, negative security, and slow-consumer resilience suites passing cleanly under AddressSanitizer, UndefinedBehaviorSanitizer, and ThreadSanitizer, backed by reproducible CMake presets and Linux CI/Docker builds.
