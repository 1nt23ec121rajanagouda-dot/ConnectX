# ConnectX — Real-Time Multi-User Chat System in C++17

ConnectX is a multi-user, TLS-encrypted, persistent chat server and cross-platform client suite built in **C++17** using **Boost.Asio**, **OpenSSL**, **SQLite (WAL)**, **libsodium (Argon2id)**, **nlohmann/json**, **GoogleTest**, and **Qt 6 Widgets**.

---

## Features Implemented
- **Verified TLS Transport:** Server and clients enforce TLS 1.2/1.3 with local CA validation and hostname checking (`localhost` / `127.0.0.1` SANs). Untrusted CAs and mismatched hostnames are rejected.
- **Binary Length-Prefixed Framing:** 4-byte unsigned big-endian length header + UTF-8 JSON object (`64 KiB` frame cap checked before payload allocation; `4 KiB` message body cap; strict RFC 3629 UTF-8 validation).
- **Concurrency & Backpressure:**
  - Multi-threaded `boost::asio::io_context` pool with per-connection `strand` serialization and single outstanding write queue.
  - Bounded `AuthPool` worker threads for Argon2id password hashing/verification so expensive auth never blocks I/O threads.
  - Dedicated `DbExecutor` writer thread serializing SQLite WAL transactions.
  - Slow-reader disconnect policy (`max_pending_out_frames` / `max_pending_out_bytes`), heartbeat & idle timeouts, capped exponential backoff + jitter reconnect, and controlled `SIGINT`/`SIGTERM` shutdown.
- **Product & Integrity Guarantees:**
  - Canonical lowercase username uniqueness, single active session per user (`SESSION_REPLACED` + stale-disconnect generation guard), online presence & transient broadcasts.
  - Private chats & full group lifecycle (`create`, `invite`, `accept`, `decline`, `leave`, `remove`, `transfer`, `promote`, `demote`, `delete`, last-owner rule, membership-period history gating, recipient snapshot on send, cancelled delivery on removal).
  - Atomic store-before-`STORED` ACK, `(sender_id, client_message_id)` idempotency, monotonic `STORED -> DELIVERED -> READ` receipts, persisted unread counts across restarts, offline replay, and client-side `message_id` deduplication.
  - Configurable token-bucket rate limiting, structured JSON logs (no secrets/chat bodies), and live `METRICS` telemetry.
- **Two Clients Sharing One Networking Core:** Interactive non-blocking terminal CLI (`connectx_cli`) and Qt 6 Widgets desktop app (`connectx_gui`), both built atop `connectx_client_core`.

---

## 1. Prerequisites & Setup

### macOS (Apple Silicon / Intel via Homebrew)
Tested on macOS 26.7.3 (arm64) with Apple Clang 21.0.0 and CMake 4.3.2:
```bash
brew install boost openssl@3 sqlite nlohmann-json libsodium googletest ninja qtbase
```

### Ubuntu / Debian Linux
```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config \
  libboost-dev libssl-dev libsqlite3-dev libsodium-dev nlohmann-json3-dev \
  libgtest-dev openssl qt6-base-dev
```
*(Skip `qt6-base-dev` for headless builds using `--preset cli-only`.)*

---

## 2. Generate Local TLS Certificates

```bash
./scripts/gen_certs.sh certs
```
Creates a local Development CA (`certs/ca.crt`, `certs/ca.key`) and a `localhost` + `127.0.0.1` SAN server certificate (`certs/server.crt`, `certs/server.key`). Private keys are excluded via `.gitignore`.

> **Security Note:** TLS encrypts data in transit between client and server; the server itself inspects plaintext frames to route, authorize, and store messages in SQLite (not end-to-end encrypted).

---

## 3. Build & Run Tests

```bash
# Default build (Server + CLI + Qt6 GUI + Tests + Benchmark + POSIX Echo)
cmake --preset default
cmake --build --preset default -j

# Run unit & TLS integration suite
ctest --preset default --output-on-failure
```

