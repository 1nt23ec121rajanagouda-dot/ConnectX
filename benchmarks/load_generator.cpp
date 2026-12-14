#include "bench_tracker.hpp"

#include "cx/client/client_core.hpp"
#include "cx/common/config.hpp"
#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"
#include "cx/server/server.hpp"

#include <atomic>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mach/mach.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void print_help(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "  --connections <N>       Total TLS connections [2..100000] (default 100)\n"
        << "  --active-senders <N>    Active sender connections [1..connections-1] (default 20)\n"
        << "  --warmup-sec <N>        Warm-up duration seconds [0..3600] (default 2)\n"
        << "  --duration-sec <N>      Timed measurement window seconds [1..86400] (default 5)\n"
        << "  --drain-sec <N>         Post-window drain period seconds [0..3600] (default 2)\n"
        << "  --msg-bytes <N>         Message payload bytes [16..4096] (default 128)\n"
        << "  --rate-per-sec <N>      Target offered rate msg/s [1..1000000] (default 500)\n"
        << "  --io-threads <N>        Server Boost.Asio I/O threads [1..128] (default 4)\n"
        << "  --auth-workers <N>      Server Argon2id worker threads [1..128] (default 4)\n"
        << "  --external-server       Spawn connectx_server child process to isolate server RSS\n"
        << "  --server-bin <path>     Path to connectx_server binary (implies --external-server)\n"
        << "  --json-out <path>       Write full JSON results to path (written even on failure)\n"
        << "  --help, -h              Show this help\n";
}

double current_rss_mb() {
#ifdef __APPLE__
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(),
                  MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info),
                  &count) == KERN_SUCCESS) {
        return static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
    }
#endif
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
}

double peak_rss_mb() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    return static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
    return static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
}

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

}  // namespace

