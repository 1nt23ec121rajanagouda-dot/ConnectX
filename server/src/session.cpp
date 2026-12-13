#include "cx/server/session.hpp"

#include "cx/common/logger.hpp"
#include "cx/common/time_util.hpp"
#include "cx/server/server.hpp"

#include <algorithm>
#include <boost/asio/bind_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>

namespace cx::server {

Session::Session(std::uint64_t session_id,
                 boost::asio::ip::tcp::socket socket,
                 boost::asio::ssl::context& ssl_ctx,
                 Server& server,
                 const cx::common::ServerConfig& config,
                 std::shared_ptr<cx::common::ServerMetrics> metrics)
    : session_id_(session_id),
      stream_(std::move(socket), ssl_ctx),
      strand_(boost::asio::make_strand(stream_.get_executor())),
      idle_timer_(strand_),
      server_(server),
      config_(config),
      metrics_(std::move(metrics)),
      read_buf_(16 * 1024),
      last_activity_ms_(cx::common::steady_now_ms()) {
    boost::system::error_code ec;
    auto ep = stream_.lowest_layer().remote_endpoint(ec);
    if (!ec) {
        remote_ip_ = ep.address().to_string();
    } else {
        remote_ip_ = "unknown";
    }
    boost::system::error_code nodelay_ec;
    stream_.lowest_layer().set_option(boost::asio::ip::tcp::no_delay(true), nodelay_ec);
}

Session::~Session() = default;

void Session::start() {
    auto self = shared_from_this();
    boost::asio::post(strand_, [self] {
        self->last_activity_ms_ = cx::common::steady_now_ms();
        self->arm_idle_timer();
        self->do_handshake();
    });
}

void Session::arm_idle_timer() {
    if (closed_ || config_.idle_timeout_sec == 0) return;
    const auto check_sec = std::max<std::uint32_t>(1, config_.idle_timeout_sec / 3);
    idle_timer_.expires_after(std::chrono::seconds(check_sec));
    auto self = shared_from_this();
    idle_timer_.async_wait(
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec) {
            self->on_idle_timer(ec);
        }));
}

void Session::on_idle_timer(const boost::system::error_code& ec) {
    if (ec || closed_) return;
    const std::int64_t elapsed_ms = cx::common::steady_now_ms() - last_activity_ms_;
    if (elapsed_ms >= static_cast<std::int64_t>(config_.idle_timeout_sec) * 1000) {
        cx::common::Logger::instance().log(cx::common::LogLevel::Info,
                                           "session_idle_timeout",
                                           "",
                                           static_cast<double>(elapsed_ms),
                                           "closing",
                                           {{"session_id", session_id_}, {"user", username_}});
        close_on_strand("IDLE_TIMEOUT");
        return;
    }
    arm_idle_timer();
}

void Session::do_handshake() {
    auto self = shared_from_this();
    stream_.async_handshake(
        boost::asio::ssl::stream_base::server,
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec) {
            if (self->closed_) return;
            if (ec) {
                self->metrics_->tls_handshake_failures.fetch_add(1, std::memory_order_relaxed);
                cx::common::Logger::instance().log(cx::common::LogLevel::Warn,
                                                   "tls_handshake_failed",
                                                   "",
                                                   -1.0,
                                                   "rejected",
                                                   {{"session_id", self->session_id_},
                                                    {"ip", self->remote_ip_},
                                                    {"error", ec.message()}});
                self->close_on_strand("TLS_HANDSHAKE_FAILED");
                return;
            }
            self->last_activity_ms_ = cx::common::steady_now_ms();
            self->do_read();
        }));
}