Other presets in `CMakePresets.json`:
- `cli-only`: Release build without Qt 6 (`CONNECTX_BUILD_GUI=OFF`).
- `release`: Optimized Release build including Qt 6 GUI & benchmark.
- `asan-ubsan`: AddressSanitizer + UndefinedBehaviorSanitizer.
- `tsan`: ThreadSanitizer.

---

## 4. Quick Start (4 Separate Terminal Windows)

**Terminal 1 — Start Server:**
```bash
./build/default/connectx_server \
  --host 127.0.0.1 --port 8443 \
  --db local_data/connectx.db \
  --cert certs/server.crt --key certs/server.key
```

**Terminals 2, 3, 4 — Launch CLI Clients (Raj, Rahul, Sneha):**
```bash
./build/default/connectx_cli --host 127.0.0.1 --port 8443 --ca certs/ca.crt --hostname localhost
```
Or launch Qt 6 Desktop GUI clients:
```bash
./build/default/connectx_gui --host 127.0.0.1 --port 8443 --ca certs/ca.crt --hostname localhost
```

Inside each CLI:
```text
/register Raj          # prompts hidden password
/login Raj             # prompts hidden password
/msg Rahul Hello!
/all Online broadcast!
/group create team
/group invite team Rahul
/group accept team     # run as Rahul
/g team Hello team!
/history group team
/read private Raj
/metrics
/quit
```

See [`docs/DEMO.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/DEMO.md) for the complete 3-minute Raj/Rahul/Sneha script and automated `./scripts/demo_smoke.sh` check.

---

## 5. POSIX Socket Teaching Example

Compile & run the standalone thread-per-client echo example (built automatically as `connectx_echo_server` and `connectx_echo_client`):
```bash
./build/default/connectx_echo_server 9001
./build/default/connectx_echo_client 9001 hello world
```

---

## 6. Docker (Linux Server)

```bash
docker compose up --build
```
Or manually:
```bash
docker build -t connectx:local .
docker run --rm -p 127.0.0.1:8443:8443 connectx:local
```

---

## 7. Safe Demo Reset & Troubleshooting

- **Reset demo database & certs:**
  ```bash
  rm -f local_data/connectx.db* certs/ca.* certs/server.*
  ./scripts/gen_certs.sh certs
  ```
- **TLS handshake failed (`certificate verify failed`):** Ensure `--ca certs/ca.crt` matches the CA that signed `certs/server.crt`, and `--hostname localhost` matches the certificate SAN.
- **Port already in use:** Pass `--port 0` to bind an ephemeral port or change `--port 9443`.
- **Qt 6 not found on macOS:** Ensure `qtbase` is installed (`brew install qtbase`). You can always build `--preset cli-only` without Qt.

---

## 8. Documentation Index

- [`docs/PROTOCOL.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/PROTOCOL.md) — Framing, message types, IDs, error codes, and delivery state machine
- [`docs/ARCHITECTURE.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/ARCHITECTURE.md) — Component, ERD, and sequence diagrams + thread/ownership design
- [`docs/LEARNING.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/LEARNING.md) — Beginner systems guide mapped to code + Big-O analysis
- [`docs/DEMO.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/DEMO.md) — 3-minute live interview demo script
- [`docs/TEST_REPORT.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/TEST_REPORT.md) — Unit, integration, ASan/UBSan, and TSan verification report
- [`docs/BENCHMARKS.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/BENCHMARKS.md) — Load generator methodology and measured results
- [`docs/INTERVIEW.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/INTERVIEW.md) — Pitches, 30 Q&As, 5 tradeoffs, and real bugs fixed
- [`docs/RESUME.md`](file:///Users/raj/Movies/Wondershare Filmora Mac/Projects/ConnectX/docs/RESUME.md) — Resume bullets backed by verified behavior and metrics

---

## Future Work (Intentionally Deferred)
- File/media attachment transfer (chunked upload/download + object store)
- Ephemeral typing indicators & online user search/directory pagination
- Message editing/deletion & full-text search (SQLite FTS5)
- Horizontal multi-node clustering (shared broker/Redis pub-sub, external PostgreSQL) & Prometheus/Grafana dashboards
- Cloud deployment & TLS certificate rotation (Let's Encrypt / ACME)