int main(int argc, char* argv[]) {
    cx::bench::BenchOptions opt;
    std::string parse_err;
    bool show_help = false;
    if (!cx::bench::parse_bench_args(argc, argv, opt, parse_err, show_help)) {
        std::cerr << "Argument error: " << parse_err << '\n';
        print_help(argv[0]);
        return 2;
    }
    if (show_help) {
        print_help(argv[0]);
        return 0;
    }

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

    // Pre-seed benchmark accounts directly into SQLite before benchmark timer.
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

    const double rss_before_server_mb = current_rss_mb();

    std::unique_ptr<cx::server::Server> inproc_server;
    pid_t ext_srv_pid = -1;
    std::uint16_t server_port = 0;

    if (opt.external_server) {
        std::string srv_bin = opt.server_bin;
        if (srv_bin.empty()) {
            srv_bin = (std::filesystem::path(argv[0]).parent_path() / "connectx_server").string();
        }
        const std::string cfg_path = (temp_dir / "server_cfg.json").string();
        const std::string log_path = (temp_dir / "server.out").string();
        {
            std::ofstream cf(cfg_path);
            cf << nlohmann::json{
                {"bind_host", scfg.bind_host},
                {"port", 0},
                {"io_threads", scfg.io_threads},
                {"auth_workers", scfg.auth_workers},
                {"auth_queue_capacity", scfg.auth_queue_capacity},
                {"db_path", scfg.db_path},
                {"tls_cert_file", scfg.tls_cert_file},
                {"tls_key_file", scfg.tls_key_file},
                {"idle_timeout_sec", scfg.idle_timeout_sec},
                {"login_rate_burst", scfg.login_rate_burst},
                {"login_rate_per_sec", scfg.login_rate_per_sec},
                {"message_rate_burst", scfg.message_rate_burst},
                {"message_rate_per_sec", scfg.message_rate_per_sec},
                {"max_pending_out_frames", scfg.max_pending_out_frames},
                {"max_pending_out_bytes", scfg.max_pending_out_bytes},
                {"log_level", "error"},
            }.dump(2);
        }
        ext_srv_pid = ::fork();
        if (ext_srv_pid == 0) {
            FILE* lf = std::freopen(log_path.c_str(), "w", stdout);
            (void)lf;
            ::execl(srv_bin.c_str(), srv_bin.c_str(), "--config", cfg_path.c_str(), nullptr);
            _exit(127);
        }
        for (int i = 0; i < 100; ++i) {
            std::ifstream lf(log_path);
            std::string line;
            while (std::getline(lf, line)) {
                const auto pos = line.find("CONNECTX_SERVER_LISTENING 127.0.0.1:");
                if (pos != std::string::npos) {
                    server_port = static_cast<std::uint16_t>(
                        std::stoi(line.substr(pos + std::string("CONNECTX_SERVER_LISTENING 127.0.0.1:").size())));
                    break;
                }
            }
            if (server_port > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (server_port == 0) {
            std::cerr << "External connectx_server failed to start\n";
            if (ext_srv_pid > 0) {
                ::kill(ext_srv_pid, SIGTERM);
                ::waitpid(ext_srv_pid, nullptr, 0);
            }
            return 1;
        }
    } else {
        inproc_server = std::make_unique<cx::server::Server>(scfg);
        std::string serr;
        if (!inproc_server->start(serr)) {
            std::cerr << "Server start failed: " << serr << '\n';
            return 1;
        }
        server_port = inproc_server->bound_port();
    }

    const double rss_after_server_mb = current_rss_mb();

    boost::asio::io_context client_io(4);
    auto work_guard = boost::asio::make_work_guard(client_io);
    std::vector<std::thread> client_threads;
    for (int t = 0; t < 4; ++t) {
        client_threads.emplace_back([&] { client_io.run(); });
    }

    cx::common::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = server_port;
    ccfg.ca_cert_file = (temp_dir / "ca.crt").string();
    ccfg.server_hostname = "localhost";
    ccfg.auto_reconnect = false;
    ccfg.heartbeat_interval_sec = 60;

    cx::bench::BenchTracker tracker(
        opt.duration_sec, static_cast<std::size_t>(opt.rate_per_sec) * opt.duration_sec);
    tracker.set_phase(cx::bench::BenchPhase::Setup);

    std::vector<std::shared_ptr<cx::client::ClientCore>> clients;
    clients.reserve(static_cast<std::size_t>(opt.connections));

    const auto setup_start = std::chrono::steady_clock::now();
    std::uint64_t setup_errors = 0;
    for (int i = 0; i < opt.connections; ++i) {
        auto c = std::make_shared<cx::client::ClientCore>(ccfg, client_io);
        cx::client::ClientCallbacks cbs;
        cbs.on_chat_message = [&, idx = i](const nlohmann::json& j) {
            const auto recv_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
            tracker.on_delivery(idx, j, recv_ns, false);
        };
        cbs.on_duplicate_chat_message = [&, idx = i](const nlohmann::json& j) {
            const auto recv_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
            tracker.on_delivery(idx, j, recv_ns, true);
        };
        cbs.on_receipt_update = [&](const nlohmann::json& r) { tracker.on_receipt_update(r); };
        c->set_callbacks(std::move(cbs));
        clients.push_back(std::move(c));
    }

    for (int i = 0; i < opt.connections; ++i) {
        std::string cerr;
        if (!clients[i]->connect_sync(10000, cerr)) {
            ++setup_errors;
            tracker.record_setup_error("CONNECT_FAILED", true);
            continue;
        }
        auto resp = clients[i]->request_sync(
            {{"type", "LOGIN"}, {"username", "user_" + std::to_string(i)}, {"password", "BenchPass123"}},
            15000);
        if (!resp.ok) {
            ++setup_errors;
            tracker.record_setup_error(resp.code, resp.transport_error);
        }
    }
    const double setup_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - setup_start).count();
    const double rss_after_clients_mb = current_rss_mb();

    const std::string pad_body(static_cast<std::size_t>(opt.msg_bytes), 'M');
    const int idle_conns = opt.connections - opt.active_senders;
    std::atomic<std::uint64_t> warm_seq{0};

    // Warm-up phase (kept strictly isolated from measured counters)
    if (opt.warmup_sec > 0) {
        tracker.set_phase(cx::bench::BenchPhase::Warmup);
        const auto w_end = std::chrono::steady_clock::now() + std::chrono::seconds(opt.warmup_sec);
        int idx = 0;
        while (std::chrono::steady_clock::now() < w_end) {
            const int s_idx = idx % opt.active_senders;
            const int t_idx = opt.active_senders + (s_idx % idle_conns);
            const std::string cid = "warm-" + std::to_string(warm_seq.fetch_add(1, std::memory_order_relaxed));
            tracker.record_warmup_offered();
            clients[s_idx]->send_private(
                "user_" + std::to_string(t_idx), pad_body, cid,
                [&](const cx::client::RpcResponse& r) { tracker.on_warmup_ack(r); });
            ++idx;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // Timed steady-state phase
    tracker.set_phase(cx::bench::BenchPhase::TimedWindow);
    rusage ru_start{};
    getrusage(RUSAGE_SELF, &ru_start);

    const auto run_start = std::chrono::steady_clock::now();
    const auto run_end = run_start + std::chrono::seconds(opt.duration_sec);
    std::uint64_t offered_count = 0;
    const double interval_ns = 1e9 / static_cast<double>(opt.rate_per_sec);
    auto next_tick = run_start;

    while (std::chrono::steady_clock::now() < run_end) {
        const auto sched_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(next_tick.time_since_epoch())
                .count();
        const auto now_tp = std::chrono::steady_clock::now();
        const auto sent_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now_tp.time_since_epoch()).count();
        const int sec_bucket = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(now_tp - run_start).count());
        const int s_idx = static_cast<int>(offered_count % static_cast<std::uint64_t>(opt.active_senders));
        const int t_idx = opt.active_senders + (s_idx % idle_conns);

        const std::uint64_t aid = tracker.register_attempt(
            s_idx,
            t_idx,
            "user_" + std::to_string(s_idx),
            "user_" + std::to_string(t_idx),
            sec_bucket,
            sched_ns,
            sent_ns);
        const std::string cid = "meas-" + std::to_string(aid);

        clients[s_idx]->send_private(
            "user_" + std::to_string(t_idx),
            pad_body,
            cid,
            [&, aid](const cx::client::RpcResponse& r) {
                const auto ack_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                tracker.on_ack(aid, r, ack_ns);
            });

        ++offered_count;
        next_tick += std::chrono::nanoseconds(static_cast<std::int64_t>(interval_ns));
        std::this_thread::sleep_until(next_tick);
    }

    const double actual_duration_sec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - run_start).count();
    tracker.snapshot_at_deadline();

    // Drain phase
    tracker.set_phase(cx::bench::BenchPhase::Drain);
    if (opt.drain_sec > 0) {
        std::this_thread::sleep_for(std::chrono::seconds(opt.drain_sec));
    }
    const auto sum = tracker.finalize();

    rusage ru_end{};
    getrusage(RUSAGE_SELF, &ru_end);

    const double user_cpu_s =
        (ru_end.ru_utime.tv_sec - ru_start.ru_utime.tv_sec) +
        (ru_end.ru_utime.tv_usec - ru_start.ru_utime.tv_usec) / 1e6;
    const double sys_cpu_s =
        (ru_end.ru_stime.tv_sec - ru_start.ru_stime.tv_sec) +
        (ru_end.ru_stime.tv_usec - ru_start.ru_stime.tv_usec) / 1e6;
    const double proc_peak_rss = peak_rss_mb();

    nlohmann::json srv_metrics_json = nlohmann::json::object();
    nlohmann::json server_only_rss_mb = nullptr;
    if (inproc_server) {
        srv_metrics_json = inproc_server->metrics()->snapshot();
    } else if (!clients.empty()) {
        auto mresp = clients[0]->request_sync({{"type", "METRICS"}}, 5000);
        if (mresp.ok && mresp.payload.contains("metrics")) {
            srv_metrics_json = mresp.payload["metrics"];
        }
#ifdef __APPLE__
        if (ext_srv_pid > 0) {
            std::string cmd = "ps -o rss= -p " + std::to_string(ext_srv_pid);
            FILE* pp = ::popen(cmd.c_str(), "r");
            if (pp) {
                long kb = 0;
                if (std::fscanf(pp, "%ld", &kb) == 1 && kb > 0) {
                    server_only_rss_mb = static_cast<double>(kb) / 1024.0;
                }
                ::pclose(pp);
            }
        }
#endif
    }

    const bool passed = (setup_errors == 0) && sum.passed;

    const nlohmann::json report{
        {"passed", passed},
        {"server_mode", opt.external_server ? "external_process" : "in_process"},
        {"connections", opt.connections},
        {"active_senders", opt.active_senders},
        {"idle_connections", idle_conns},
        {"msg_bytes", opt.msg_bytes},
        {"target_rate_msg_s", opt.rate_per_sec},
        {"warmup_sec", opt.warmup_sec},
        {"duration_sec_requested", opt.duration_sec},
        {"drain_sec", opt.drain_sec},
        {"setup_sec", setup_sec},
        {"setup_errors", setup_errors},
        {"duration_sec", actual_duration_sec},
        {"offered_count", sum.offered_count},
        {"offered_rate_msg_s", static_cast<double>(sum.offered_count) / actual_duration_sec},
        {"committed_count", sum.committed_count},
        {"committed_msg_s", static_cast<double>(sum.committed_count) / actual_duration_sec},
        {"unique_deliveries", sum.unique_deliveries},
        {"unique_deliveries_s", static_cast<double>(sum.unique_deliveries) / actual_duration_sec},
        {"timed_window_acked_ok", sum.timed_window_acked_ok},
        {"timed_window_delivered", sum.timed_window_delivered},
        {"timed_window_delivered_rate_s",
         static_cast<double>(sum.timed_window_delivered) / actual_duration_sec},
        {"drain_additional_acks", sum.drain_additional_acks},
        {"drain_additional_deliveries", sum.drain_additional_deliveries},
        {"pending_acks_at_deadline", sum.pending_acks_at_deadline},
        {"pending_deliveries_at_deadline", sum.pending_deliveries_at_deadline},
        {"pending_acks_after_drain", sum.pending_acks_after_drain},
        {"unacknowledged_requests", sum.unacknowledged_requests},
        {"missing_ids", sum.missing_deliveries_after_drain},
        {"wrong_recipients", sum.wrong_recipients},
        {"unexpected_messages", sum.unexpected_messages},
        {"duplicates_before_dedup", sum.duplicates_before_dedup},
        {"duplicate_deliveries", sum.duplicates_after_dedup},
        {"receipts_confirmed", sum.receipts_confirmed},
        {"outstanding_receipts", sum.outstanding_receipts},
        {"errors", sum.errors + setup_errors},
        {"error_breakdown", sum.error_breakdown},
        {"p50_latency_ms", sum.p50_latency_ms},
        {"p95_latency_ms", sum.p95_latency_ms},
        {"p99_latency_ms", sum.p99_latency_ms},
        {"scheduling_lateness_p50_ms", sum.sched_lateness_p50_ms},
        {"scheduling_lateness_p95_ms", sum.sched_lateness_p95_ms},
        {"scheduling_lateness_max_ms", sum.sched_lateness_max_ms},
        {"per_second", sum.per_second},
        {"warmup_stats",
         {{"offered", sum.warmup_offered},
          {"acked_ok", sum.warmup_acked_ok},
          {"delivered", sum.warmup_delivered},
          {"errors", sum.warmup_errors}}},
        {"post_cutoff",
         {{"acks", sum.post_cutoff_acks},
          {"deliveries", sum.post_cutoff_deliveries},
          {"receipts", sum.post_cutoff_receipts}}},
        {"cpu_user_sec", user_cpu_s},
        {"cpu_sys_sec", sys_cpu_s},
        {"peak_rss_mb", proc_peak_rss},
        {"memory",
         {{"process_peak_rss_mb", proc_peak_rss},
          {"rss_before_server_mb", rss_before_server_mb},
          {"rss_after_server_mb", rss_after_server_mb},
          {"rss_after_clients_mb", rss_after_clients_mb},
          {"server_only_rss_mb", server_only_rss_mb}}},
        {"server_metrics", srv_metrics_json},
    };

    std::cout << report.dump(2) << '\n';
    if (!opt.json_out.empty()) {
        const auto parent = std::filesystem::path(opt.json_out).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent);
        }
        std::ofstream f(opt.json_out);
        f << report.dump(2) << '\n';
    }

    for (auto& c : clients) c->disconnect();
    work_guard.reset();
    client_io.stop();
    for (auto& t : client_threads) {
        if (t.joinable()) t.join();
    }
    if (inproc_server) {
        inproc_server->stop();
    } else if (ext_srv_pid > 0) {
        ::kill(ext_srv_pid, SIGTERM);
        ::waitpid(ext_srv_pid, nullptr, 0);
    }
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);
    return passed ? 0 : 1;
}
