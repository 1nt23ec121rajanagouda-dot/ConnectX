#include "echo_common.hpp"

#include <csignal>
#include <iostream>
#include <string>
#include <vector>

namespace {

using cx::examples::UniqueFd;
using cx::examples::recv_frame;
using cx::examples::send_frame;

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    if (argc < 3) {
        std::cerr << "Usage: " << argv[0] << " <port> <message1> [message2 ...]\n";
        return 1;
    }

    const std::uint16_t port = static_cast<std::uint16_t>(std::stoi(argv[1]));

    UniqueFd sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) {
        std::perror("socket");
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
        std::cerr << "inet_pton failed\n";
        return 1;
    }

    if (::connect(sock.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("connect");
        return 1;
    }

    for (int i = 2; i < argc; ++i) {
        const std::string msg = argv[i];
        std::string err;
        if (!send_frame(sock.get(), msg, err)) {
            std::cerr << "send_frame failed: " << err << '\n';
            return 1;
        }
        std::string reply;
        bool eof = false;
        if (!recv_frame(sock.get(), reply, eof, err)) {
            std::cerr << "recv_frame failed: " << (eof ? "EOF" : err) << '\n';
            return 1;
        }
        std::cout << reply << '\n';
    }

    return 0;
}
