# ConnectX Verification & Test Report

**Environment:** macOS 26.7.3 (arm64), Apple Clang 21.0.0, CMake 4.3.2, Boost 1.90.0, OpenSSL 4.1.0, SQLite 3.51.0/3.54.1, libsodium 1.0.22, nlohmann_json 3.12.0, GoogleTest 1.18.0, Qt 6.12.1.

---

## 1. Automated CTest Suites (14/14 Passing Across All Presets)

All 14 GoogleTest cases were executed after the final code edit across three build configurations:

| Preset | Command | Passed / Total | Duration | Memory / Thread Errors |
|---|---|---:|---:|---|
| `default` (RelWithDebInfo + Qt6) | `ctest --preset default --output-on-failure` | **14 / 14** | 3.12 s | None |
| `asan-ubsan` (ASan + UBSan) | `ctest --preset asan-ubsan --output-on-failure` | **14 / 14** | 4.08 s | 0 leaks, 0 UAF, 0 UB |
| `tsan` (ThreadSanitizer) | `ctest --preset tsan --output-on-failure` | **14 / 14** | 7.67 s | 0 data races |

### Test Inventory
1. `ProtocolFramingTest.EncodesAndDecodesSingleAndCoalescedFrames` — verifies 4-byte BE framing and multi-frame buffer parsing.
2. `ProtocolFramingTest.HandlesByteByByteFragmentation` — feeds 1 byte at a time across header and JSON body.
3. `ProtocolFramingTest.RejectsZeroLengthAndOversizedHeaderBeforeAllocation` — verifies `INVALID_HEADER` (`0`) and `FRAME_TOO_LARGE` (`65537`) pre-allocation rejection.
4. `ProtocolFramingTest.RejectsInvalidUtf8AndMalformedJson` — verifies overlong UTF-8, surrogate `U+D800`, and malformed JSON rejection.
5. `SecurityAndPolicyTest.UsernameNormalizationAndPasswordHashing` — canonical lowercase normalization, libsodium Argon2id hash/verify, 4 KiB chat cap.
6. `RateLimiterAndBackoffTest.TokenBucketRefillsAndBackoffWithinCap` — monotonic `steady_clock` token refill and jittered backoff cap.
7. `BoundedQueueTest.RejectsWhenFullAndUnblocksOnClose` — capacity enforcement and clean unblocking on shutdown.
8. `TempDbFixture.MigrationsAndUniqueCanonicalUsernames` — schema migration v2 and case-insensitive username uniqueness.
9. `TempDbFixture.IdempotencyAndMonotonicReceipts` — duplicate retry returning original `message_id`, `IDEMPOTENCY_CONFLICT` on mismatched payload, monotonic `STORED -> READ` preventing regression to `DELIVERED`.
10. `TempDbFixture.GroupMembershipPeriodsGatingAndLastOwnerRule` — last-owner rule, pre-join exclusion, post-removal `FORBIDDEN`, gap-period isolation on rejoin.
11. `IntegrationChatTest.FullRajRahulSnehaDemoWithServerRestartAndAssertions` — real TLS loopback sockets across Raj, Rahul, and Sneha: private isolation, unauthorized group rejection (`FORBIDDEN`), pre-join exclusion, Rahul disconnect, duplicate retry, transient broadcast isolation, full server shutdown/restart on same SQLite DB, persisted unread count, single-delivery replay, and live `READ` receipt.
12. `IntegrationSecurityTest.NegativeTlsAuthSpoofingAndStaleSessionTests` — rogue CA rejection, wrong hostname rejection, wrong password rejection, spoofed `from` field ignored, and repeated login (`SESSION_REPLACED`) preserving newer session against stale disconnect.
13. `ResilienceTest.SlowConsumerDisconnectedAndHealthyClientStaysResponsive` — unread raw TLS socket triggers `slow_reader_disconnects >= 1`, healthy client `PING` succeeds, slow client reconnects and recovers 100% of stored messages.
14. `ResilienceTest.IdleTimeoutAndReconnectDuringLiveTrafficNoDuplicates` — idle connection dropped after `idle_timeout_sec = 2`, live-traffic reconnect recovers all 30 unique messages with 0 duplicates.

---

## 2. Multi-Process Verification & Build Variants

- **POSIX Loopback Echo (`examples/posix_echo`):** Compiled standalone and verified with `echo_server` + 2 concurrent `echo_client` processes exchanging length-prefixed frames over `127.0.0.1`.
- **Headless CLI-Only Build (`cli-only` preset):** Configured and built cleanly with `CONNECTX_BUILD_GUI=OFF` (`cmake --preset cli-only && cmake --build --preset cli-only`).
- **Multi-Process CLI End-to-End Smoke Test:**
  - Command: `./scripts/demo_smoke.sh build/release`
  - Result: **PASSED** — generated fresh local CA/localhost certs, started `connectx_server`, registered Raj/Rahul/Sneha via `connectx_cli`, sent offline DM and created group `team`, restarted `connectx_server` against the same SQLite DB, verified Rahul received offline replay and Sneha received `FORBIDDEN` on `/history group team`.
- **Qt 6 Desktop Client (`connectx_gui`):**
  - Linked cleanly against `Qt6::Widgets` (`6.12.1`) in `default` and `release` presets.
  - Verified clean process launch under `QT_QPA_PLATFORM=offscreen` (`1s` alive check, exit cleanly on `SIGTERM`).

---

## 3. Explicit Verification Limits & Untested Environments

- **Interactive Multi-Window GUI Clicking:** Not manually clicked in an attached desktop window manager during this headless agent run; Qt networking/signal marshaling compiles cleanly and `ClientCore` backend is verified by the TLS integration suite.
- **Docker Container Build/Smoke Test:** `Dockerfile`, `compose.yaml`, and `.github/workflows/ci.yml` are implemented, but local Docker Desktop daemon was not running (`DOCKER_DAEMON_NOT_RUNNING`), so `docker build` / `docker compose` were not executed locally.
- **Linux GCC Execution:** Not executed locally on Linux; CI workflow targets `ubuntu-24.04` with `cli-only`, `asan-ubsan`, and `tsan`.
