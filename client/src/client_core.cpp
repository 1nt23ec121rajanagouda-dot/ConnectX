#include "cx/client/client_core.hpp"

#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <future>
#include <openssl/ssl.h>

namespace cx::client {

ClientCore::ClientCore(cx::common::ClientConfig config)
    : config_(std::move(config)),
      owned_io_(std::make_shared<boost::asio::io_context>(1)),
      io_ctx_(*owned_io_),
      strand_(boost::asio::make_strand(io_ctx_.get_executor())),
      resolver_(strand_),
      heartbeat_timer_(strand_),
      reconnect_timer_(strand_),
      read_buf_(16 * 1024) {
    start_owned_io_if_needed();
}

ClientCore::ClientCore(cx::common::ClientConfig config, boost::asio::io_context& external_io)
    : config_(std::move(config)),
      io_ctx_(external_io),
      strand_(boost::asio::make_strand(io_ctx_.get_executor())),
      resolver_(strand_),
      heartbeat_timer_(strand_),
      reconnect_timer_(strand_),
      read_buf_(16 * 1024) {}

ClientCore::~ClientCore() {
    destroyed_.store(true);
    disconnect();
    stop_owned_io();
}

void ClientCore::start_owned_io_if_needed() {
    if (!owned_io_) return;
    work_guard_ = std::make_unique<
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>(
        owned_io_->get_executor());
    auto io_ptr = owned_io_;
    io_thread_ = std::thread([io_ptr] { io_ptr->run(); });
}

void ClientCore::stop_owned_io() {
    if (!owned_io_) return;
    work_guard_.reset();
    owned_io_->stop();
    if (io_thread_.joinable()) {
        if (std::this_thread::get_id() == io_thread_.get_id()) {
            io_thread_.detach();
        } else {
            io_thread_.join();
        }
    }
}

void ClientCore::set_callbacks(ClientCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(state_mu_);
    callbacks_ = std::move(callbacks);
}

void ClientCore::set_auto_ack_delivered(bool enabled) {
    std::lock_guard<std::mutex> lock(state_mu_);
    auto_ack_delivered_ = enabled;
}

std::string ClientCore::current_username() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return current_username_;
}

std::string ClientCore::next_client_message_id() {
    const auto seq = msg_seq_.fetch_add(1, std::memory_order_relaxed);
    return "cm-" + std::to_string(cx::common::steady_now_ms()) + "-" + std::to_string(seq);
}

std::size_t ClientCore::deduplicated_message_count() const {
    std::lock_guard<std::mutex> lock(state_mu_);
    return seen_message_ids_.size();
}

void ClientCore::connect(std::function<void(bool ok, const std::string& err)> on_done) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [self, on_done = std::move(on_done)]() mutable {
        self->manual_disconnect_ = false;
        self->reconnect_attempt_ = 0;
        self->reconnect_timer_.cancel();
        self->connect_cb_ = std::move(on_done);
        self->start_connect_on_strand();
    });
}

void ClientCore::disconnect() {
    if (destroyed_.load()) {
        const bool on_io_thread =
            owned_io_ && std::this_thread::get_id() == io_thread_.get_id();
        auto close_fn = [this] {
            manual_disconnect_ = true;
            heartbeat_timer_.cancel();
            reconnect_timer_.cancel();
            resolver_.cancel();
            if (conn_ && conn_->socket) {
                boost::system::error_code ec;
                conn_->socket->lowest_layer().cancel(ec);
                conn_->socket->lowest_layer().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
                conn_->socket->lowest_layer().close(ec);
                conn_.reset();
            }
            fail_all_pending("DISCONNECTED", "Client disconnected");
            state_.store(ConnectionState::Disconnected);
        };
        if (on_io_thread) {
            close_fn();
        } else {
            std::promise<void> done;
            auto fut = done.get_future();
            boost::asio::post(strand_, [&] {
                close_fn();
                done.set_value();
            });
            if (owned_io_) {
                fut.wait_for(std::chrono::seconds(2));
            }
        }
        return;
    }

    auto self = shared_from_this();
    boost::asio::post(strand_, [self] {
        self->manual_disconnect_ = true;
        self->heartbeat_timer_.cancel();
        self->reconnect_timer_.cancel();
        self->resolver_.cancel();
        {
            std::lock_guard<std::mutex> lock(self->state_mu_);
            self->saved_username_.clear();
            self->saved_password_.clear();
            self->current_username_.clear();
        }
        if (self->conn_ && self->conn_->socket) {
            boost::system::error_code ec;
            self->conn_->socket->lowest_layer().cancel(ec);
            self->conn_->socket->lowest_layer().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
            self->conn_->socket->lowest_layer().close(ec);
            self->conn_.reset();
        }
        self->decoder_.reset();
        self->write_queue_.clear();
        self->writing_ = false;
        self->fail_all_pending("DISCONNECTED", "Client disconnected");
        self->state_.store(ConnectionState::Disconnected);
        ClientCallbacks cbs;
        {
            std::lock_guard<std::mutex> lock(self->state_mu_);
            cbs = self->callbacks_;
        }
        if (cbs.on_connection_state) {
            cbs.on_connection_state(ConnectionState::Disconnected, "Disconnected");
        }
    });
}

