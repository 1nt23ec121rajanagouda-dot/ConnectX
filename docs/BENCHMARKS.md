# ConnectX Local Loopback Benchmarks

## 1. Environment & Harness Configuration

- **Machine:** Apple Silicon (arm64), macOS 26.7.3, `ulimit -n` = 1,048,575
- **Build:** Release (`-O3 -DNDEBUG`, preset `release`), Apple Clang 21.0.0
- **Binary:** `./build/release/connectx_bench`
- **Transport:** Verified TLS 1.3 (`OpenSSL 4.1.0`, `localhost` ECDSA P-256 test cert) over IPv4 loopback (`127.0.0.1`)
- **Database:** SQLite 3.51.0 WAL mode (`PRAGMA synchronous = NORMAL`, `PRAGMA foreign_keys = ON`), 1 dedicated `DbExecutor` writer thread
- **Server Pools:** `io_threads = 4`, `auth_workers = 4`, Argon2id (`ops = 2`, `mem = 16 MiB`, pre-seeded accounts, verified live on login)
- **Workload:** 128-byte private messages (`SEND_PRIVATE`), active senders sending evenly to idle recipients, common `std::chrono::steady_clock` timestamp inside the harness measuring end-to-end send-to-recipient delivery latency across warm-up, timed steady-state, and drain windows.

---

## 2. Measured Results

Raw JSON outputs are stored in `benchmark_results/bench_{10,100,500,1000}.json` (git-ignored; reproducible anytime via the commands below).

| Concurrency (Total / Active / Idle) | Offered Rate (msg/s) | Committed (msg/s) | Unique Deliveries (msg/s) | p50 Latency | p95 Latency | p99 Latency | DB Avg Commit | Peak RSS (Harness + Server) | Errors / Missing / Dups |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **10** (2 active / 8 idle) | 199.93 | 199.93 | 199.93 | 0.78 ms | 1.22 ms | 4.41 ms | 0.336 ms | 27.7 MB | 0 / 0 / 0 |
| **100** (20 active / 80 idle) | 499.96 | 499.96 | 499.96 | 0.53 ms | 1.02 ms | 4.77 ms | 0.227 ms | 54.8 MB | 0 / 0 / 0 |
| **500** (50 active / 450 idle) | 999.95 | 999.95 | 999.95 | 0.29 ms | 3.26 ms | 5.52 ms | 0.127 ms | 171.8 MB | 0 / 0 / 0 |
| **1,000** (100 active / 900 idle) | 999.95 | 999.95 | 999.95 | 0.40 ms | **4.11 ms** | 5.87 ms | 0.165 ms | 324.4 MB | **0 / 0 / 0** |

### Stretch-Goal Assessment
- **Targets:** 1,000 concurrent connections + 1,000 messages/sec + p95 delivery latency < 50 ms on loopback.
- **Measured Outcome:** **All three stretch goals were achieved simultaneously** on local loopback (`1,000` TLS connections, `999.95` committed & delivered msg/s, `p95 = 4.11 ms`, `p99 = 5.87 ms`, `0` errors/missing/duplicates).

---

## 3. Observed Bottleneck & Optimization Case Study

During the initial `500`-connection benchmark run, `server_metrics.bytes_out` measured **465.1 MB** (`140,733` frames) despite only `5,161` messages being sent. Tracing `Server::broadcast_presence()` showed that sending the full `online_users` array inside every login `PRESENCE_EVENT` caused $O(N^2)$ frames totaling $O(N^3)$ bytes during connection ramp-up.

Switching `PRESENCE_EVENT` to a compact incremental delta (`username` + `online_count`, while keeping full `online_users` on `AUTH_OK` and `LIST_ONLINE`) reduced `500`-client outbound bytes from **465.1 MB -> 20.6 MB** (a **22.6x** reduction) and enabled the `1,000`-client run to finish setup in **17.2 s** (`12.8 ms` average Argon2id verify across 4 workers) with `70.6 MB` total outbound traffic.

### Remaining Limits of This Test
1. Loopback TCP has near-zero physical RTT (~0.05 ms) and no packet loss compared to WAN traffic.
2. Client and server shared the same host (`connectx_bench` process), so `peak_rss_mb` (324.4 MB) and CPU times (`1.58 s` user / `1.63 s` sys over the 5s window) reflect both sides combined.
3. Setup time (`17.2 s` for 1,000 logins) is intentionally dominated by Argon2id (`16 MiB`, `ops = 2`); concurrent login spikes beyond `auth_queue_capacity` trigger `SERVER_BUSY` by design.

---

## 4. Reproducible Commands

```bash
cmake --preset release && cmake --build --preset release -j

./build/release/connectx_bench --connections 10   --active-senders 2   --warmup-sec 1 --duration-sec 3 --drain-sec 1 --rate-per-sec 200  --json-out benchmark_results/bench_10.json
./build/release/connectx_bench --connections 100  --active-senders 20  --warmup-sec 1 --duration-sec 4 --drain-sec 1 --rate-per-sec 500  --json-out benchmark_results/bench_100.json
./build/release/connectx_bench --connections 500  --active-senders 50  --warmup-sec 1 --duration-sec 5 --drain-sec 1 --rate-per-sec 1000 --json-out benchmark_results/bench_500.json
./build/release/connectx_bench --connections 1000 --active-senders 100 --warmup-sec 2 --duration-sec 5 --drain-sec 2 --rate-per-sec 1000 --json-out benchmark_results/bench_1000.json
```
