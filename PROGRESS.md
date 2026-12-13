# ConnectX Implementation Progress

Tracking every milestone, verification command, observed evidence, failures, and next concrete step.

## Environment Inspection
- **OS:** macOS 26.7.3 (arm64, Build 25G342)
- **Compiler:** Apple Clang 21.0.0 (`arm64-apple-darwin25.6.0`), CMake 4.3.2, Ninja 1.13.2
- **Libraries:** Boost 1.90.0 (Asio), OpenSSL 4.1.0, SQLite 3.51.0/3.54.1, nlohmann_json 3.12.0, libsodium 1.0.22, GoogleTest 1.18.0, Qt 6.12.1 (`qtbase`)
- **Docker:** CLI 29.6.2 installed; local daemon not running (`DOCKER_DAEMON_NOT_RUNNING`)

## Milestone Checklist

| Milestone | Status | Evidence & Notes |
|---|---|---|
| 1. Toolchain and echo | Done | `examples/posix_echo/` compiled cleanly; verified 2 concurrent clients exchanging length-prefixed echo frames on `127.0.0.1:57769`. Fixed macOS `::connectx` global namespace collision by adopting `namespace cx`. |
| 2. Protocol and async sessions | Done | `FrameDecoder` pre-allocation cap (64 KiB), RFC 3629 UTF-8 validator, Boost.Asio `io_context` pool + per-session `strand` + single outstanding write queue. Tests #1–#4 pass. |
| 3. TLS, identity and SQLite | Done | Verified TLS with local CA + hostname SANs, Argon2id `AuthPool`, `DbExecutor` single-writer SQLite WAL + v2 migrations. Fixed `SslConnection` constructor order so `ssl_ctx` verify rules attach before `SSL_new`. Tests #5–#10 & #12 pass. |
| 4. CLI messaging | Done | Non-blocking `termios` + `poll` CLI (`connectx_cli`) with hidden passwords, `/help`, private/broadcast/group/history/read/metrics. Verified via multi-process `scripts/demo_smoke.sh`. |
| 5. Reliable delivery | Done | Atomic store-before-ACK, `(sender_id, client_message_id)` idempotency, monotonic `STORED -> DELIVERED -> READ`, server restart replay, client `message_id` dedup, persisted unread counts. Test #11 passes. |
| 6. Resilience | Done | Slow-reader disconnect (`SLOW_CONSUMER`), paced `Session::replay_queue_`, idle timeout (`IDLE_TIMEOUT`), backoff+jitter reconnect, `SIGINT`/`SIGTERM` shutdown. Fixed `ClientCore` `SslConnection` UAF caught by ASan. Tests #13–#14 pass under default, ASan+UBSan, and TSan. |
| 7. Desktop (Qt 6) | Partial (Verified Launch) | `connectx_gui` built cleanly against Qt 6.12.1 Widgets with queued cross-thread signals and plain-text bubbles. Verified launching under `QT_QPA_PLATFORM=offscreen`; interactive multi-window desktop GUI clicking not tested without attached GUI session. |
| 8. Release, benchmarks, Docker & docs | Done (Docker daemon skipped) | `default`, `cli-only`, `release`, `asan-ubsan`, `tsan` presets build cleanly; 14/14 tests pass on all suites; benchmarks hit 1,000 connections & 1,000 msg/s (`p95 = 4.11 ms`, 0 errors); `Dockerfile`, `compose.yaml`, CI workflow, and all 9 docs written. Docker runtime container test skipped because local Docker daemon is stopped. |

## Verification Limits
- Local Docker daemon was not running, so `docker build` / `docker compose up` was not executed locally.
- Multi-window interactive Qt 6 GUI visual clicking was not executed in this headless session (`QT_QPA_PLATFORM=offscreen` startup check succeeded).
- Linux GCC/Clang execution was configured in `.github/workflows/ci.yml` and `Dockerfile`, not executed natively on a Linux host here.