bool ClientCore::connect_sync(int timeout_ms, std::string& err) {
    auto prom = std::make_shared<std::promise<std::pair<bool, std::string>>>();
    auto fut = prom->get_future();
    connect([prom](bool ok, const std::string& e) {
        try {
            prom->set_value({ok, e});
        } catch (...) {
        }
    });
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
        err = "Connection timed out";
        disconnect();
        return false;
    }
    auto res = fut.get();
    err = res.second;
    return res.first;
}

RpcResponse ClientCore::request_sync(nlohmann::json frame, int timeout_ms) {
    auto prom = std::make_shared<std::promise<RpcResponse>>();
    auto fut = prom->get_future();
    send_request(std::move(frame), [prom](const RpcResponse& resp) {
        try {
            prom->set_value(resp);
        } catch (...) {
        }
    });
    if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
        RpcResponse r;
        r.ok = false;
        r.transport_error = true;
        r.code = "TIMEOUT";
        r.message = "Request timed out";
        return r;
    }
    return fut.get();
}

void ClientCore::start_connect_on_strand() {
    if (manual_disconnect_) return;

    state_.store(reconnect_attempt_ == 0 ? ConnectionState::Connecting
                                         : ConnectionState::Reconnecting);
    {
        ClientCallbacks cbs;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            cbs = callbacks_;
        }
        if (cbs.on_connection_state) {
            cbs.on_connection_state(state_.load(),
                                    reconnect_attempt_ == 0 ? "Connecting..." : "Reconnecting...");
        }
    }

    std::shared_ptr<SslConnection> new_conn;
    try {
        new_conn = std::make_shared<SslConnection>();
        new_conn->ssl_ctx.set_options(boost::asio::ssl::context::default_workarounds |
                                      boost::asio::ssl::context::no_sslv2 |
                                      boost::asio::ssl::context::no_sslv3 |
                                      boost::asio::ssl::context::no_tlsv1 |
                                      boost::asio::ssl::context::no_tlsv1_1);
        new_conn->ssl_ctx.load_verify_file(config_.ca_cert_file);
        new_conn->ssl_ctx.set_verify_mode(boost::asio::ssl::verify_peer |
                                          boost::asio::ssl::verify_fail_if_no_peer_cert);
        new_conn->ssl_ctx.set_verify_callback(
            boost::asio::ssl::host_name_verification(config_.server_hostname));
        // Construct SslSocket AFTER configuring ssl_ctx so SSL_new inherits verify settings.
        new_conn->socket = std::make_unique<SslSocket>(strand_, new_conn->ssl_ctx);
    } catch (const std::exception& ex) {
        const std::string err = std::string("Client TLS context error: ") + ex.what();
        if (connect_cb_) {
            auto cb = std::move(connect_cb_);
            cb(false, err);
        }
        state_.store(ConnectionState::Disconnected);
        return;
    }

    conn_ = std::move(new_conn);
    SSL_set_tlsext_host_name(conn_->socket->native_handle(), config_.server_hostname.c_str());

    decoder_.reset();
    write_queue_.clear();
    writing_ = false;

    auto self = shared_from_this();
    auto conn = conn_;
    resolver_.async_resolve(
        config_.host,
        std::to_string(config_.port),
        boost::asio::bind_executor(
            strand_,
            [self, conn](const boost::system::error_code& ec,
                         boost::asio::ip::tcp::resolver::results_type results) {
                if (self->manual_disconnect_ || self->conn_ != conn) return;
                if (ec) {
                    self->handle_transport_failure("Resolve failed: " + ec.message());
                    return;
                }
                boost::asio::async_connect(
                    conn->socket->lowest_layer(),
                    results,
                    boost::asio::bind_executor(
                        self->strand_,
                        [self, conn](const boost::system::error_code& cec,
                                     const boost::asio::ip::tcp::endpoint&) {
                            if (self->manual_disconnect_ || self->conn_ != conn) return;
                            if (cec) {
                                self->handle_transport_failure("TCP connect failed: " +
                                                               cec.message());
                                return;
                            }
                            boost::system::error_code nodelay_ec;
                            conn->socket->lowest_layer().set_option(
                                boost::asio::ip::tcp::no_delay(true), nodelay_ec);

                            conn->socket->async_handshake(
                                boost::asio::ssl::stream_base::client,
                                boost::asio::bind_executor(
                                    self->strand_,
                                    [self, conn](const boost::system::error_code& hec) {
                                        if (self->manual_disconnect_ || self->conn_ != conn) return;
                                        if (hec) {
                                            self->handle_transport_failure(
                                                "TLS verification/handshake failed: " +
                                                hec.message());
                                            return;
                                        }
                                        self->state_.store(ConnectionState::Connected);
                                        self->reconnect_attempt_ = 0;

                                        if (self->connect_cb_) {
                                            auto cb = std::move(self->connect_cb_);
                                            cb(true, "");
                                        }

                                        ClientCallbacks cbs;
                                        std::string saved_u;
                                        std::string saved_p;
                                        {
                                            std::lock_guard<std::mutex> lock(self->state_mu_);
                                            cbs = self->callbacks_;
                                            saved_u = self->saved_username_;
                                            saved_p = self->saved_password_;
                                        }
                                        if (cbs.on_connection_state) {
                                            cbs.on_connection_state(ConnectionState::Connected,
                                                                    "TLS connected");
                                        }

                                        self->arm_heartbeat();
                                        self->do_read();

                                        // Re-authenticate automatically after reconnect
                                        if (!saved_u.empty() && !saved_p.empty()) {
                                            nlohmann::json login_req{
                                                {"v", cx::protocol::kProtocolVersion},
                                                {"type", "LOGIN"},
                                                {"request_id",
                                                 "reauth-" + std::to_string(self->req_seq_.fetch_add(1))},
                                                {"username", saved_u},
                                                {"password", saved_p},
                                            };
                                            self->enqueue_frame_on_strand(login_req);
                                        }
                                    }));
                        }));
            }));
}