void Session::do_read() {
    if (closed_) return;
    auto self = shared_from_this();
    stream_.async_read_some(
        boost::asio::buffer(read_buf_),
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec,
                                                   std::size_t bytes_transferred) {
            if (self->closed_) return;
            if (ec) {
                if (self->decoder_.in_mid_frame()) {
                    self->metrics_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
                    cx::common::Logger::instance().log(cx::common::LogLevel::Warn,
                                                       "disconnect_mid_frame",
                                                       "",
                                                       -1.0,
                                                       "closed",
                                                       {{"session_id", self->session_id_}});
                }
                self->close_on_strand("READ_EOF_OR_ERROR");
                return;
            }

            self->last_activity_ms_ = cx::common::steady_now_ms();
            self->metrics_->bytes_in.fetch_add(bytes_transferred, std::memory_order_relaxed);

            std::vector<cx::protocol::DecodedFrame> frames;
            cx::protocol::DecodeError dec_err;
            if (!self->decoder_.feed(self->read_buf_.data(), bytes_transferred, frames, dec_err)) {
                self->metrics_->protocol_errors.fetch_add(1, std::memory_order_relaxed);
                cx::common::Logger::instance().log(cx::common::LogLevel::Warn,
                                                   "frame_decode_error",
                                                   "",
                                                   -1.0,
                                                   "closing",
                                                   {{"session_id", self->session_id_},
                                                    {"code", dec_err.code},
                                                    {"detail", dec_err.message}});
                auto err_json = cx::protocol::make_error_json("", dec_err.code, dec_err.message);
                std::vector<std::uint8_t> raw;
                std::string enc_err;
                if (cx::protocol::encode_frame(err_json, raw, enc_err)) {
                    self->close_after_write_ = true;
                    self->pending_write_bytes_ += raw.size();
                    self->write_queue_.push_back(std::move(raw));
                    if (!self->writing_) {
                        self->do_write();
                    }
                } else {
                    self->close_on_strand(dec_err.code);
                }
                return;
            }

            if (!frames.empty()) {
                self->metrics_->frames_in.fetch_add(frames.size(), std::memory_order_relaxed);
                for (const auto& f : frames) {
                    if (self->closed_) break;
                    self->server_.handle_frame(self, f.json);
                }
            }

            if (!self->closed_ && !self->close_after_write_) {
                self->do_read();
            }
        }));
}

void Session::send_json(const nlohmann::json& msg) {
    std::vector<std::uint8_t> encoded;
    std::string err;
    if (!cx::protocol::encode_frame(msg, encoded, err)) {
        cx::common::Logger::instance().log(cx::common::LogLevel::Error,
                                           "encode_frame_failed",
                                           "",
                                           -1.0,
                                           "dropped",
                                           {{"session_id", session_id_}, {"error", err}});
        return;
    }

    auto self = shared_from_this();
    boost::asio::post(strand_, [self, bytes = std::move(encoded)]() mutable {
        if (self->closed_ || self->close_after_write_) return;

        // Enforce bounded outgoing queue & byte cap (slow-reader protection) once a write is backlogged.
        if (!self->write_queue_.empty() &&
            (self->write_queue_.size() >= self->config_.max_pending_out_frames ||
             self->pending_write_bytes_ + bytes.size() > self->config_.max_pending_out_bytes)) {
            self->metrics_->slow_reader_disconnects.fetch_add(1, std::memory_order_relaxed);
            cx::common::Logger::instance().log(
                cx::common::LogLevel::Warn,
                "slow_reader_disconnect",
                "",
                -1.0,
                "disconnected",
                {{"session_id", self->session_id_},
                 {"user", self->username_},
                 {"queued_frames", self->write_queue_.size()},
                 {"queued_bytes", self->pending_write_bytes_}});
            self->close_on_strand("SLOW_CONSUMER");
            return;
        }

        self->pending_write_bytes_ += bytes.size();
        self->write_queue_.push_back(std::move(bytes));
        if (!self->writing_) {
            self->do_write();
        }
    });
}

