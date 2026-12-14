#pragma once

#include "cx/common/config.hpp"
#include "cx/common/protocol.hpp"

#include <atomic>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cx::client {

enum class ConnectionState { Disconnected, Connecting, Connected, Reconnecting };

struct ClientCallbacks {
    std::function<void(ConnectionState state, const std::string& detail)> on_connection_state;
    std::function<void(const nlohmann::json& auth_ok)> on_auth_ok;
    std::function<void(const nlohmann::json& msg)> on_chat_message;
    std::function<void(const nlohmann::json& msg)> on_duplicate_chat_message;
    std::function<void(const nlohmann::json& msg)> on_broadcast;
    std::function<void(const nlohmann::json& ev)> on_presence;
    std::function<void(const nlohmann::json& ev)> on_group_event;
    std::function<void(const nlohmann::json& receipt)> on_receipt_update;
    std::function<void(const std::string& reason)> on_session_replaced;
    std::function<void(const std::string& code, const std::string& message)> on_async_error;
};

struct RpcResponse {
    bool ok = false;
    bool transport_error = false;
    std::string code;
    std::string message;
    nlohmann::json payload;
};

class ClientCore : public std::enable_shared_from_this<ClientCore> {
public:
    using SslSocket = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;
    using RpcCallback = std::function<void(const RpcResponse&)>;

    explicit ClientCore(cx::common::ClientConfig config);
    ClientCore(cx::common::ClientConfig config, boost::asio::io_context& external_io);
    ~ClientCore();

    ClientCore(const ClientCore&) = delete;
    ClientCore& operator=(const ClientCore&) = delete;

    void set_callbacks(ClientCallbacks callbacks);
    void set_auto_ack_delivered(bool enabled);

    // Async connection & lifecycle
    void connect(std::function<void(bool ok, const std::string& err)> on_done = nullptr);
    void disconnect();

    // Blocking convenience helpers (with explicit timeout_ms; do not call from io_context thread).
    bool connect_sync(int timeout_ms, std::string& err);
    RpcResponse request_sync(nlohmann::json frame, int timeout_ms = 5000);

    // Non-blocking request dispatch (safe from any thread, including Qt UI thread).
    std::string send_request(nlohmann::json frame, RpcCallback cb = nullptr);

    // High-level async helpers
    std::string register_user(const std::string& username,
                              const std::string& password,
                              RpcCallback cb = nullptr);
    std::string login(const std::string& username,
                      const std::string& password,
                      RpcCallback cb = nullptr);
    std::string logout(RpcCallback cb = nullptr);
    std::string send_private(const std::string& to,
                             const std::string& text,
                             const std::string& client_message_id = "",
                             RpcCallback cb = nullptr);
    std::string send_group(const std::string& group,
                           const std::string& text,
                           const std::string& client_message_id = "",
                           RpcCallback cb = nullptr);
    std::string send_broadcast(const std::string& text, RpcCallback cb = nullptr);
    std::string mark_read(const std::string& conv_type,
                          const std::string& target,
                          std::int64_t up_to_message_id = 0,
                          RpcCallback cb = nullptr);
    std::string fetch_history(const std::string& conv_type,
                              const std::string& target,
                              std::int64_t before_id = 0,
                              int limit = 50,
                              RpcCallback cb = nullptr);

    [[nodiscard]] ConnectionState connection_state() const noexcept { return state_.load(); }
    [[nodiscard]] std::string current_username() const;
    [[nodiscard]] std::string next_client_message_id();
    [[nodiscard]] std::size_t deduplicated_message_count() const;

private:
    void start_owned_io_if_needed();
    void stop_owned_io();
    void start_connect_on_strand();
    void handle_transport_failure(const std::string& reason);
    void schedule_reconnect();
    void arm_heartbeat();
    void do_read();
    void enqueue_frame_on_strand(const nlohmann::json& frame);
    void do_write();
    void fail_all_pending(const std::string& code, const std::string& msg);
    void dispatch_incoming(const nlohmann::json& frame);
    bool mark_message_seen(std::int64_t message_id);

    struct SslConnection {
        boost::asio::ssl::context ssl_ctx;
        std::unique_ptr<SslSocket> socket;

        SslConnection() : ssl_ctx(boost::asio::ssl::context::tls_client) {}
    };

    cx::common::ClientConfig config_;
    std::shared_ptr<boost::asio::io_context> owned_io_;
    std::unique_ptr<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>
        work_guard_;
    std::thread io_thread_;
    boost::asio::io_context& io_ctx_;

    boost::asio::strand<boost::asio::any_io_executor> strand_;
    std::shared_ptr<SslConnection> conn_;
    boost::asio::ip::tcp::resolver resolver_;
    boost::asio::steady_timer heartbeat_timer_;
    boost::asio::steady_timer reconnect_timer_;

    std::vector<std::uint8_t> read_buf_;
    cx::protocol::FrameDecoder decoder_;
    std::deque<std::vector<std::uint8_t>> write_queue_;
    bool writing_ = false;

    std::atomic<ConnectionState> state_{ConnectionState::Disconnected};
    bool manual_disconnect_ = false;
    bool auto_ack_delivered_ = true;
    std::size_t reconnect_attempt_ = 0;

    std::function<void(bool, const std::string&)> connect_cb_;
    std::unordered_map<std::string, RpcCallback> pending_rpcs_;

    mutable std::mutex state_mu_;
    ClientCallbacks callbacks_;
    std::string current_username_;
    std::string saved_username_;
    std::string saved_password_;
    std::unordered_set<std::int64_t> seen_message_ids_;

    std::atomic<std::uint64_t> req_seq_{1};
    std::atomic<std::uint64_t> msg_seq_{1};
    std::atomic<bool> destroyed_{false};
};

}  // namespace cx::client