void ClientCore::handle_transport_failure(const std::string& reason) {
    heartbeat_timer_.cancel();
    if (conn_ && conn_->socket) {
        boost::system::error_code ec;
        conn_->socket->lowest_layer().cancel(ec);
        conn_->socket->lowest_layer().close(ec);
        conn_.reset();
    }
    write_queue_.clear();
    writing_ = false;
    decoder_.reset();

    fail_all_pending("CONNECTION_LOST", reason);

    if (connect_cb_) {
        auto cb = std::move(connect_cb_);
        cb(false, reason);
    }

    if (manual_disconnect_ || !config_.auto_reconnect) {
        state_.store(ConnectionState::Disconnected);
        ClientCallbacks cbs;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            cbs = callbacks_;
        }
        if (cbs.on_connection_state) {
            cbs.on_connection_state(ConnectionState::Disconnected, reason);
        }
        return;
    }

    schedule_reconnect();
}

void ClientCore::schedule_reconnect() {
    const std::uint32_t delay_ms = cx::security::compute_backoff_ms(
        reconnect_attempt_++, config_.reconnect_base_ms, config_.reconnect_max_ms);
    state_.store(ConnectionState::Reconnecting);

    ClientCallbacks cbs;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cbs = callbacks_;
    }
    if (cbs.on_connection_state) {
        cbs.on_connection_state(ConnectionState::Reconnecting,
                                "Reconnecting in " + std::to_string(delay_ms) + " ms");
    }

    reconnect_timer_.expires_after(std::chrono::milliseconds(delay_ms));
    auto self = shared_from_this();
    reconnect_timer_.async_wait(
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec) {
            if (ec || self->manual_disconnect_) return;
            self->start_connect_on_strand();
        }));
}

