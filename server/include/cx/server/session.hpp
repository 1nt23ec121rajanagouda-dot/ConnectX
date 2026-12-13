#pragma once

#include "cx/common/config.hpp"
#include "cx/common/metrics.hpp"
#include "cx/common/protocol.hpp"

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <cstdint>
#include <deque>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace cx::server {

class Server;

class Session : public std::enable_shared_from_this<Session> {
public:
    using SslSocket = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;

    Session(std::uint64_t session_id,
            boost::asio::ip::tcp::socket socket,
            boost::asio::ssl::context& ssl_ctx,
            Server& server,
            const cx::common::ServerConfig& config,
            std::shared_ptr<cx::common::ServerMetrics> metrics);

    ~Session();

    void start();
    void send_json(const nlohmann::json& msg);
    void enqueue_replay_json(const nlohmann::json& msg);
    void send_error(std::string_view request_id, std::string_view code, std::string_view message);
    void send_error_and_close(std::string_view request_id,
                              std::string_view code,
                              std::string_view message);
    void close_with_reason(std::string_view reason);

    void set_authenticated(std::int64_t user_id, std::string username, std::string canonical);
    void clear_authenticated();

    [[nodiscard]] std::uint64_t session_id() const noexcept { return session_id_; }
    [[nodiscard]] std::int64_t user_id() const noexcept { return user_id_; }
    [[nodiscard]] const std::string& username() const noexcept { return username_; }
    [[nodiscard]] const std::string& username_canonical() const noexcept { return username_canonical_; }
    [[nodiscard]] bool is_authenticated() const noexcept { return user_id_ > 0; }
    [[nodiscard]] const std::string& remote_ip() const noexcept { return remote_ip_; }
    [[nodiscard]] boost::asio::any_io_executor strand_executor() const { return strand_; }

private:
    void arm_idle_timer();
    void on_idle_timer(const boost::system::error_code& ec);
    void do_handshake();
    void do_read();
    void do_write();
    void close_on_strand(std::string_view reason);

    std::uint64_t session_id_;
    SslSocket stream_;
    boost::asio::strand<boost::asio::any_io_executor> strand_;
    boost::asio::steady_timer idle_timer_;
    Server& server_;
    const cx::common::ServerConfig& config_;
    std::shared_ptr<cx::common::ServerMetrics> metrics_;

    std::string remote_ip_;
    std::int64_t user_id_ = 0;
    std::string username_;
    std::string username_canonical_;

    std::vector<std::uint8_t> read_buf_;
    cx::protocol::FrameDecoder decoder_;

    std::deque<std::vector<std::uint8_t>> write_queue_;
    std::deque<std::vector<std::uint8_t>> replay_queue_;
    std::size_t pending_write_bytes_ = 0;
    bool writing_ = false;
    bool close_after_write_ = false;
    bool closed_ = false;
    std::int64_t last_activity_ms_ = 0;
};

}  // namespace cx::server
