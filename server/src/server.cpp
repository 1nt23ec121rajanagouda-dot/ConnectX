#include "cx/server/server.hpp"

#include "cx/common/logger.hpp"
#include "cx/common/protocol.hpp"
#include "cx/common/security.hpp"
#include "cx/common/time_util.hpp"
#include "cx/server/session.hpp"

#include <boost/asio/ip/address.hpp>
#include <boost/asio/post.hpp>
#include <memory>

namespace cx::server {

namespace {
std::string store_status_default_code(cx::db::StoreStatus s) {
    switch (s) {
        case cx::db::StoreStatus::NotFound:
            return "NOT_FOUND";
        case cx::db::StoreStatus::AlreadyExists:
            return "ALREADY_EXISTS";
        case cx::db::StoreStatus::Forbidden:
            return "FORBIDDEN";
        case cx::db::StoreStatus::Conflict:
            return "CONFLICT";
        case cx::db::StoreStatus::InvalidInput:
            return "VALIDATION_ERROR";
        default:
            return "INTERNAL_ERROR";
    }
}

nlohmann::json message_to_json(const cx::db::MessageRecord& m, bool replayed) {
    nlohmann::json j{
        {"v", cx::protocol::kProtocolVersion},
        {"type", m.conv_type == "private" ? "PRIVATE_MESSAGE" : "GROUP_MESSAGE"},
        {"message_id", m.id},
        {"client_message_id", m.client_message_id},
        {"from", m.sender_username},
        {"text", m.body},
        {"timestamp_ms", m.created_at_ms},
        {"timestamp_utc", cx::common::format_utc_iso8601(m.created_at_ms)},
        {"replayed", replayed},
        {"delivery_status", m.delivery_status},
    };
    if (m.conv_type == "private") {
        j["to"] = m.peer_username;
    } else {
        j["group"] = m.group_name;
    }
    return j;
}

nlohmann::json history_item_to_json(const cx::db::MessageRecord& m) {
    nlohmann::json j{
        {"message_id", m.id},
        {"client_message_id", m.client_message_id},
        {"from", m.sender_username},
        {"text", m.body},
        {"timestamp_ms", m.created_at_ms},
        {"timestamp_utc", cx::common::format_utc_iso8601(m.created_at_ms)},
        {"delivery_status", m.delivery_status},
    };
    if (m.conv_type == "private") {
        j["to"] = m.peer_username;
    } else {
        j["group"] = m.group_name;
    }
    return j;
}
}  // namespace

Server::Server(cx::common::ServerConfig config)
    : config_(std::move(config)),
      metrics_(std::make_shared<cx::common::ServerMetrics>()),
      io_ctx_(static_cast<int>(config_.io_threads > 0 ? config_.io_threads : 1)),
      ssl_ctx_(boost::asio::ssl::context::tls_server),
      acceptor_(io_ctx_),
      db_exec_(metrics_,
               config_.db_queue_capacity,
               config_.db_batch_max_ops,
               std::chrono::microseconds(config_.db_batch_max_wait_us)),
      auth_pool_(metrics_, config_.auth_workers, config_.auth_queue_capacity),
      login_limiter_(config_.login_rate_burst, config_.login_rate_per_sec),
      msg_limiter_(config_.message_rate_burst, config_.message_rate_per_sec) {}

Server::~Server() {
    stop();
}

bool Server::start(std::string& err) {
    if (running_.load()) return true;
    stopping_.store(false);

    if (!cx::security::init_crypto()) {
        err = "Failed to initialize libsodium";
        return false;
    }
    cx::common::Logger::instance().set_level_from_string(config_.log_level);

    try {
        ssl_ctx_.set_options(boost::asio::ssl::context::default_workarounds |
                             boost::asio::ssl::context::no_sslv2 |
                             boost::asio::ssl::context::no_sslv3 |
                             boost::asio::ssl::context::no_tlsv1 |
                             boost::asio::ssl::context::no_tlsv1_1 |
                             boost::asio::ssl::context::single_dh_use);
        ssl_ctx_.use_certificate_chain_file(config_.tls_cert_file);
        ssl_ctx_.use_private_key_file(config_.tls_key_file, boost::asio::ssl::context::pem);
    } catch (const std::exception& ex) {
        err = std::string("TLS setup failed: ") + ex.what();
        return false;
    }

    if (!db_exec_.start(config_.db_path, config_.db_busy_timeout_ms, err)) {
        return false;
    }
    auth_pool_.start();

    boost::system::error_code ec;
    const auto addr = boost::asio::ip::make_address(config_.bind_host, ec);
    if (ec) {
        err = "Invalid bind_host '" + config_.bind_host + "': " + ec.message();
        auth_pool_.stop();
        db_exec_.stop();
        return false;
    }

    const boost::asio::ip::tcp::endpoint ep(addr, config_.port);
    acceptor_.open(ep.protocol(), ec);
    if (!ec) acceptor_.set_option(boost::asio::ip::tcp::acceptor::reuse_address(true), ec);
    if (!ec) acceptor_.bind(ep, ec);
    if (!ec) acceptor_.listen(boost::asio::socket_base::max_listen_connections, ec);
    if (ec) {
        err = "Acceptor bind/listen failed: " + ec.message();
        acceptor_.close(ec);
        auth_pool_.stop();
        db_exec_.stop();
        return false;
    }

    bound_port_ = acceptor_.local_endpoint(ec).port();
    io_ctx_.restart();
    work_guard_ = std::make_unique<
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>(
        io_ctx_.get_executor());
    running_.store(true);

    do_accept();

    const std::size_t n_threads = config_.io_threads > 0 ? config_.io_threads : 1;
    io_threads_.reserve(n_threads);
    for (std::size_t i = 0; i < n_threads; ++i) {
        io_threads_.emplace_back([this] { io_ctx_.run(); });
    }

    cx::common::Logger::instance().log(cx::common::LogLevel::Info,
                                       "server_started",
                                       "",
                                       -1.0,
                                       "listening",
                                       {{"host", config_.bind_host},
                                        {"port", bound_port_},
                                        {"io_threads", n_threads},
                                        {"auth_workers", config_.auth_workers}});
    return true;
}

void Server::stop() {
    if (stopping_.exchange(true)) {
        return;
    }
    if (!running_.load() && io_threads_.empty()) {
        auth_pool_.stop();
        db_exec_.stop();
        return;
    }

    running_.store(false);
    boost::asio::post(acceptor_.get_executor(), [this] {
        boost::system::error_code ec;
        acceptor_.close(ec);
    });

    std::vector<std::shared_ptr<Session>> live_sessions;
    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        for (const auto& [sid, wk] : all_sessions_) {
            if (auto s = wk.lock()) {
                live_sessions.push_back(std::move(s));
            }
        }
    }
    for (const auto& s : live_sessions) {
        s->close_with_reason("SERVER_SHUTDOWN");
    }

