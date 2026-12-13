#pragma once

#include "cx/common/config.hpp"
#include "cx/common/metrics.hpp"
#include "cx/common/rate_limiter.hpp"
#include "cx/db/db_executor.hpp"
#include "cx/server/auth_pool.hpp"
#include "cx/server/online_registry.hpp"

#include <atomic>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace cx::server {

class Session;

class Server {
public:
    explicit Server(cx::common::ServerConfig config);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool start(std::string& err);
    void stop();

    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }
    [[nodiscard]] std::shared_ptr<cx::common::ServerMetrics> metrics() const noexcept { return metrics_; }
    [[nodiscard]] OnlineRegistry& registry() noexcept { return registry_; }

    void handle_frame(const std::shared_ptr<Session>& session, const nlohmann::json& frame);
    void on_session_closed(std::uint64_t session_id, std::int64_t user_id, const std::string& username);

private:
    void do_accept();
    void broadcast_presence(const std::string& event_name,
                            const std::string& username,
                            std::uint64_t exclude_session_id = 0);

    void handle_register(const std::shared_ptr<Session>& session,
                         const std::string& req_id,
                         const nlohmann::json& frame);
    void handle_login(const std::shared_ptr<Session>& session,
                      const std::string& req_id,
                      const nlohmann::json& frame);
    void handle_logout(const std::shared_ptr<Session>& session, const std::string& req_id);
    void handle_send_private(const std::shared_ptr<Session>& session,
                             const std::string& req_id,
                             const nlohmann::json& frame);
    void handle_broadcast(const std::shared_ptr<Session>& session,
                          const std::string& req_id,
                          const nlohmann::json& frame);
    void handle_send_group(const std::shared_ptr<Session>& session,
                           const std::string& req_id,
                           const nlohmann::json& frame);
    void handle_group_action(const std::shared_ptr<Session>& session,
                             const std::string& type,
                             const std::string& req_id,
                             const nlohmann::json& frame);
    void handle_fetch_history(const std::shared_ptr<Session>& session,
                              const std::string& req_id,
                              const nlohmann::json& frame);
    void handle_ack_delivered(const std::shared_ptr<Session>& session,
                              const std::string& req_id,
                              const nlohmann::json& frame);
    void handle_mark_read(const std::shared_ptr<Session>& session,
                          const std::string& req_id,
                          const nlohmann::json& frame);
    void handle_sync_state(const std::shared_ptr<Session>& session, const std::string& req_id);
    void handle_metrics(const std::shared_ptr<Session>& session, const std::string& req_id);

    cx::common::ServerConfig config_;
    std::shared_ptr<cx::common::ServerMetrics> metrics_;

    boost::asio::io_context io_ctx_;
    std::unique_ptr<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> work_guard_;
    boost::asio::ssl::context ssl_ctx_;
    boost::asio::ip::tcp::acceptor acceptor_;

    cx::db::DbExecutor db_exec_;
    AuthPool auth_pool_;
    OnlineRegistry registry_;
    cx::common::TokenBucketRateLimiter login_limiter_;
    cx::common::TokenBucketRateLimiter msg_limiter_;

    std::mutex sessions_mu_;
    std::unordered_map<std::uint64_t, std::weak_ptr<Session>> all_sessions_;
    std::atomic<std::uint64_t> next_session_id_{1};

    std::vector<std::thread> io_threads_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::uint16_t bound_port_ = 0;
};

}  // namespace cx::server