void ClientCore::arm_heartbeat() {
    if (manual_disconnect_ || state_.load() != ConnectionState::Connected ||
        config_.heartbeat_interval_sec == 0) {
        return;
    }
    heartbeat_timer_.expires_after(std::chrono::seconds(config_.heartbeat_interval_sec));
    auto self = shared_from_this();
    heartbeat_timer_.async_wait(
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec) {
            if (ec || self->manual_disconnect_ || self->state_.load() != ConnectionState::Connected) {
                return;
            }
            self->enqueue_frame_on_strand({
                {"v", cx::protocol::kProtocolVersion},
                {"type", "PING"},
                {"request_id", "hb-" + std::to_string(self->req_seq_.fetch_add(1))},
            });
            self->arm_heartbeat();
        }));
}

void ClientCore::do_read() {
    if (!conn_ || !conn_->socket || manual_disconnect_) return;
    auto self = shared_from_this();
    auto conn = conn_;
    conn->socket->async_read_some(
        boost::asio::buffer(read_buf_),
        boost::asio::bind_executor(
            strand_, [self, conn](const boost::system::error_code& ec, std::size_t bytes_transferred) {
                if (self->manual_disconnect_ || self->conn_ != conn) return;
                if (ec) {
                    self->handle_transport_failure("Read failed: " + ec.message());
                    return;
                }
                std::vector<cx::protocol::DecodedFrame> frames;
                cx::protocol::DecodeError dec_err;
                if (!self->decoder_.feed(
                        self->read_buf_.data(), bytes_transferred, frames, dec_err)) {
                    self->handle_transport_failure("Protocol decode error: " + dec_err.message);
                    return;
                }
                for (const auto& f : frames) {
                    self->dispatch_incoming(f.json);
                }
                if (!self->manual_disconnect_ && self->state_.load() == ConnectionState::Connected) {
                    self->do_read();
                }
            }));
}

std::string ClientCore::send_request(nlohmann::json frame, RpcCallback cb) {
    if (!frame.contains("v")) frame["v"] = cx::protocol::kProtocolVersion;
    if (frame.value("type", "") == "LOGIN" && frame.contains("username") &&
        frame.contains("password") && frame["username"].is_string() &&
        frame["password"].is_string()) {
        std::lock_guard<std::mutex> lock(state_mu_);
        saved_username_ = frame["username"].get<std::string>();
        saved_password_ = frame["password"].get<std::string>();
    }
    std::string req_id;
    if (frame.contains("request_id") && frame["request_id"].is_string()) {
        req_id = frame["request_id"].get<std::string>();
    } else {
        req_id = "req-" + std::to_string(req_seq_.fetch_add(1, std::memory_order_relaxed));
        frame["request_id"] = req_id;
    }

    auto self = shared_from_this();
    boost::asio::post(strand_, [self, frame = std::move(frame), req_id, cb = std::move(cb)]() mutable {
        if (self->state_.load() != ConnectionState::Connected || !self->conn_) {
            if (cb) {
                cb(RpcResponse{false, true, "NOT_CONNECTED", "Not connected to server", {}});
            }
            return;
        }
        if (cb) {
            self->pending_rpcs_[req_id] = std::move(cb);
        }
        self->enqueue_frame_on_strand(frame);
    });
    return req_id;
}

void ClientCore::enqueue_frame_on_strand(const nlohmann::json& frame) {
    if (!conn_ || state_.load() != ConnectionState::Connected) return;
    std::vector<std::uint8_t> encoded;
    std::string err;
    if (!cx::protocol::encode_frame(frame, encoded, err)) {
        const std::string req_id = frame.value("request_id", "");
        if (!req_id.empty()) {
            auto it = pending_rpcs_.find(req_id);
            if (it != pending_rpcs_.end()) {
                auto cb = std::move(it->second);
                pending_rpcs_.erase(it);
                cb(RpcResponse{false, false, "FRAME_TOO_LARGE", err, {}});
            }
        }
        return;
    }
    write_queue_.push_back(std::move(encoded));
    if (!writing_) {
        do_write();
    }
}

