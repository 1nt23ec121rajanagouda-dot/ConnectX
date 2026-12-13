#include "cx/client/client_core.hpp"
#include "cx/common/config.hpp"
#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"
#include "cx/server/server.hpp"

#include <algorithm>
#include <atomic>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/resource.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct BenchOptions {
    int connections = 100;
    int active_senders = 20;
    int warmup_sec = 2;
    int duration_sec = 5;
    int drain_sec = 2;
    int msg_bytes = 128;
    int rate_per_sec = 500;
    int io_threads = 4;
    int auth_workers = 4;
    std::string json_out;
};

void generate_temp_certs(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    EVP_PKEY* ca_key = EVP_EC_gen("P-256");
    X509* ca = X509_new();
    X509_set_version(ca, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(ca), 1);
    X509_gmtime_adj(X509_get_notBefore(ca), 0);
    X509_gmtime_adj(X509_get_notAfter(ca), 3600L * 24 * 30);
    X509_set_pubkey(ca, ca_key);
    X509_NAME* cname = X509_get_subject_name(ca);
    X509_NAME_add_entry_by_txt(cname, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("ConnectX Bench CA"), -1, -1, 0);
    X509_set_issuer_name(ca, cname);
    {
        X509V3_CTX ctx;
        X509V3_set_ctx_nodb(&ctx);
        X509V3_set_ctx(&ctx, ca, ca, nullptr, nullptr, 0);
        X509_EXTENSION* e = X509V3_EXT_conf_nid(nullptr, &ctx, NID_basic_constraints,
                                                const_cast<char*>("critical,CA:TRUE"));
        X509_add_ext(ca, e, -1);
        X509_EXTENSION_free(e);
    }
    X509_sign(ca, ca_key, EVP_sha256());

    FILE* fc = std::fopen((dir / "ca.crt").c_str(), "wb");
    PEM_write_X509(fc, ca);
    std::fclose(fc);

    EVP_PKEY* skey = EVP_EC_gen("P-256");
    X509* srv = X509_new();
    X509_set_version(srv, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(srv), 2);
    X509_gmtime_adj(X509_get_notBefore(srv), 0);
    X509_gmtime_adj(X509_get_notAfter(srv), 3600L * 24 * 30);
    X509_set_pubkey(srv, skey);
    X509_NAME* sname = X509_get_subject_name(srv);
    X509_NAME_add_entry_by_txt(sname, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(srv, cname);
    {
        X509V3_CTX ctx;
        X509V3_set_ctx_nodb(&ctx);
        X509V3_set_ctx(&ctx, ca, srv, nullptr, nullptr, 0);
        X509_EXTENSION* e1 = X509V3_EXT_conf_nid(nullptr, &ctx, NID_basic_constraints,
                                                 const_cast<char*>("CA:FALSE"));
        X509_EXTENSION* e2 = X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name,
                                                 const_cast<char*>("DNS:localhost,IP:127.0.0.1"));
        X509_add_ext(srv, e1, -1);
        X509_add_ext(srv, e2, -1);
        X509_EXTENSION_free(e1);
        X509_EXTENSION_free(e2);
    }
    X509_sign(srv, ca_key, EVP_sha256());

    FILE* fs = std::fopen((dir / "server.crt").c_str(), "wb");
    PEM_write_X509(fs, srv);
    std::fclose(fs);
    FILE* fk = std::fopen((dir / "server.key").c_str(), "wb");
    PEM_write_PrivateKey(fk, skey, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(fk);

    X509_free(srv);
    X509_free(ca);
    EVP_PKEY_free(skey);
    EVP_PKEY_free(ca_key);
}

double percentile(std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double idx = p * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(idx));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(idx));
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

}  // namespace