    work_guard_.reset();
    io_ctx_.stop();
    for (auto& t : io_threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    io_threads_.clear();

    auth_pool_.stop();
    db_exec_.stop();

    cx::common::Logger::instance().log(cx::common::LogLevel::Info, "server_stopped", "", -1.0, "ok");
}

void Server::do_accept() {
    if (!running_.load()) return;
    acceptor_.async_accept([this](const boost::system::error_code& ec,
                                  boost::asio::ip::tcp::socket socket) {
        if (!running_.load()) return;
        if (!ec) {
            const std::uint64_t sid = next_session_id_.fetch_add(1, std::memory_order_relaxed);
            auto sess = std::make_shared<Session>(
                sid, std::move(socket), ssl_ctx_, *this, config_, metrics_);
            {
                std::lock_guard<std::mutex> lock(sessions_mu_);
                all_sessions_[sid] = sess;
            }
            metrics_->on_connection_open();
            sess->start();
        }
        do_accept();
    });
}

void Server::on_session_closed(std::uint64_t session_id,
                               std::int64_t user_id,
                               const std::string& username) {
    metrics_->on_connection_close();
    {
        std::lock_guard<std::mutex> lock(sessions_mu_);
        all_sessions_.erase(session_id);
    }
    if (user_id > 0) {
        // Guarded removal: stale disconnect cannot erase a newer active session.
        if (registry_.unregister_if_match(user_id, session_id)) {
            broadcast_presence("offline", username, session_id);
        }
    }
}

void Server::broadcast_presence(const std::string& event_name,
                                const std::string& username,
                                std::uint64_t exclude_session_id) {
    const nlohmann::json ev{
        {"v", cx::protocol::kProtocolVersion},
        {"type", "PRESENCE_EVENT"},
        {"event", event_name},
        {"username", username},
        {"online_count", registry_.count()},
        {"timestamp_ms", cx::common::now_utc_ms()},
    };
    for (const auto& s : registry_.snapshot_sessions()) {
        if (s->session_id() != exclude_session_id) {
            s->send_json(ev);
        }
    }
}

void Server::handle_frame(const std::shared_ptr<Session>& session, const nlohmann::json& frame) {
    std::string type;
    std::string req_id;
    std::string err_code;
    std::string err_msg;
    if (!cx::protocol::validate_envelope(frame, type, req_id, err_code, err_msg)) {
        session->send_error(req_id, err_code, err_msg);
        return;
    }

    if (type == "PING") {
        session->send_json({
            {"v", cx::protocol::kProtocolVersion},
            {"type", "PONG"},
            {"request_id", req_id},
            {"server_time_ms", cx::common::now_utc_ms()},
        });
        return;
    }

    if (type == "REGISTER") {
        handle_register(session, req_id, frame);
        return;
    }
    if (type == "LOGIN") {
        handle_login(session, req_id, frame);
        return;
    }

    if (!session->is_authenticated()) {
        session->send_error(req_id, "UNAUTHORIZED", "Authentication required before " + type);
        return;
    }

    if (type == "LOGOUT") {
        handle_logout(session, req_id);
    } else if (type == "LIST_ONLINE") {
        session->send_json(cx::protocol::make_ok_json(
            req_id, "LIST_ONLINE", {{"online_users", registry_.online_usernames()}}));
    } else if (type == "SEND_PRIVATE") {
        handle_send_private(session, req_id, frame);
    } else if (type == "BROADCAST") {
        handle_broadcast(session, req_id, frame);
    } else if (type == "SEND_GROUP") {
        handle_send_group(session, req_id, frame);
    } else if (type.rfind("GROUP_", 0) == 0) {
        handle_group_action(session, type, req_id, frame);
    } else if (type == "FETCH_HISTORY") {
        handle_fetch_history(session, req_id, frame);
    } else if (type == "ACK_DELIVERED") {
        handle_ack_delivered(session, req_id, frame);
    } else if (type == "MARK_READ") {
        handle_mark_read(session, req_id, frame);
    } else if (type == "SYNC_STATE") {
        handle_sync_state(session, req_id);
    } else if (type == "METRICS") {
        handle_metrics(session, req_id);
    } else {
        metrics_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "UNKNOWN_TYPE", "Unknown message type: " + type);
    }
}

