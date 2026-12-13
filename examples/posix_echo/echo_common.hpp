#pragma once

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace cx::examples {

constexpr std::uint32_t kMaxEchoFrameBytes = 64 * 1024;

// RAII wrapper for a POSIX file descriptor.
// Guarantees close() runs on scope exit, early return, or exception unwind.
class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}

    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    int release() noexcept {
        int tmp = fd_;
        fd_ = -1;
        return tmp;
    }

    void reset(int new_fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = new_fd;
    }

private:
    int fd_ = -1;
};

// Writes all `len` bytes over a stream socket despite partial send() returns or EINTR.
inline bool send_all(int fd, const void* data, std::size_t len, std::string& err) {
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t total = 0;
    while (total < len) {
        const ssize_t n = ::send(fd, ptr + total, len - total, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err = std::string("send failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            err = "send returned 0";
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    return true;
}

// Reads exactly `len` bytes despite TCP segmentation / partial recv() returns.
// Sets `eof = true` when the peer cleanly closes before any byte of this read arrives.
inline bool recv_exact(int fd, void* data, std::size_t len, bool& eof, std::string& err) {
    eof = false;
    auto* ptr = static_cast<std::uint8_t*>(data);
    std::size_t total = 0;
    while (total < len) {
        const ssize_t n = ::recv(fd, ptr + total, len - total, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err = std::string("recv failed: ") + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            if (total == 0) {
                eof = true;
            } else {
                err = "unexpected EOF mid-frame";
            }
            return false;
        }
        total += static_cast<std::size_t>(n);
    }
    return true;
}

inline bool send_frame(int fd, const std::string& payload, std::string& err) {
    if (payload.size() > kMaxEchoFrameBytes) {
        err = "payload exceeds 64 KiB cap";
        return false;
    }
    const std::uint32_t net_len = htonl(static_cast<std::uint32_t>(payload.size()));
    if (!send_all(fd, &net_len, sizeof(net_len), err)) {
        return false;
    }
    if (!payload.empty()) {
        return send_all(fd, payload.data(), payload.size(), err);
    }
    return true;
}

inline bool recv_frame(int fd, std::string& payload, bool& eof, std::string& err) {
    std::uint32_t net_len = 0;
    if (!recv_exact(fd, &net_len, sizeof(net_len), eof, err)) {
        return false;
    }
    const std::uint32_t len = ntohl(net_len);
    if (len > kMaxEchoFrameBytes) {
        err = "incoming frame exceeds 64 KiB cap";
        return false;
    }
    payload.assign(len, '\0');
    if (len == 0) {
        return true;
    }
    bool body_eof = false;
    if (!recv_exact(fd, payload.data(), len, body_eof, err)) {
        if (body_eof) {
            err = "unexpected EOF mid-payload";
        }
        return false;
    }
    return true;
}

}  // namespace cx::examples