void ClientCore::do_write() {
    if (!conn_ || write_queue_.empty()) {
        writing_ = false;
        return;
    }
    writing_ = true;
    auto self = shared_from_this();
    auto conn = conn_;
    boost::asio::async_write(
        *conn->socket,
        boost::asio::buffer(write_queue_.front()),
        boost::asio::bind_executor(
            strand_, [self, conn](const boost::system::error_code& ec, std::size_t) {
                if (self->manual_disconnect_ || self->conn_ != conn) return;
                if (ec) {
                    self->handle_transport_failure("Write failed: " + ec.message());
                    return;
                }
                if (!self->write_queue_.empty()) {
                    self->write_queue_.pop_front();
                }
                if (!self->write_queue_.empty()) {
                    self->do_write();
                } else {
                    self->writing_ = false;
                }
            }));
}

void ClientCore::fail_all_pending(const std::string& code, const std::string& msg) {
    auto pending = std::move(pending_rpcs_);
    pending_rpcs_.clear();
    for (auto& [id, cb] : pending) {
        if (cb) {
            cb(RpcResponse{false, true, code, msg, {}});
        }
    }
}

bool ClientCore::mark_message_seen(std::int64_t message_id) {
    std::lock_guard<std::mutex> lock(state_mu_);
    return seen_message_ids_.insert(message_id).second;
}

void ClientCore::dispatch_incoming(const nlohmann::json& frame) {
    const std::string type = frame.value("type", "");
    const std::string req_id = frame.value("request_id", "");

    ClientCallbacks cbs;
    bool auto_ack = true;
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        cbs = callbacks_;
        auto_ack = auto_ack_delivered_;
    }

    if (type == "AUTH_OK") {
        const std::string uname = frame.value("username", "");
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            current_username_ = uname;
        }
        if (cbs.on_auth_ok) {
            cbs.on_auth_ok(frame);
        }
        if (!req_id.empty()) {
            auto it = pending_rpcs_.find(req_id);
            if (it != pending_rpcs_.end()) {
                auto cb = std::move(it->second);
                pending_rpcs_.erase(it);
                cb(RpcResponse{true, false, "", "", frame});
            }
        }
        return;
    }

    if (type == "SESSION_REPLACED") {
        manual_disconnect_ = true;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            saved_username_.clear();
            saved_password_.clear();
            current_username_.clear();
        }
        const std::string reason = frame.value("reason", "Session replaced");
        if (cbs.on_session_replaced) {
            cbs.on_session_replaced(reason);
        }
        return;
    }

    if (type == "ERROR") {
        const std::string code = frame.value("code", "ERROR");
        const std::string msg = frame.value("message", "Unknown error");
        if (!req_id.empty()) {
            auto it = pending_rpcs_.find(req_id);
            if (it != pending_rpcs_.end()) {
                auto cb = std::move(it->second);
                pending_rpcs_.erase(it);
                cb(RpcResponse{false, false, code, msg, frame});
                return;
            }
        }
        if (cbs.on_async_error) {
            cbs.on_async_error(code, msg);
        }
        return;
    }

    if (type == "ACK" || type == "OK" || type == "HISTORY_RESULT" ||
        type == "METRICS_RESULT" || type == "PONG") {
        if (type == "OK" && frame.value("action", "") == "LOGOUT") {
            std::lock_guard<std::mutex> lock(state_mu_);
            saved_username_.clear();
            saved_password_.clear();
            current_username_.clear();
        }
        if (!req_id.empty()) {
            auto it = pending_rpcs_.find(req_id);
            if (it != pending_rpcs_.end()) {
                auto cb = std::move(it->second);
                pending_rpcs_.erase(it);
                cb(RpcResponse{true, false, "", "", frame});
            }
        }
        return;
    }

    if (type == "PRIVATE_MESSAGE" || type == "GROUP_MESSAGE") {
        const std::int64_t mid = frame.value("message_id", std::int64_t{0});
        const bool is_new = (mid > 0) ? mark_message_seen(mid) : true;
        if (auto_ack && mid > 0) {
            enqueue_frame_on_strand({
                {"v", cx::protocol::kProtocolVersion},
                {"type", "ACK_DELIVERED"},
                {"message_ids", {mid}},
            });
        }
        if (is_new) {
            if (cbs.on_chat_message) {
                cbs.on_chat_message(frame);
            }
        } else if (cbs.on_duplicate_chat_message) {
            cbs.on_duplicate_chat_message(frame);
        }
        return;
    }

    if (type == "BROADCAST_MESSAGE") {
        if (cbs.on_broadcast) {
            cbs.on_broadcast(frame);
        }
        return;
    }

    if (type == "PRESENCE_EVENT") {
        if (cbs.on_presence) {
            cbs.on_presence(frame);
        }
        return;
    }

    if (type == "GROUP_EVENT") {
        if (cbs.on_group_event) {
            cbs.on_group_event(frame);
        }
        return;
    }

    if (type == "RECEIPT_UPDATE") {
        if (cbs.on_receipt_update) {
            cbs.on_receipt_update(frame);
        }
        return;
    }
}