void Server::handle_register(const std::shared_ptr<Session>& session,
                             const std::string& req_id,
                             const nlohmann::json& frame) {
    if (session->is_authenticated()) {
        session->send_error(req_id, "VALIDATION_ERROR", "Logout before registering a new user");
        return;
    }
    if (!frame.contains("username") || !frame["username"].is_string() ||
        !frame.contains("password") || !frame["password"].is_string()) {
        session->send_error(req_id, "VALIDATION_ERROR", "username and password strings required");
        return;
    }

    std::string display_name;
    std::string canonical;
    std::string val_err;
    if (!cx::security::normalize_username(
            frame["username"].get<std::string>(), display_name, canonical, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    const std::string password = frame["password"].get<std::string>();
    if (!cx::security::validate_password_policy(password, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    if (!login_limiter_.allow("reg:" + session->remote_ip())) {
        metrics_->rate_limited_requests.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "RATE_LIMITED", "Too many registration attempts; slow down");
        return;
    }

    metrics_->auth_requests.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t ops = config_.argon2_ops_limit;
    const std::size_t mem = config_.argon2_mem_limit_bytes;

    const bool queued = auth_pool_.submit(
        session->strand_executor(),
        [password, ops, mem]() {
            const auto t0 = cx::common::steady_now_us();
            std::string hash = cx::security::hash_password(password, ops, mem);
            const auto dt = cx::common::steady_now_us() - t0;
            return std::make_pair(std::move(hash), dt);
        },
        [this, session, req_id, display_name, canonical](std::pair<std::string, std::int64_t> hashed) {
            if (hashed.second > 0) {
                metrics_->auth_latency_us_total.fetch_add(
                    static_cast<std::uint64_t>(hashed.second), std::memory_order_relaxed);
            }
            const auto now_ms = cx::common::now_utc_ms();
            const bool db_ok = db_exec_.submit(
                session->strand_executor(),
                [display_name, canonical, hash = std::move(hashed.first), now_ms](cx::db::Store& store) {
                    cx::db::UserRecord u;
                    return store.create_user(display_name, canonical, hash, now_ms, u);
                },
                [this, session, req_id, display_name](cx::db::ActionResult res) {
                    if (res.status == cx::db::StoreStatus::Ok) {
                        cx::common::Logger::instance().log(cx::common::LogLevel::Info,
                                                           "user_registered",
                                                           req_id,
                                                           -1.0,
                                                           "ok",
                                                           {{"user", display_name}});
                        session->send_json(cx::protocol::make_ok_json(
                            req_id, "REGISTER", {{"username", display_name}, {"user_id", res.target_user_id}}));
                    } else {
                        metrics_->auth_failures.fetch_add(1, std::memory_order_relaxed);
                        session->send_error(req_id,
                                            res.error_code.empty()
                                                ? store_status_default_code(res.status)
                                                : res.error_code,
                                            res.error_message);
                    }
                });
            if (!db_ok) {
                session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
            }
        });

    if (!queued) {
        session->send_error(req_id, "SERVER_BUSY", "Auth worker pool saturated; retry shortly");
    }
}

void Server::handle_login(const std::shared_ptr<Session>& session,
                          const std::string& req_id,
                          const nlohmann::json& frame) {
    if (session->is_authenticated()) {
        session->send_error(req_id, "VALIDATION_ERROR", "Session is already authenticated");
        return;
    }
    if (!frame.contains("username") || !frame["username"].is_string() ||
        !frame.contains("password") || !frame["password"].is_string()) {
        session->send_error(req_id, "VALIDATION_ERROR", "username and password strings required");
        return;
    }

    std::string display_name;
    std::string canonical;
    std::string val_err;
    if (!cx::security::normalize_username(
            frame["username"].get<std::string>(), display_name, canonical, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    const std::string password = frame["password"].get<std::string>();
    if (!cx::security::validate_password_policy(password, val_err)) {
        session->send_error(req_id, "AUTH_FAILED", "Invalid username or password");
        return;
    }

    if (!login_limiter_.allow("login:" + session->remote_ip() + ":" + canonical)) {
        metrics_->rate_limited_requests.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "RATE_LIMITED", "Too many login attempts; slow down");
        return;
    }

    metrics_->auth_requests.fetch_add(1, std::memory_order_relaxed);

    const bool db_ok = db_exec_.submit(
        session->strand_executor(),
        [canonical](cx::db::Store& store) { return store.find_user_by_canonical(canonical); },
        [this, session, req_id, password](std::optional<cx::db::UserRecord> user_opt) {
            if (!user_opt) {
                metrics_->auth_failures.fetch_add(1, std::memory_order_relaxed);
                session->send_error(req_id, "AUTH_FAILED", "Invalid username or password");
                return;
            }
            auto user = std::move(*user_opt);
            const bool queued = auth_pool_.submit(
                session->strand_executor(),
                [hash = user.password_hash, password]() {
                    const auto t0 = cx::common::steady_now_us();
                    const bool ok = cx::security::verify_password(hash, password);
                    const auto dt = cx::common::steady_now_us() - t0;
                    return std::make_pair(ok, dt);
                },
                [this, session, req_id, user = std::move(user)](std::pair<bool, std::int64_t> ver) {
                    if (ver.second > 0) {
                        metrics_->auth_latency_us_total.fetch_add(
                            static_cast<std::uint64_t>(ver.second), std::memory_order_relaxed);
                    }
                    if (!ver.first) {
                        metrics_->auth_failures.fetch_add(1, std::memory_order_relaxed);
                        cx::common::Logger::instance().log(cx::common::LogLevel::Warn,
                                                           "login_failed",
                                                           req_id,
                                                           static_cast<double>(ver.second) / 1000.0,
                                                           "invalid_credentials",
                                                           {{"user", user.username}});
                        session->send_error(req_id, "AUTH_FAILED", "Invalid username or password");
                        return;
                    }
                    if (session->is_authenticated()) {
                        session->send_error(req_id, "VALIDATION_ERROR", "Already authenticated");
                        return;
                    }

                    struct LoginSnapshot {
                        std::vector<cx::db::ConversationSummary> conversations;
                        std::vector<cx::db::GroupInfo> groups;
                        std::vector<cx::db::GroupInviteInfo> invites;
                        std::vector<cx::db::MessageRecord> pending;
                    };

                    const bool snap_ok = db_exec_.submit(
                        session->strand_executor(),
                        [uid = user.id](cx::db::Store& store) {
                            LoginSnapshot s;
                            s.conversations = store.get_conversations_summary(uid);
                            s.groups = store.list_user_groups(uid);
                            s.invites = store.list_pending_invites(uid);
                            s.pending = store.get_pending_deliveries(uid);
                            return s;
                        },
                        [this, session, req_id, user](LoginSnapshot snap) {
                            session->set_authenticated(
                                user.id, user.username, user.username_canonical);
                            auto replaced = registry_.register_session(user.id,
                                                                       user.username,
                                                                       user.username_canonical,
                                                                       session->session_id(),
                                                                       session);
                            if (replaced && replaced != session) {
                                replaced->send_json({
                                    {"v", cx::protocol::kProtocolVersion},
                                    {"type", "SESSION_REPLACED"},
                                    {"reason", "Signed in from a newer session"},
                                });
                                replaced->close_with_reason("SESSION_REPLACED");
                            }

                            nlohmann::json convs_json = nlohmann::json::array();
                            for (const auto& c : snap.conversations) {
                                convs_json.push_back({
                                    {"conversation_type", c.conv_type},
                                    {"target", c.target},
                                    {"role", c.role},
                                    {"unread_count", c.unread_count},
                                    {"last_message_id", c.last_message_id},
                                    {"last_sender", c.last_sender},
                                    {"last_preview", c.last_preview},
                                    {"last_timestamp_ms", c.last_timestamp_ms},
                                });
                            }
                            nlohmann::json groups_json = nlohmann::json::array();
                            for (const auto& g : snap.groups) {
                                groups_json.push_back({
                                    {"name", g.name},
                                    {"owner", g.owner_username},
                                    {"role", g.my_role},
                                    {"member_count", g.member_count},
                                    {"unread_count", g.unread_count},
                                });
                            }
                            nlohmann::json invites_json = nlohmann::json::array();
                            for (const auto& inv : snap.invites) {
                                invites_json.push_back({
                                    {"group", inv.group_name},
                                    {"invited_by", inv.invited_by},
                                    {"created_at_ms", inv.created_at_ms},
                                });
                            }

                            session->send_json({
                                {"v", cx::protocol::kProtocolVersion},
                                {"type", "AUTH_OK"},
                                {"request_id", req_id},
                                {"user_id", user.id},
                                {"username", user.username},
                                {"session_id", session->session_id()},
                                {"online_users", registry_.online_usernames()},
                                {"conversations", convs_json},
                                {"groups", groups_json},
                                {"pending_invites", invites_json},
                                {"pending_replay_count", snap.pending.size()},
                            });

                            for (const auto& m : snap.pending) {
                                metrics_->replays_sent.fetch_add(1, std::memory_order_relaxed);
                                session->enqueue_replay_json(message_to_json(m, true));
                            }

                            cx::common::Logger::instance().log(cx::common::LogLevel::Info,
                                                               "login_succeeded",
                                                               req_id,
                                                               -1.0,
                                                               "ok",
                                                               {{"user", user.username},
                                                                {"session_id", session->session_id()},
                                                                {"replayed", snap.pending.size()}});

                            broadcast_presence("online", user.username, session->session_id());
                        });
                    if (!snap_ok) {
                        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
                    }
                });
            if (!queued) {
                session->send_error(req_id, "SERVER_BUSY", "Auth pool saturated; retry shortly");
            }
        });

    if (!db_ok) {
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_logout(const std::shared_ptr<Session>& session, const std::string& req_id) {
    const std::int64_t uid = session->user_id();
    const std::string uname = session->username();
    const bool removed = registry_.unregister_if_match(uid, session->session_id());
    session->clear_authenticated();
    session->send_json(cx::protocol::make_ok_json(req_id, "LOGOUT"));
    if (removed) {
        broadcast_presence("offline", uname, session->session_id());
    }
}

void Server::handle_send_private(const std::shared_ptr<Session>& session,
                                 const std::string& req_id,
                                 const nlohmann::json& frame) {
    if (!frame.contains("to") || !frame["to"].is_string() ||
        !frame.contains("text") || !frame["text"].is_string() ||
        !frame.contains("client_message_id") || !frame["client_message_id"].is_string()) {
        session->send_error(
            req_id, "VALIDATION_ERROR", "Fields 'to', 'client_message_id', and 'text' are required");
        return;
    }

    std::string to_display;
    std::string to_canonical;
    std::string val_err;
    if (!cx::security::normalize_username(frame["to"].get<std::string>(), to_display, to_canonical, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    const std::string client_msg_id = frame["client_message_id"].get<std::string>();
    if (!cx::security::validate_id_token(client_msg_id, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", "Invalid client_message_id: " + val_err);
        return;
    }
    const std::string text = frame["text"].get<std::string>();
    if (!cx::security::validate_chat_text(text, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    if (!msg_limiter_.allow("msg:" + std::to_string(session->user_id()))) {
        metrics_->rate_limited_requests.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "RATE_LIMITED", "Message rate limit exceeded");
        return;
    }

    // Sender identity derived strictly from authenticated session; any `from` field is ignored.
    cx::db::BatchPrivateWrite req;
    req.sender_id = session->user_id();
    req.client_message_id = client_msg_id;
    req.recipient_canonical = to_canonical;
    req.body = text;
    req.body_sha256 = cx::security::sha256_hex("private|" + to_canonical + "|" + text);
    req.now_ms = cx::common::now_utc_ms();

    const bool db_ok = db_exec_.submit_private_message(
        session->strand_executor(),
        std::move(req),
        [this, session, req_id, client_msg_id](cx::db::StoredMessageResult res) {
            if (res.status == cx::db::StoreStatus::Duplicate) {
                metrics_->db_send_private_ok.fetch_add(1, std::memory_order_relaxed);
                metrics_->messages_idempotent_hits.fetch_add(1, std::memory_order_relaxed);
                session->send_json(cx::protocol::make_ack_json(
                    req_id, client_msg_id, res.message.id, "STORED", res.message.created_at_ms, true));
                return;
            }
            if (res.status != cx::db::StoreStatus::Ok) {
                metrics_->db_send_private_errors.fetch_add(1, std::memory_order_relaxed);
                session->send_error(
                    req_id,
                    res.error_code.empty() ? store_status_default_code(res.status) : res.error_code,
                    res.error_message);
                return;
            }

            metrics_->db_send_private_ok.fetch_add(1, std::memory_order_relaxed);
            metrics_->messages_stored.fetch_add(1, std::memory_order_relaxed);
            session->send_json(cx::protocol::make_ack_json(
                req_id, client_msg_id, res.message.id, "STORED", res.message.created_at_ms, false));

            for (const std::int64_t rid : res.recipient_ids) {
                if (auto target_sess = registry_.find_session(rid)) {
                    metrics_->deliveries_sent.fetch_add(1, std::memory_order_relaxed);
                    target_sess->send_json(message_to_json(res.message, false));
                }
            }
        });
    if (!db_ok) {
        metrics_->db_send_private_rejected.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_broadcast(const std::shared_ptr<Session>& session,
                              const std::string& req_id,
                              const nlohmann::json& frame) {
    if (!frame.contains("text") || !frame["text"].is_string()) {
        session->send_error(req_id, "VALIDATION_ERROR", "Field 'text' string is required");
        return;
    }
    const std::string text = frame["text"].get<std::string>();
    std::string val_err;
    if (!cx::security::validate_chat_text(text, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    if (!msg_limiter_.allow("msg:" + std::to_string(session->user_id()))) {
        metrics_->rate_limited_requests.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "RATE_LIMITED", "Message rate limit exceeded");
        return;
    }

    const std::int64_t now_ms = cx::common::now_utc_ms();
    const nlohmann::json bcast{
        {"v", cx::protocol::kProtocolVersion},
        {"type", "BROADCAST_MESSAGE"},
        {"from", session->username()},
        {"text", text},
        {"timestamp_ms", now_ms},
        {"timestamp_utc", cx::common::format_utc_iso8601(now_ms)},
        {"transient", true},
    };

    auto sessions = registry_.snapshot_sessions();
    std::size_t delivered = 0;
    for (const auto& s : sessions) {
        s->send_json(bcast);
        ++delivered;
    }
    metrics_->broadcasts_sent.fetch_add(1, std::memory_order_relaxed);
    session->send_json(cx::protocol::make_ok_json(
        req_id, "BROADCAST", {{"delivered_count", delivered}, {"transient", true}}));
}

void Server::handle_send_group(const std::shared_ptr<Session>& session,
                               const std::string& req_id,
                               const nlohmann::json& frame) {
    if (!frame.contains("group") || !frame["group"].is_string() ||
        !frame.contains("text") || !frame["text"].is_string() ||
        !frame.contains("client_message_id") || !frame["client_message_id"].is_string()) {
        session->send_error(
            req_id, "VALIDATION_ERROR", "Fields 'group', 'client_message_id', and 'text' are required");
        return;
    }

    std::string g_disp;
    std::string g_canon;
    std::string val_err;
    if (!cx::security::normalize_group_name(frame["group"].get<std::string>(), g_disp, g_canon, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    const std::string client_msg_id = frame["client_message_id"].get<std::string>();
    if (!cx::security::validate_id_token(client_msg_id, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", "Invalid client_message_id: " + val_err);
        return;
    }
    const std::string text = frame["text"].get<std::string>();
    if (!cx::security::validate_chat_text(text, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }
    if (!msg_limiter_.allow("msg:" + std::to_string(session->user_id()))) {
        metrics_->rate_limited_requests.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "RATE_LIMITED", "Message rate limit exceeded");
        return;
    }

    const std::int64_t sender_id = session->user_id();
    const std::string body_hash = cx::security::sha256_hex("group|" + g_canon + "|" + text);
    const std::int64_t now_ms = cx::common::now_utc_ms();

    const bool db_ok = db_exec_.submit(
        session->strand_executor(),
        [sender_id, client_msg_id, g_canon, text, body_hash, now_ms](cx::db::Store& store) {
            return store.store_group_message(
                sender_id, client_msg_id, g_canon, text, body_hash, now_ms);
        },
        [this, session, req_id, client_msg_id](cx::db::StoredMessageResult res) {
            if (res.status == cx::db::StoreStatus::Duplicate) {
                metrics_->messages_idempotent_hits.fetch_add(1, std::memory_order_relaxed);
                session->send_json(cx::protocol::make_ack_json(
                    req_id, client_msg_id, res.message.id, "STORED", res.message.created_at_ms, true));
                return;
            }
            if (res.status != cx::db::StoreStatus::Ok) {
                session->send_error(
                    req_id,
                    res.error_code.empty() ? store_status_default_code(res.status) : res.error_code,
                    res.error_message);
                return;
            }

            metrics_->messages_stored.fetch_add(1, std::memory_order_relaxed);
            session->send_json(cx::protocol::make_ack_json(
                req_id, client_msg_id, res.message.id, "STORED", res.message.created_at_ms, false));

            const nlohmann::json push = message_to_json(res.message, false);
            for (const std::int64_t rid : res.recipient_ids) {
                if (auto target_sess = registry_.find_session(rid)) {
                    metrics_->deliveries_sent.fetch_add(1, std::memory_order_relaxed);
                    target_sess->send_json(push);
                }
            }
        });
    if (!db_ok) {
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_group_action(const std::shared_ptr<Session>& session,
                                 const std::string& type,
                                 const std::string& req_id,
                                 const nlohmann::json& frame) {
    const std::int64_t actor_id = session->user_id();
    const std::string actor_name = session->username();
    const std::int64_t now_ms = cx::common::now_utc_ms();

    if (type == "GROUP_LIST") {
        struct ListSnap {
            std::vector<cx::db::GroupInfo> groups;
            std::vector<cx::db::GroupInviteInfo> invites;
        };
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id](cx::db::Store& store) {
                return ListSnap{store.list_user_groups(actor_id), store.list_pending_invites(actor_id)};
            },
            [session, req_id](ListSnap snap) {
                nlohmann::json groups = nlohmann::json::array();
                for (const auto& g : snap.groups) {
                    groups.push_back({{"name", g.name},
                                      {"owner", g.owner_username},
                                      {"role", g.my_role},
                                      {"member_count", g.member_count},
                                      {"unread_count", g.unread_count}});
                }
                nlohmann::json invites = nlohmann::json::array();
                for (const auto& i : snap.invites) {
                    invites.push_back({{"group", i.group_name},
                                       {"invited_by", i.invited_by},
                                       {"created_at_ms", i.created_at_ms}});
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_LIST", {{"groups", groups}, {"pending_invites", invites}}));
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    const std::string group_field =
        frame.contains("group") ? "group" : (frame.contains("name") ? "name" : "");
    if (group_field.empty() || !frame[group_field].is_string()) {
        session->send_error(req_id, "VALIDATION_ERROR", "Group name field is required");
        return;
    }
    std::string g_disp;
    std::string g_canon;
    std::string val_err;
    if (!cx::security::normalize_group_name(frame[group_field].get<std::string>(), g_disp, g_canon, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    if (type == "GROUP_MEMBERS") {
        struct MembersSnap {
            cx::db::ActionResult res;
            std::vector<cx::db::GroupMemberInfo> members;
        };
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon](cx::db::Store& store) {
                MembersSnap s;
                s.res = store.list_group_members(actor_id, g_canon, s.members);
                return s;
            },
            [session, req_id](MembersSnap s) {
                if (s.res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, s.res.error_code, s.res.error_message);
                    return;
                }
                nlohmann::json arr = nlohmann::json::array();
                for (const auto& m : s.members) {
                    arr.push_back({{"username", m.username},
                                   {"role", m.role},
                                   {"joined_at_ms", m.joined_at_ms}});
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_MEMBERS", {{"group", s.res.group_name}, {"members", arr}}));
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_CREATE") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_disp, g_canon, now_ms](cx::db::Store& store) {
                return store.create_group(actor_id, g_disp, g_canon, now_ms);
            },
            [session, req_id](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_CREATE", {{"group", res.group_name}}));
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_ACCEPT" || type == "GROUP_DECLINE") {
        const bool accept = (type == "GROUP_ACCEPT");
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, accept, now_ms](cx::db::Store& store) {
                return store.respond_group_invite(actor_id, g_canon, accept, now_ms);
            },
            [this, session, req_id, type, accept, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, type, {{"group", res.group_name}}));
                if (accept) {
                    const nlohmann::json ev{
                        {"v", cx::protocol::kProtocolVersion},
                        {"type", "GROUP_EVENT"},
                        {"event", "joined"},
                        {"group", res.group_name},
                        {"actor", actor_name},
                        {"target", actor_name},
                        {"timestamp_ms", cx::common::now_utc_ms()},
                    };
                    for (const std::int64_t uid : res.notify_user_ids) {
                        if (auto s = registry_.find_session(uid)) s->send_json(ev);
                    }
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_LEAVE") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, now_ms](cx::db::Store& store) {
                return store.leave_group(actor_id, g_canon, now_ms);
            },
            [this, session, req_id, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_LEAVE", {{"group", res.group_name}, {"deleted", res.group_deleted}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", res.group_deleted ? "deleted" : "left"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"target", actor_name},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_DELETE") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, now_ms](cx::db::Store& store) {
                return store.delete_group(actor_id, g_canon, now_ms);
            },
            [this, session, req_id, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_DELETE", {{"group", res.group_name}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", "deleted"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    // Actions requiring target username
    if (!frame.contains("username") || !frame["username"].is_string()) {
        session->send_error(req_id, "VALIDATION_ERROR", "Field 'username' string is required");
        return;
    }
    std::string t_disp;
    std::string t_canon;
    if (!cx::security::normalize_username(frame["username"].get<std::string>(), t_disp, t_canon, val_err)) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    if (type == "GROUP_INVITE") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, t_canon, now_ms](cx::db::Store& store) {
                return store.invite_to_group(actor_id, g_canon, t_canon, now_ms);
            },
            [this, session, req_id, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_INVITE", {{"group", res.group_name}, {"username", res.target_username}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", "invited"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"target", res.target_username},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_REMOVE") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, t_canon, now_ms](cx::db::Store& store) {
                return store.remove_group_member(actor_id, g_canon, t_canon, now_ms);
            },
            [this, session, req_id, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "GROUP_REMOVE", {{"group", res.group_name}, {"username", res.target_username}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", "removed"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"target", res.target_username},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_TRANSFER_OWNER") {
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, t_canon, now_ms](cx::db::Store& store) {
                return store.transfer_group_ownership(actor_id, g_canon, t_canon, now_ms);
            },
            [this, session, req_id, actor_name](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id,
                    "GROUP_TRANSFER_OWNER",
                    {{"group", res.group_name}, {"new_owner", res.target_username}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", "owner_transferred"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"target", res.target_username},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    if (type == "GROUP_SET_ROLE") {
        if (!frame.contains("role") || !frame["role"].is_string()) {
            session->send_error(req_id, "VALIDATION_ERROR", "Field 'role' ('admin'|'member') required");
            return;
        }
        const std::string role = frame["role"].get<std::string>();
        const bool ok = db_exec_.submit(
            session->strand_executor(),
            [actor_id, g_canon, t_canon, role, now_ms](cx::db::Store& store) {
                return store.set_group_member_role(actor_id, g_canon, t_canon, role, now_ms);
            },
            [this, session, req_id, actor_name, role](cx::db::ActionResult res) {
                if (res.status != cx::db::StoreStatus::Ok) {
                    session->send_error(req_id, res.error_code, res.error_message);
                    return;
                }
                session->send_json(cx::protocol::make_ok_json(
                    req_id,
                    "GROUP_SET_ROLE",
                    {{"group", res.group_name}, {"username", res.target_username}, {"role", role}}));
                const nlohmann::json ev{
                    {"v", cx::protocol::kProtocolVersion},
                    {"type", "GROUP_EVENT"},
                    {"event", "role_changed"},
                    {"group", res.group_name},
                    {"actor", actor_name},
                    {"target", res.target_username},
                    {"role", role},
                    {"timestamp_ms", cx::common::now_utc_ms()},
                };
                for (const std::int64_t uid : res.notify_user_ids) {
                    if (auto s = registry_.find_session(uid)) s->send_json(ev);
                }
            });
        if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
        return;
    }

    session->send_error(req_id, "UNKNOWN_TYPE", "Unknown group action: " + type);
}

void Server::handle_fetch_history(const std::shared_ptr<Session>& session,
                                  const std::string& req_id,
                                  const nlohmann::json& frame) {
    if (!frame.contains("conversation_type") || !frame["conversation_type"].is_string() ||
        !frame.contains("target") || !frame["target"].is_string()) {
        session->send_error(
            req_id, "VALIDATION_ERROR", "Fields 'conversation_type' and 'target' are required");
        return;
    }
    const std::string conv_type = frame["conversation_type"].get<std::string>();
    std::string target_disp;
    std::string target_canon;
    std::string val_err;
    bool valid_target = false;
    if (conv_type == "private") {
        valid_target = cx::security::normalize_username(
            frame["target"].get<std::string>(), target_disp, target_canon, val_err);
    } else if (conv_type == "group") {
        valid_target = cx::security::normalize_group_name(
            frame["target"].get<std::string>(), target_disp, target_canon, val_err);
    } else {
        session->send_error(req_id, "VALIDATION_ERROR", "conversation_type must be 'private' or 'group'");
        return;
    }
    if (!valid_target) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    const std::int64_t before_id =
        (frame.contains("before_id") && frame["before_id"].is_number_integer())
            ? frame["before_id"].get<std::int64_t>()
            : 0;
    const int limit =
        (frame.contains("limit") && frame["limit"].is_number_integer()) ? frame["limit"].get<int>() : 50;

    const std::int64_t uid = session->user_id();
    const bool ok = db_exec_.submit(
        session->strand_executor(),
        [uid, conv_type, target_canon, before_id, limit](cx::db::Store& store) {
            return store.fetch_history(uid, conv_type, target_canon, before_id, limit);
        },
        [session, req_id, conv_type, target_disp](cx::db::HistoryResult res) {
            if (res.status != cx::db::StoreStatus::Ok) {
                session->send_error(req_id, res.error_code, res.error_message);
                return;
            }
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& m : res.messages) {
                arr.push_back(history_item_to_json(m));
            }
            session->send_json({
                {"v", cx::protocol::kProtocolVersion},
                {"type", "HISTORY_RESULT"},
                {"request_id", req_id},
                {"conversation_type", conv_type},
                {"target", target_disp},
                {"messages", arr},
                {"next_before_id", res.next_before_id},
                {"has_more", res.has_more},
            });
        });
    if (!ok) {
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_ack_delivered(const std::shared_ptr<Session>& session,
                                  const std::string& req_id,
                                  const nlohmann::json& frame) {
    metrics_->db_ack_delivered_frames.fetch_add(1, std::memory_order_relaxed);
    if (!frame.contains("message_ids") || !frame["message_ids"].is_array()) {
        metrics_->db_ack_delivered_errors.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "VALIDATION_ERROR", "Field 'message_ids' array required");
        return;
    }
    std::vector<std::int64_t> ids;
    const auto& arr = frame["message_ids"];
    if (arr.size() > 500) {
        metrics_->db_ack_delivered_errors.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "VALIDATION_ERROR", "Too many message_ids in single ACK_DELIVERED");
        return;
    }
    ids.reserve(arr.size());
    for (const auto& v : arr) {
        if (!v.is_number_integer()) {
            metrics_->db_ack_delivered_errors.fetch_add(1, std::memory_order_relaxed);
            session->send_error(req_id, "VALIDATION_ERROR", "message_ids must contain integers");
            return;
        }
        ids.push_back(v.get<std::int64_t>());
    }

    cx::db::BatchDeliveredWrite req;
    req.recipient_id = session->user_id();
    req.message_ids = std::move(ids);
    req.now_ms = cx::common::now_utc_ms();

    const bool ok = db_exec_.submit_mark_delivered(
        session->strand_executor(),
        std::move(req),
        [this, session, req_id](cx::db::BatchDeliveredResult res) {
            if (!res.ok) {
                metrics_->db_ack_delivered_errors.fetch_add(1, std::memory_order_relaxed);
                if (!req_id.empty()) {
                    session->send_error(req_id, "DB_ERROR", res.error_message);
                }
                return;
            }
            metrics_->db_ack_delivered_ok.fetch_add(1, std::memory_order_relaxed);
            for (const auto& t : res.transitions) {
                metrics_->receipts_updated.fetch_add(1, std::memory_order_relaxed);
                if (auto sender_sess = registry_.find_session(t.sender_id)) {
                    sender_sess->send_json({
                        {"v", cx::protocol::kProtocolVersion},
                        {"type", "RECEIPT_UPDATE"},
                        {"message_id", t.message_id},
                        {"conversation_type", t.conv_type},
                        {"target", t.target},
                        {"recipient", t.recipient_username},
                        {"status", "DELIVERED"},
                        {"updated_at_ms", t.updated_at_ms},
                    });
                }
            }
            if (!req_id.empty()) {
                session->send_json(cx::protocol::make_ok_json(
                    req_id, "ACK_DELIVERED", {{"updated_count", res.transitions.size()}}));
            }
        });
    if (!ok) {
        metrics_->db_ack_delivered_rejected.fetch_add(1, std::memory_order_relaxed);
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_mark_read(const std::shared_ptr<Session>& session,
                              const std::string& req_id,
                              const nlohmann::json& frame) {
    if (!frame.contains("conversation_type") || !frame["conversation_type"].is_string() ||
        !frame.contains("target") || !frame["target"].is_string()) {
        session->send_error(
            req_id, "VALIDATION_ERROR", "Fields 'conversation_type' and 'target' are required");
        return;
    }
    const std::string conv_type = frame["conversation_type"].get<std::string>();
    std::string target_disp;
    std::string target_canon;
    std::string val_err;
    bool valid = false;
    if (conv_type == "private") {
        valid = cx::security::normalize_username(
            frame["target"].get<std::string>(), target_disp, target_canon, val_err);
    } else if (conv_type == "group") {
        valid = cx::security::normalize_group_name(
            frame["target"].get<std::string>(), target_disp, target_canon, val_err);
    } else {
        session->send_error(req_id, "VALIDATION_ERROR", "conversation_type must be 'private' or 'group'");
        return;
    }
    if (!valid) {
        session->send_error(req_id, "VALIDATION_ERROR", val_err);
        return;
    }

    const std::int64_t up_to =
        (frame.contains("up_to_message_id") && frame["up_to_message_id"].is_number_integer())
            ? frame["up_to_message_id"].get<std::int64_t>()
            : 0;
    const std::int64_t uid = session->user_id();
    const std::int64_t now_ms = cx::common::now_utc_ms();

    struct ReadOut {
        cx::db::ActionResult res;
        std::vector<cx::db::ReceiptTransition> transitions;
    };

    const bool ok = db_exec_.submit(
        session->strand_executor(),
        [uid, conv_type, target_canon, up_to, now_ms](cx::db::Store& store) {
            ReadOut o;
            o.res = store.mark_conversation_read(
                uid, conv_type, target_canon, up_to, now_ms, o.transitions);
            return o;
        },
        [this, session, req_id, conv_type, target_disp](ReadOut o) {
            if (o.res.status != cx::db::StoreStatus::Ok) {
                session->send_error(req_id, o.res.error_code, o.res.error_message);
                return;
            }
            for (const auto& t : o.transitions) {
                metrics_->receipts_updated.fetch_add(1, std::memory_order_relaxed);
                if (auto sender_sess = registry_.find_session(t.sender_id)) {
                    sender_sess->send_json({
                        {"v", cx::protocol::kProtocolVersion},
                        {"type", "RECEIPT_UPDATE"},
                        {"message_id", t.message_id},
                        {"conversation_type", t.conv_type},
                        {"target", t.target},
                        {"recipient", t.recipient_username},
                        {"status", "READ"},
                        {"updated_at_ms", t.updated_at_ms},
                    });
                }
            }
            session->send_json(cx::protocol::make_ok_json(
                req_id,
                "MARK_READ",
                {{"conversation_type", conv_type},
                 {"target", target_disp},
                 {"updated_count", o.transitions.size()}}));
        });
    if (!ok) {
        session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
    }
}

void Server::handle_sync_state(const std::shared_ptr<Session>& session, const std::string& req_id) {
    const std::int64_t uid = session->user_id();
    struct SyncSnap {
        std::vector<cx::db::ConversationSummary> conversations;
        std::vector<cx::db::GroupInfo> groups;
        std::vector<cx::db::GroupInviteInfo> invites;
    };
    const bool ok = db_exec_.submit(
        session->strand_executor(),
        [uid](cx::db::Store& store) {
            return SyncSnap{store.get_conversations_summary(uid),
                            store.list_user_groups(uid),
                            store.list_pending_invites(uid)};
        },
        [this, session, req_id](SyncSnap snap) {
            nlohmann::json convs_json = nlohmann::json::array();
            for (const auto& c : snap.conversations) {
                convs_json.push_back({{"conversation_type", c.conv_type},
                                      {"target", c.target},
                                      {"role", c.role},
                                      {"unread_count", c.unread_count},
                                      {"last_message_id", c.last_message_id},
                                      {"last_sender", c.last_sender},
                                      {"last_preview", c.last_preview},
                                      {"last_timestamp_ms", c.last_timestamp_ms}});
            }
            nlohmann::json groups_json = nlohmann::json::array();
            for (const auto& g : snap.groups) {
                groups_json.push_back({{"name", g.name},
                                       {"owner", g.owner_username},
                                       {"role", g.my_role},
                                       {"member_count", g.member_count},
                                       {"unread_count", g.unread_count}});
            }
            nlohmann::json invites_json = nlohmann::json::array();
            for (const auto& inv : snap.invites) {
                invites_json.push_back({{"group", inv.group_name},
                                        {"invited_by", inv.invited_by},
                                        {"created_at_ms", inv.created_at_ms}});
            }
            session->send_json(cx::protocol::make_ok_json(req_id,
                                                         "SYNC_STATE",
                                                         {{"online_users", registry_.online_usernames()},
                                                          {"conversations", convs_json},
                                                          {"groups", groups_json},
                                                          {"pending_invites", invites_json}}));
        });
    if (!ok) session->send_error(req_id, "SERVER_BUSY", "Database queue saturated");
}

void Server::handle_metrics(const std::shared_ptr<Session>& session, const std::string& req_id) {
    nlohmann::json m = metrics_->snapshot();
    m["online_users_count"] = registry_.count();
    m["db_queue_depth"] = db_exec_.queue_depth();
    m["auth_queue_depth"] = auth_pool_.queue_depth();
    session->send_json({
        {"v", cx::protocol::kProtocolVersion},
        {"type", "METRICS_RESULT"},
        {"request_id", req_id},
        {"metrics", m},
    });
}

}  // namespace cx::server
