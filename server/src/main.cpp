#include "cx/common/config.hpp"
#include "cx/server/server.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <csignal>
#include <iostream>
#include <string>

namespace {
void print_usage(const char* argv0) {
    std::cout << "Usage: " << argv0 << " [options]\n"
              << "  --config <path>          Path to server JSON config\n"
              << "  --host <ip>              Bind host (default 127.0.0.1)\n"
              << "  --port <port>            Bind port (default 8443, 0 = ephemeral)\n"
              << "  --db <path>              SQLite DB path\n"
              << "  --cert <path>            TLS certificate chain file\n"
              << "  --key <path>             TLS private key file\n"
              << "  --io-threads <n>         Number of Boost.Asio I/O threads\n"
              << "  --auth-workers <n>       Number of Argon2id auth workers\n"
              << "  --help                   Show this help\n";
}
}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    cx::common::ServerConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << '\n';
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--config") {
            std::string err;
            if (!cx::common::ServerConfig::load_from_file(need_val("--config"), cfg, err)) {
                std::cerr << err << '\n';
                return 1;
            }
        } else if (arg == "--host") {
            cfg.bind_host = need_val("--host");
        } else if (arg == "--port") {
            cfg.port = static_cast<std::uint16_t>(std::stoi(need_val("--port")));
        } else if (arg == "--db") {
            cfg.db_path = need_val("--db");
        } else if (arg == "--cert") {
            cfg.tls_cert_file = need_val("--cert");
        } else if (arg == "--key") {
            cfg.tls_key_file = need_val("--key");
        } else if (arg == "--io-threads") {
            cfg.io_threads = static_cast<std::size_t>(std::stoul(need_val("--io-threads")));
        } else if (arg == "--auth-workers") {
            cfg.auth_workers = static_cast<std::size_t>(std::stoul(need_val("--auth-workers")));
        } else {
            std::cerr << "Unknown argument: " << arg << '\n';
            return 2;
        }
    }

    cx::server::Server srv(cfg);
    std::string err;
    if (!srv.start(err)) {
        std::cerr << "Failed to start ConnectX server: " << err << '\n';
        return 1;
    }

    std::cout << "CONNECTX_SERVER_LISTENING " << cfg.bind_host << ":" << srv.bound_port()
              << std::endl;

    boost::asio::io_context sig_ctx;
    boost::asio::signal_set signals(sig_ctx, SIGINT, SIGTERM);
    signals.async_wait([&](const boost::system::error_code&, int sig) {
        std::cout << "\nReceived signal " << sig << ", shutting down ConnectX server cleanly...\n";
        srv.stop();
    });
    sig_ctx.run();
    srv.stop();
    return 0;
}