std::string ClientCore::register_user(const std::string& username,
                                      const std::string& password,
                                      RpcCallback cb) {
    return send_request(
        {{"type", "REGISTER"}, {"username", username}, {"password", password}}, std::move(cb));
}

std::string ClientCore::login(const std::string& username,
                              const std::string& password,
                              RpcCallback cb) {
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        saved_username_ = username;
        saved_password_ = password;
    }
    return send_request(
        {{"type", "LOGIN"}, {"username", username}, {"password", password}},
        [this, cb = std::move(cb)](const RpcResponse& resp) {
            if (!resp.ok && !resp.transport_error) {
                std::lock_guard<std::mutex> lock(state_mu_);
                saved_username_.clear();
                saved_password_.clear();
            }
            if (cb) cb(resp);
        });
}

std::string ClientCore::logout(RpcCallback cb) {
    {
        std::lock_guard<std::mutex> lock(state_mu_);
        saved_username_.clear();
        saved_password_.clear();
    }
    return send_request({{"type", "LOGOUT"}}, std::move(cb));
}

std::string ClientCore::send_private(const std::string& to,
                                     const std::string& text,
                                     const std::string& client_message_id,
                                     RpcCallback cb) {
    const std::string cid =
        client_message_id.empty() ? next_client_message_id() : client_message_id;
    return send_request({{"type", "SEND_PRIVATE"},
                         {"to", to},
                         {"client_message_id", cid},
                         {"text", text}},
                        std::move(cb));
}

std::string ClientCore::send_group(const std::string& group,
                                   const std::string& text,
                                   const std::string& client_message_id,
                                   RpcCallback cb) {
    const std::string cid =
        client_message_id.empty() ? next_client_message_id() : client_message_id;
    return send_request({{"type", "SEND_GROUP"},
                         {"group", group},
                         {"client_message_id", cid},
                         {"text", text}},
                        std::move(cb));
}

std::string ClientCore::send_broadcast(const std::string& text, RpcCallback cb) {
    return send_request({{"type", "BROADCAST"}, {"text", text}}, std::move(cb));
}

std::string ClientCore::mark_read(const std::string& conv_type,
                                  const std::string& target,
                                  std::int64_t up_to_message_id,
                                  RpcCallback cb) {
    nlohmann::json req{
        {"type", "MARK_READ"},
        {"conversation_type", conv_type},
        {"target", target},
    };
    if (up_to_message_id > 0) {
        req["up_to_message_id"] = up_to_message_id;
    }
    return send_request(std::move(req), std::move(cb));
}

std::string ClientCore::fetch_history(const std::string& conv_type,
                                      const std::string& target,
                                      std::int64_t before_id,
                                      int limit,
                                      RpcCallback cb) {
    nlohmann::json req{
        {"type", "FETCH_HISTORY"},
        {"conversation_type", conv_type},
        {"target", target},
        {"limit", limit},
    };
    if (before_id > 0) {
        req["before_id"] = before_id;
    }
    return send_request(std::move(req), std::move(cb));
}

}  // namespace cx::client