void Session::enqueue_replay_json(const nlohmann::json& msg) {
    std::vector<std::uint8_t> encoded;
    std::string err;
    if (!cx::protocol::encode_frame(msg, encoded, err)) {
        return;
    }

    auto self = shared_from_this();
    boost::asio::post(strand_, [self, bytes = std::move(encoded)]() mutable {
        if (self->closed_ || self->close_after_write_) return;
        self->replay_queue_.push_back(std::move(bytes));
        if (!self->writing_ && self->write_queue_.empty() && !self->replay_queue_.empty()) {
            auto next = std::move(self->replay_queue_.front());
            self->replay_queue_.pop_front();
            self->pending_write_bytes_ += next.size();
            self->write_queue_.push_back(std::move(next));
            self->do_write();
        }
    });
}

void Session::send_error(std::string_view request_id,
                         std::string_view code,
                         std::string_view message) {
    send_json(cx::protocol::make_error_json(request_id, code, message));
}

void Session::send_error_and_close(std::string_view request_id,
                                   std::string_view code,
                                   std::string_view message) {
    std::vector<std::uint8_t> encoded;
    std::string err;
    auto frame = cx::protocol::make_error_json(request_id, code, message);
    if (!cx::protocol::encode_frame(frame, encoded, err)) {
        close_with_reason(code);
        return;
    }
    auto self = shared_from_this();
    boost::asio::post(strand_, [self, bytes = std::move(encoded), code_str = std::string(code)]() mutable {
        if (self->closed_) return;
        self->close_after_write_ = true;
        self->pending_write_bytes_ += bytes.size();
        self->write_queue_.push_back(std::move(bytes));
        if (!self->writing_) {
            self->do_write();
        }
    });
}

void Session::do_write() {
    if (closed_ || write_queue_.empty()) {
        writing_ = false;
        return;
    }
    writing_ = true;
    auto self = shared_from_this();
    boost::asio::async_write(
        stream_,
        boost::asio::buffer(write_queue_.front()),
        boost::asio::bind_executor(strand_, [self](const boost::system::error_code& ec,
                                                   std::size_t bytes_written) {
            if (self->closed_) return;
            if (ec) {
                self->close_on_strand("WRITE_ERROR");
                return;
            }
            self->metrics_->frames_out.fetch_add(1, std::memory_order_relaxed);
            self->metrics_->bytes_out.fetch_add(bytes_written, std::memory_order_relaxed);
            if (!self->write_queue_.empty()) {
                self->pending_write_bytes_ -= self->write_queue_.front().size();
                self->write_queue_.pop_front();
            }
            if (!self->write_queue_.empty()) {
                self->do_write();
            } else if (!self->replay_queue_.empty()) {
                auto next = std::move(self->replay_queue_.front());
                self->replay_queue_.pop_front();
                self->pending_write_bytes_ += next.size();
                self->write_queue_.push_back(std::move(next));
                self->do_write();
            } else {
                self->writing_ = false;
                if (self->close_after_write_) {
                    self->close_on_strand("CLOSE_AFTER_WRITE");
                }
            }
        }));
}

void Session::close_with_reason(std::string_view reason) {
    auto self = shared_from_this();
    boost::asio::post(strand_, [self, r = std::string(reason)] { self->close_on_strand(r); });
}

void Session::close_on_strand(std::string_view /*reason*/) {
    if (closed_) return;
    closed_ = true;
    idle_timer_.cancel();
    write_queue_.clear();
    replay_queue_.clear();
    pending_write_bytes_ = 0;

    boost::system::error_code ec;
    stream_.lowest_layer().cancel(ec);
    stream_.lowest_layer().shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
    stream_.lowest_layer().close(ec);

    const std::int64_t uid = user_id_;
    const std::string uname = username_;
    user_id_ = 0;
    username_.clear();
    username_canonical_.clear();

    server_.on_session_closed(session_id_, uid, uname);
}

void Session::set_authenticated(std::int64_t user_id, std::string username, std::string canonical) {
    user_id_ = user_id;
    username_ = std::move(username);
    username_canonical_ = std::move(canonical);
}

void Session::clear_authenticated() {
    user_id_ = 0;
    username_.clear();
    username_canonical_.clear();
}

}  // namespace cx::server
