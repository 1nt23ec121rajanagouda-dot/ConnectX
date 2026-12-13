#include "echo_common.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using cx::examples::UniqueFd;
using cx::examples::recv_frame;
using cx::examples::send_frame;

std::atomic<bool> g_stop{false};

void handle_signal(int) {
    g_stop.store(true);
}

void handle_client(UniqueFd client_fd, std::uint64_t conn_id) {
    std::string payload;
    bool eof = false;
    std::string err;

    while (!g_stop.load()) {
        if (!recv_frame(client_fd.get(), payload, eof, err)) {
            if (!eof) {
                std::cerr << "[echo_server] conn=" << conn_id << " error: " << err << '\n';
            }
            break;
        }
        if (payload == "__SHUTDOWN__") {
            g_stop.store(true);
            std::string ack = "echo:BYE";
            (void)send_frame(client_fd.get(), ack, err);
            break;
        }
        const std::string reply = "echo:" + payload;
        if (!send_frame(client_fd.get(), reply, err)) {
            std::cerr << "[echo_server] conn=" << conn_id << " send error: " << err << '\n';
            break;
        }
    }
    std::cout << "[echo_server] conn=" << conn_id << " closed\n";
}

}  // namespace

/*
 * Teaching Example: POSIX Loopback TCP Echo Server (Thread-Per-Client)
 *
 * Demonstrates the core BSD socket lifecycle:
 *   socket() -> setsockopt(SO_REUSEADDR) -> bind() -> listen() -> accept() -> recv()/send() -> close()
 *
 * Limitations of the thread-per-client model (and why ConnectX uses Boost.Asio):
 *   1. Stack memory: each OS thread reserves ~1-8 MiB of virtual stack space (10,000 clients = GBs).
 *   2. Context switches: scheduler thrashing when thousands of threads wake/sleep.
 *   3. Blocking I/O shutdown: a thread blocked in recv() cannot be cleanly multiplexed with timers or
 *      control events without poll/select/shutdown tricks.
 *   4. Backpressure: a slow client thread holds memory and blocks arbitrarily without a bounded queue.
 */
int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::uint16_t port = 0;
    int max_connections = 0;  // 0 = unlimited until signal or __SHUTDOWN__
    if (argc >= 2) {
        port = static_cast<std::uint16_t>(std::stoi(argv[1]));
    }
    if (argc >= 3) {
        max_connections = std::stoi(argv[2]);
    }

    UniqueFd listen_fd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!listen_fd.valid()) {
        std::perror("socket");
        return 1;
    }

    int opt = 1;
    if (::setsockopt(listen_fd.get(), SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        std::perror("setsockopt(SO_REUSEADDR)");
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 127.0.0.1 only
    addr.sin_port = htons(port);

    if (::bind(listen_fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        return 1;
    }

    sockaddr_in bound{};
    socklen_t bound_len = sizeof(bound);
    if (::getsockname(listen_fd.get(), reinterpret_cast<sockaddr*>(&bound), &bound_len) < 0) {
        std::perror("getsockname");
        return 1;
    }
    const std::uint16_t actual_port = ntohs(bound.sin_port);

    if (::listen(listen_fd.get(), 16) < 0) {
        std::perror("listen");
        return 1;
    }

    std::cout << "LISTENING 127.0.0.1:" << actual_port << std::endl;

    // Set a short accept timeout using SO_RCVTIMEO or poll so SIGINT/SIGTERM wakes accept cleanly.
    timeval tv{0, 200000};
    ::setsockopt(listen_fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    std::vector<std::thread> workers;
    std::uint64_t next_conn_id = 1;

    while (!g_stop.load()) {
        if (max_connections > 0 && static_cast<int>(workers.size()) >= max_connections) {
            break;
        }
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int raw_client = ::accept(listen_fd.get(), reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (raw_client < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                continue;
            }
            std::perror("accept");
            break;
        }
        UniqueFd client_fd(raw_client);
        const std::uint64_t conn_id = next_conn_id++;
        std::cout << "[echo_server] accepted conn=" << conn_id << std::endl;
        workers.emplace_back(handle_client, std::move(client_fd), conn_id);
    }

    for (auto& t : workers) {
        if (t.joinable()) {
            t.join();
        }
    }
    return 0;
}