int main(int argc, char* argv[]) {
    BenchOptions opt;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need = [&](const char* f) {
            if (i + 1 >= argc) {
                std::cerr << "Missing arg for " << f << '\n';
                std::exit(2);
            }
            return std::string(argv[++i]);
        };
        if (arg == "--connections") opt.connections = std::stoi(need("--connections"));
        else if (arg == "--active-senders") opt.active_senders = std::stoi(need("--active-senders"));
        else if (arg == "--warmup-sec") opt.warmup_sec = std::stoi(need("--warmup-sec"));
        else if (arg == "--duration-sec") opt.duration_sec = std::stoi(need("--duration-sec"));
        else if (arg == "--drain-sec") opt.drain_sec = std::stoi(need("--drain-sec"));
        else if (arg == "--msg-bytes") opt.msg_bytes = std::stoi(need("--msg-bytes"));
        else if (arg == "--rate-per-sec") opt.rate_per_sec = std::stoi(need("--rate-per-sec"));
        else if (arg == "--io-threads") opt.io_threads = std::stoi(need("--io-threads"));
        else if (arg == "--auth-workers") opt.auth_workers = std::stoi(need("--auth-workers"));
        else if (arg == "--json-out") opt.json_out = need("--json-out");
    }
    if (opt.connections < 2) opt.connections = 2;
    if (opt.active_senders >= opt.connections) opt.active_senders = opt.connections / 2;
    if (opt.active_senders < 1) opt.active_senders = 1;

    const auto temp_dir =
        std::filesystem::temp_directory_path() / ("cx_bench_" + std::to_string(::getpid()));
    generate_temp_certs(temp_dir);

    cx::common::ServerConfig scfg;
    scfg.bind_host = "127.0.0.1";
    scfg.port = 0;
    scfg.io_threads = static_cast<std::size_t>(opt.io_threads);
    scfg.auth_workers = static_cast<std::size_t>(opt.auth_workers);
    scfg.auth_queue_capacity = static_cast<std::size_t>(std::max(1024, opt.connections * 2));
    scfg.db_path = (temp_dir / "bench.db").string();
    scfg.tls_cert_file = (temp_dir / "server.crt").string();
    scfg.tls_key_file = (temp_dir / "server.key").string();
    scfg.idle_timeout_sec = 300;
    scfg.login_rate_burst = 10000.0;
    scfg.login_rate_per_sec = 10000.0;
    scfg.message_rate_burst = 100000.0;
    scfg.message_rate_per_sec = 100000.0;
    scfg.max_pending_out_frames = 2048;
    scfg.max_pending_out_bytes = 8 * 1024 * 1024;
    scfg.log_level = "error";

    // Pre-seed benchmark accounts directly into SQLite before benchmark timer so login phase is fast
    // and deterministic (uses real Argon2id hash verified on login).
    {
        cx::security::init_crypto();
        cx::db::Store prestore;
        std::string derr;
        if (!prestore.open_and_migrate(scfg.db_path, 5000, derr)) {
            std::cerr << "Preseed DB failed: " << derr << '\n';
            return 1;
        }
        const std::string shared_hash =
            cx::security::hash_password("BenchPass123", 2, 16 * 1024 * 1024);
        const std::int64_t now_ms = cx::common::now_utc_ms();
        for (int i = 0; i < opt.connections; ++i) {
            cx::db::UserRecord u;
            prestore.create_user(
                "user_" + std::to_string(i), "user_" + std::to_string(i), shared_hash, now_ms, u);
        }
        prestore.close();
    }

    cx::server::Server server(scfg);
    std::string serr;
    if (!server.start(serr)) {
        std::cerr << "Server start failed: " << serr << '\n';
        return 1;
    }

    // Shared client I/O pool (4 threads can drive 1,000+ TLS clients efficiently)
    boost::asio::io_context client_io(4);
    auto work_guard = boost::asio::make_work_guard(client_io);
    std::vector<std::thread> client_threads;
    for (int t = 0; t < 4; ++t) {
        client_threads.emplace_back([&] { client_io.run(); });
    }

    cx::common::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = server.bound_port();
    ccfg.ca_cert_file = (temp_dir / "ca.crt").string();
    ccfg.server_hostname = "localhost";
    ccfg.auto_reconnect = false;
    ccfg.heartbeat_interval_sec = 60;

    std::mutex track_mu;
    std::unordered_map<std::string, std::int64_t> send_times_ns;
    std::unordered_set<std::int64_t> committed_msg_ids;
    std::unordered_set<std::int64_t> delivered_msg_ids;
    std::vector<double> latencies_ms;
    std::atomic<std::uint64_t> errors{0};
    std::atomic<std::uint64_t> duplicate_deliveries{0};
    std::atomic<bool> measure_window{false};

    std::vector<std::shared_ptr<cx::client::ClientCore>> clients;
    clients.reserve(static_cast<std::size_t>(opt.connections));

    const auto setup_start = std::chrono::steady_clock::now();
    for (int i = 0; i < opt.connections; ++i) {
        auto c = std::make_shared<cx::client::ClientCore>(ccfg, client_io);
        cx::client::ClientCallbacks cbs;
        cbs.on_chat_message = [&](const nlohmann::json& j) {
            if (!measure_window.load(std::memory_order_relaxed)) return;
            const auto recv_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
            const std::string cid = j.value("client_message_id", "");
            if (cid.rfind("meas-", 0) != 0) return;

            const std::int64_t mid = j.value("message_id", std::int64_t{0});
            std::lock_guard<std::mutex> lock(track_mu);
            if (!delivered_msg_ids.insert(mid).second) {
                duplicate_deliveries.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            auto it = send_times_ns.find(cid);
            if (it != send_times_ns.end()) {
                latencies_ms.push_back(static_cast<double>(recv_ns - it->second) / 1e6);
            }
        };
        c->set_callbacks(std::move(cbs));
        clients.push_back(std::move(c));
    }

    // Connect & login in bounded waves so Argon2id auth workers don't get flooded
    for (int i = 0; i < opt.connections; ++i) {
        std::string cerr;
        if (!clients[i]->connect_sync(10000, cerr)) {
            errors.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        auto resp = clients[i]->request_sync(
            {{"type", "LOGIN"}, {"username", "user_" + std::to_string(i)}, {"password", "BenchPass123"}},
            15000);
        if (!resp.ok) {
            errors.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const double setup_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - setup_start).count();

    const std::string pad_body(static_cast<std::size_t>(std::max(16, opt.msg_bytes)), 'M');
    const int idle_conns = opt.connections - opt.active_senders;

    auto send_one = [&](int sender_idx, const std::string& cid_prefix, bool track) {
        const int target_idx = opt.active_senders + (sender_idx % idle_conns);
        const std::string cid = cid_prefix + "-" + std::to_string(sender_idx) + "-" +
                                std::to_string(cx::common::steady_now_us());
        const auto send_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
        if (track) {
            std::lock_guard<std::mutex> lock(track_mu);
            send_times_ns[cid] = send_ns;
        }
        clients[sender_idx]->send_private(
            "user_" + std::to_string(target_idx), pad_body, cid,
            [&, track](const cx::client::RpcResponse& r) {
                if (!r.ok) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (track) {
                    std::lock_guard<std::mutex> lock(track_mu);
                    committed_msg_ids.insert(r.payload["message_id"].get<std::int64_t>());
                }
            });
    };

    // Warm-up phase
    {
        const auto w_end = std::chrono::steady_clock::now() + std::chrono::seconds(opt.warmup_sec);
        int idx = 0;
        while (std::chrono::steady_clock::now() < w_end) {
            send_one(idx % opt.active_senders, "warm", false);
            ++idx;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // Timed steady-state phase
    measure_window.store(true);
    rusage ru_start{};
    getrusage(RUSAGE_SELF, &ru_start);

    const auto run_start = std::chrono::steady_clock::now();
    const auto run_end = run_start + std::chrono::seconds(opt.duration_sec);
    std::uint64_t offered_count = 0;
    const double interval_ns = 1e9 / static_cast<double>(std::max(1, opt.rate_per_sec));
    auto next_tick = run_start;

    while (std::chrono::steady_clock::now() < run_end) {
        send_one(static_cast<int>(offered_count % static_cast<std::uint64_t>(opt.active_senders)),
                 "meas", true);
        ++offered_count;
        next_tick += std::chrono::nanoseconds(static_cast<std::int64_t>(interval_ns));
        std::this_thread::sleep_until(next_tick);
    }
    const double actual_duration_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - run_start).count();

    // Drain period
    std::this_thread::sleep_for(std::chrono::seconds(opt.drain_sec));
    measure_window.store(false);

    rusage ru_end{};
    getrusage(RUSAGE_SELF, &ru_end);

    const double user_cpu_s =
        (ru_end.ru_utime.tv_sec - ru_start.ru_utime.tv_sec) +
        (ru_end.ru_utime.tv_usec - ru_start.ru_utime.tv_usec) / 1e6;
    const double sys_cpu_s =
        (ru_end.ru_stime.tv_sec - ru_start.ru_stime.tv_sec) +
        (ru_end.ru_stime.tv_usec - ru_start.ru_stime.tv_usec) / 1e6;
#ifdef __APPLE__
    const double peak_rss_mb = static_cast<double>(ru_end.ru_maxrss) / (1024.0 * 1024.0);
#else
    const double peak_rss_mb = static_cast<double>(ru_end.ru_maxrss) / 1024.0;
#endif

    std::size_t committed_cnt = 0;
    std::size_t delivered_cnt = 0;
    std::size_t missing_cnt = 0;
    double p50 = 0.0, p95 = 0.0, p99 = 0.0;
    {
        std::lock_guard<std::mutex> lock(track_mu);
        committed_cnt = committed_msg_ids.size();
        delivered_cnt = delivered_msg_ids.size();
        for (const auto id : committed_msg_ids) {
            if (!delivered_msg_ids.count(id)) ++missing_cnt;
        }
        std::sort(latencies_ms.begin(), latencies_ms.end());
        p50 = percentile(latencies_ms, 0.50);
        p95 = percentile(latencies_ms, 0.95);
        p99 = percentile(latencies_ms, 0.99);
    }

    const nlohmann::json summary{
        {"connections", opt.connections},
        {"active_senders", opt.active_senders},
        {"idle_connections", idle_conns},
        {"msg_bytes", opt.msg_bytes},
        {"setup_sec", setup_sec},
        {"duration_sec", actual_duration_sec},
        {"offered_count", offered_count},
        {"offered_rate_msg_s", static_cast<double>(offered_count) / actual_duration_sec},
        {"committed_count", committed_cnt},
        {"committed_msg_s", static_cast<double>(committed_cnt) / actual_duration_sec},
        {"unique_deliveries", delivered_cnt},
        {"unique_deliveries_s", static_cast<double>(delivered_cnt) / actual_duration_sec},
        {"p50_latency_ms", p50},
        {"p95_latency_ms", p95},
        {"p99_latency_ms", p99},
        {"cpu_user_sec", user_cpu_s},
        {"cpu_sys_sec", sys_cpu_s},
        {"peak_rss_mb", peak_rss_mb},
        {"errors", errors.load()},
        {"missing_ids", missing_cnt},
        {"duplicate_deliveries", duplicate_deliveries.load()},
        {"server_metrics", server.metrics()->snapshot()},
    };

    std::cout << summary.dump(2) << '\n';
    if (!opt.json_out.empty()) {
        std::filesystem::create_directories(std::filesystem::path(opt.json_out).parent_path());
        std::ofstream f(opt.json_out);
        f << summary.dump(2) << '\n';
    }

    for (auto& c : clients) c->disconnect();
    work_guard.reset();
    client_io.stop();
    for (auto& t : client_threads) {
        if (t.joinable()) t.join();
    }
    server.stop();
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    return (errors.load() == 0 && missing_cnt == 0 && duplicate_deliveries.load() == 0) ? 0 : 1;
}
