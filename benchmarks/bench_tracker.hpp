#pragma once

#include "cx/client/client_core.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cx::bench {

struct BenchOptions {
    int connections = 100;
    int active_senders = 20;
    int warmup_sec = 2;
    int duration_sec = 5;
    int drain_sec = 2;
    int msg_bytes = 128;
    int rate_per_sec = 500;
    int io_threads = 4;
    int auth_workers = 4;
    bool external_server = false;
    std::string server_bin;
    std::string json_out;
};

inline bool parse_int_arg(const std::string& val, int& out) {
    if (val.empty()) return false;
    try {
        std::size_t pos = 0;
        const int parsed = std::stoi(val, &pos);
        if (pos != val.size()) return false;
        out = parsed;
        return true;
    } catch (...) {
        return false;
    }
}

inline bool parse_bench_args(int argc,
                             char* argv[],
                             BenchOptions& opt,
                             std::string& err,
                             bool& show_help) {
    show_help = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            show_help = true;
            return true;
        }
        auto need = [&](const char* flag, std::string& out_val) -> bool {
            if (i + 1 >= argc) {
                err = std::string("Missing value for ") + flag;
                return false;
            }
            out_val = argv[++i];
            return true;
        };

        std::string val;
        if (arg == "--connections") {
            if (!need("--connections", val) || !parse_int_arg(val, opt.connections)) {
                err = "Invalid integer for --connections";
                return false;
            }
        } else if (arg == "--active-senders") {
            if (!need("--active-senders", val) || !parse_int_arg(val, opt.active_senders)) {
                err = "Invalid integer for --active-senders";
                return false;
            }
        } else if (arg == "--warmup-sec") {
            if (!need("--warmup-sec", val) || !parse_int_arg(val, opt.warmup_sec)) {
                err = "Invalid integer for --warmup-sec";
                return false;
            }
        } else if (arg == "--duration-sec") {
            if (!need("--duration-sec", val) || !parse_int_arg(val, opt.duration_sec)) {
                err = "Invalid integer for --duration-sec";
                return false;
            }
        } else if (arg == "--drain-sec") {
            if (!need("--drain-sec", val) || !parse_int_arg(val, opt.drain_sec)) {
                err = "Invalid integer for --drain-sec";
                return false;
            }
        } else if (arg == "--msg-bytes") {
            if (!need("--msg-bytes", val) || !parse_int_arg(val, opt.msg_bytes)) {
                err = "Invalid integer for --msg-bytes";
                return false;
            }
        } else if (arg == "--rate-per-sec") {
            if (!need("--rate-per-sec", val) || !parse_int_arg(val, opt.rate_per_sec)) {
                err = "Invalid integer for --rate-per-sec";
                return false;
            }
        } else if (arg == "--io-threads") {
            if (!need("--io-threads", val) || !parse_int_arg(val, opt.io_threads)) {
                err = "Invalid integer for --io-threads";
                return false;
            }
        } else if (arg == "--auth-workers") {
            if (!need("--auth-workers", val) || !parse_int_arg(val, opt.auth_workers)) {
                err = "Invalid integer for --auth-workers";
                return false;
            }
        } else if (arg == "--json-out") {
            if (!need("--json-out", opt.json_out) || opt.json_out.empty()) {
                err = "Invalid --json-out path";
                return false;
            }
        } else if (arg == "--external-server") {
            opt.external_server = true;
        } else if (arg == "--server-bin") {
            if (!need("--server-bin", opt.server_bin) || opt.server_bin.empty()) {
                err = "Invalid --server-bin path";
                return false;
            }
            opt.external_server = true;
        } else {
            err = "Unknown argument: " + arg;
            return false;
        }
    }

    if (opt.connections < 2 || opt.connections > 100000) {
        err = "--connections must be between 2 and 100000";
        return false;
    }
    if (opt.active_senders < 1 || opt.active_senders >= opt.connections) {
        err = "--active-senders must be between 1 and connections - 1";
        return false;
    }
    if (opt.warmup_sec < 0 || opt.warmup_sec > 3600) {
        err = "--warmup-sec must be between 0 and 3600";
        return false;
    }
    if (opt.duration_sec < 1 || opt.duration_sec > 86400) {
        err = "--duration-sec must be between 1 and 86400";
        return false;
    }
    if (opt.drain_sec < 0 || opt.drain_sec > 3600) {
        err = "--drain-sec must be between 0 and 3600";
        return false;
    }
    if (opt.msg_bytes < 16 || opt.msg_bytes > 4096) {
        err = "--msg-bytes must be between 16 and 4096";
        return false;
    }
    if (opt.rate_per_sec < 1 || opt.rate_per_sec > 1000000) {
        err = "--rate-per-sec must be between 1 and 1000000";
        return false;
    }
    if (opt.io_threads < 1 || opt.io_threads > 128) {
        err = "--io-threads must be between 1 and 128";
        return false;
    }
    if (opt.auth_workers < 1 || opt.auth_workers > 128) {
        err = "--auth-workers must be between 1 and 128";
        return false;
    }
    return true;
}

enum class BenchPhase { Setup, Warmup, TimedWindow, Drain, Closed };

inline double compute_percentile(std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    const double idx = p * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(idx));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(idx));
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

struct AttemptRecord {
    int sender_idx = 0;
    int target_idx = 0;
    int second_bucket = 0;
    std::string expected_sender;
    std::string expected_recipient;
    std::int64_t scheduled_ns = 0;
    std::int64_t sent_ns = 0;

    bool ack_received = false;
    bool ack_ok = false;
    std::string ack_error_code;
    std::int64_t server_message_id = 0;

    bool delivered = false;
    std::uint32_t delivery_count = 0;
    std::int64_t delivered_ns = 0;
    bool receipt_delivered = false;
};

struct PerSecondStats {
    std::uint64_t offered = 0;
    std::uint64_t acked_ok = 0;
    std::uint64_t delivered = 0;
    std::uint64_t errors = 0;
    std::vector<double> latencies_ms;
};

struct ErrorBreakdown {
    std::uint64_t setup = 0;
    std::uint64_t warmup = 0;
    std::uint64_t timed_window = 0;
    std::uint64_t drain = 0;

    std::uint64_t server_busy = 0;
    std::uint64_t timeout = 0;
    std::uint64_t disconnected = 0;
    std::uint64_t not_connected = 0;
    std::uint64_t sqlite_error = 0;
    std::uint64_t validation = 0;
    std::uint64_t rate_limited = 0;
    std::uint64_t other = 0;

    void record(BenchPhase phase, const std::string& code, bool is_transport) {
        switch (phase) {
            case BenchPhase::Setup:
                ++setup;
                break;
            case BenchPhase::Warmup:
                ++warmup;
                break;
            case BenchPhase::TimedWindow:
                ++timed_window;
                break;
            case BenchPhase::Drain:
            case BenchPhase::Closed:
                ++drain;
                break;
        }
        if (code == "SERVER_BUSY") {
            ++server_busy;
        } else if (code == "TIMEOUT") {
            ++timeout;
        } else if (code == "CONNECTION_LOST" || code == "DISCONNECTED") {
            ++disconnected;
        } else if (code == "NOT_CONNECTED") {
            ++not_connected;
        } else if (code == "DB_ERROR" || code == "INTERNAL_ERROR") {
            ++sqlite_error;
        } else if (code == "VALIDATION_ERROR" || code == "FRAME_TOO_LARGE") {
            ++validation;
        } else if (code == "RATE_LIMITED") {
            ++rate_limited;
        } else if (is_transport) {
            ++disconnected;
        } else {
            ++other;
        }
    }

    [[nodiscard]] nlohmann::json to_json() const {
        return nlohmann::json{
            {"by_phase",
             {{"setup", setup}, {"warmup", warmup}, {"timed_window", timed_window}, {"drain", drain}}},
            {"by_reason",
             {{"server_busy", server_busy},
              {"timeout", timeout},
              {"disconnected", disconnected},
              {"not_connected", not_connected},
              {"sqlite_error", sqlite_error},
              {"validation", validation},
              {"rate_limited", rate_limited},
              {"other", other}}}};
    }
};

struct BenchSummary {
    bool passed = false;
    std::uint64_t offered_count = 0;
    std::uint64_t committed_count = 0;
    std::uint64_t unique_deliveries = 0;
    std::uint64_t receipts_confirmed = 0;
    std::uint64_t timed_window_acked_ok = 0;
    std::uint64_t timed_window_delivered = 0;
    std::uint64_t drain_additional_acks = 0;
    std::uint64_t drain_additional_deliveries = 0;
    std::uint64_t pending_acks_at_deadline = 0;
    std::uint64_t pending_deliveries_at_deadline = 0;
    std::uint64_t pending_acks_after_drain = 0;
    std::uint64_t missing_deliveries_after_drain = 0;
    std::uint64_t unacknowledged_requests = 0;
    std::uint64_t outstanding_receipts = 0;
    std::uint64_t wrong_recipients = 0;
    std::uint64_t unexpected_messages = 0;
    std::uint64_t duplicates_before_dedup = 0;
    std::uint64_t duplicates_after_dedup = 0;
    std::uint64_t errors = 0;
    double p50_latency_ms = 0.0;
    double p95_latency_ms = 0.0;
    double p99_latency_ms = 0.0;
    double sched_lateness_p50_ms = 0.0;
    double sched_lateness_p95_ms = 0.0;
    double sched_lateness_max_ms = 0.0;
    nlohmann::json per_second = nlohmann::json::array();
    nlohmann::json error_breakdown;
    std::uint64_t warmup_offered = 0;
    std::uint64_t warmup_acked_ok = 0;
    std::uint64_t warmup_delivered = 0;
    std::uint64_t warmup_errors = 0;
    std::uint64_t post_cutoff_acks = 0;
    std::uint64_t post_cutoff_deliveries = 0;
    std::uint64_t post_cutoff_receipts = 0;
};

class BenchTracker {
public:
    explicit BenchTracker(int duration_sec, std::size_t expected_attempts)
        : per_second_(static_cast<std::size_t>(std::max(1, duration_sec))) {
        attempts_.reserve(expected_attempts + 256);
    }

    void set_phase(BenchPhase p) noexcept { phase_.store(p, std::memory_order_release); }
    [[nodiscard]] BenchPhase phase() const noexcept { return phase_.load(std::memory_order_acquire); }

    void record_setup_error(const std::string& code, bool is_transport) {
        std::lock_guard<std::mutex> lock(mu_);
        err_breakdown_.record(BenchPhase::Setup, code, is_transport);
    }

    void record_warmup_offered() {
        std::lock_guard<std::mutex> lock(mu_);
        ++warmup_offered_;
    }

    void on_warmup_ack(const cx::client::RpcResponse& r) {
        std::lock_guard<std::mutex> lock(mu_);
        if (r.ok) {
            ++warmup_acked_ok_;
        } else {
            ++warmup_errors_;
            err_breakdown_.record(BenchPhase::Warmup, r.code, r.transport_error);
        }
    }

    std::uint64_t register_attempt(int sender_idx,
                                   int target_idx,
                                   std::string expected_sender,
                                   std::string expected_recipient,
                                   int second_bucket,
                                   std::int64_t scheduled_ns,
                                   std::int64_t sent_ns) {
        std::lock_guard<std::mutex> lock(mu_);
        const std::uint64_t id = attempts_.size();
        const int sec = std::clamp(second_bucket, 0, static_cast<int>(per_second_.size()) - 1);
        AttemptRecord rec;
        rec.sender_idx = sender_idx;
        rec.target_idx = target_idx;
        rec.second_bucket = sec;
        rec.expected_sender = std::move(expected_sender);
        rec.expected_recipient = std::move(expected_recipient);
        rec.scheduled_ns = scheduled_ns;
        rec.sent_ns = sent_ns;
        attempts_.push_back(std::move(rec));
        ++per_second_[static_cast<std::size_t>(sec)].offered;
        const double lateness_ms =
            sent_ns > scheduled_ns ? static_cast<double>(sent_ns - scheduled_ns) / 1e6 : 0.0;
        sched_lateness_ms_.push_back(lateness_ms);
        return id;
    }

    void on_ack(std::uint64_t attempt_id, const cx::client::RpcResponse& r, std::int64_t /*now_ns*/) {
        const auto cur_phase = phase();
        std::lock_guard<std::mutex> lock(mu_);
        if (cur_phase == BenchPhase::Closed) {
            ++post_cutoff_acks_;
            return;
        }
        if (attempt_id >= attempts_.size()) {
            ++unexpected_messages_;
            return;
        }
        AttemptRecord& rec = attempts_[attempt_id];
        if (rec.ack_received) {
            return;
        }
        rec.ack_received = true;
        if (r.ok) {
            rec.ack_ok = true;
            ++acked_ok_total_;
            ++per_second_[static_cast<std::size_t>(rec.second_bucket)].acked_ok;
            const std::int64_t mid = r.payload.value("message_id", std::int64_t{0});
            if (mid > 0) {
                rec.server_message_id = mid;
                msg_id_to_attempt_[mid] = attempt_id;
                if (unmatched_receipt_msg_ids_.erase(mid) > 0 && !rec.receipt_delivered) {
                    rec.receipt_delivered = true;
                    ++receipts_confirmed_;
                }
            }
        } else {
            rec.ack_ok = false;
            rec.ack_error_code = r.code;
            ++timed_plus_drain_errors_;
            ++per_second_[static_cast<std::size_t>(rec.second_bucket)].errors;
            err_breakdown_.record(cur_phase, r.code, r.transport_error);
        }
    }

    void on_delivery(int receiver_idx,
                     const nlohmann::json& msg,
                     std::int64_t now_ns,
                     bool duplicate_before_dedup_event) {
        const auto cur_phase = phase();
        const std::string cid = msg.value("client_message_id", "");
        if (cid.rfind("warm-", 0) == 0) {
            if (!duplicate_before_dedup_event) {
                std::lock_guard<std::mutex> lock(mu_);
                ++warmup_delivered_;
            }
            return;
        }

        std::lock_guard<std::mutex> lock(mu_);
        if (cur_phase == BenchPhase::Closed) {
            ++post_cutoff_deliveries_;
            return;
        }
        if (duplicate_before_dedup_event) {
            ++duplicates_before_dedup_;
            return;
        }
        if (cid.rfind("meas-", 0) != 0) {
            ++unexpected_messages_;
            return;
        }
        std::uint64_t attempt_id = 0;
        try {
            const std::string num = cid.substr(5);
            std::size_t pos = 0;
            attempt_id = std::stoull(num, &pos);
            if (pos != num.size()) {
                ++unexpected_messages_;
                return;
            }
        } catch (...) {
            ++unexpected_messages_;
            return;
        }
        if (attempt_id >= attempts_.size()) {
            ++unexpected_messages_;
            return;
        }

        AttemptRecord& rec = attempts_[attempt_id];
        ++rec.delivery_count;
        if (rec.delivery_count > 1) {
            ++duplicates_before_dedup_;
            ++duplicates_after_dedup_;
            return;
        }

        const std::string from = msg.value("from", "");
        const std::string to = msg.value("to", "");
        if (receiver_idx != rec.target_idx || from != rec.expected_sender ||
            to != rec.expected_recipient) {
            ++wrong_recipients_;
            return;
        }

        const std::int64_t mid = msg.value("message_id", std::int64_t{0});
        rec.delivered = true;
        rec.delivered_ns = now_ns;
        if (mid > 0) {
            if (rec.server_message_id == 0) {
                rec.server_message_id = mid;
            }
            msg_id_to_attempt_[mid] = attempt_id;
            if (unmatched_receipt_msg_ids_.erase(mid) > 0 && !rec.receipt_delivered) {
                rec.receipt_delivered = true;
                ++receipts_confirmed_;
            }
        }

        const double lat_ms = static_cast<double>(now_ns - rec.sent_ns) / 1e6;
        latencies_ms_.push_back(lat_ms);
        ++delivered_total_;
        auto& ps = per_second_[static_cast<std::size_t>(rec.second_bucket)];
        ++ps.delivered;
        ps.latencies_ms.push_back(lat_ms);
    }

    void on_receipt_update(const nlohmann::json& r) {
        const auto cur_phase = phase();
        std::lock_guard<std::mutex> lock(mu_);
        if (cur_phase == BenchPhase::Closed) {
            ++post_cutoff_receipts_;
            return;
        }
        if (r.value("status", "") != "DELIVERED") {
            return;
        }
        const std::int64_t mid = r.value("message_id", std::int64_t{0});
        if (mid <= 0) return;

        auto it = msg_id_to_attempt_.find(mid);
        if (it != msg_id_to_attempt_.end()) {
            AttemptRecord& rec = attempts_[it->second];
            if (!rec.receipt_delivered) {
                rec.receipt_delivered = true;
                ++receipts_confirmed_;
            }
        } else {
            unmatched_receipt_msg_ids_.insert(mid);
        }
    }

    void snapshot_at_deadline() {
        std::lock_guard<std::mutex> lock(mu_);
        timed_window_acked_ok_ = acked_ok_total_;
        timed_window_delivered_ = delivered_total_;
        timed_window_errors_ = timed_plus_drain_errors_;
        const std::uint64_t total = attempts_.size();
        pending_acks_at_deadline_ =
            total >= (timed_window_acked_ok_ + timed_window_errors_)
                ? (total - timed_window_acked_ok_ - timed_window_errors_)
                : 0;
        pending_deliveries_at_deadline_ =
            total >= (timed_window_delivered_ + timed_window_errors_)
                ? (total - timed_window_delivered_ - timed_window_errors_)
                : 0;
    }

    BenchSummary finalize() {
        set_phase(BenchPhase::Closed);
        std::lock_guard<std::mutex> lock(mu_);
        BenchSummary s;
        s.offered_count = attempts_.size();
        s.committed_count = acked_ok_total_;
        s.unique_deliveries = delivered_total_;
        s.receipts_confirmed = receipts_confirmed_;
        s.timed_window_acked_ok = timed_window_acked_ok_;
        s.timed_window_delivered = timed_window_delivered_;
        s.drain_additional_acks =
            acked_ok_total_ >= timed_window_acked_ok_ ? (acked_ok_total_ - timed_window_acked_ok_) : 0;
        s.drain_additional_deliveries =
            delivered_total_ >= timed_window_delivered_ ? (delivered_total_ - timed_window_delivered_)
                                                        : 0;
        s.pending_acks_at_deadline = pending_acks_at_deadline_;
        s.pending_deliveries_at_deadline = pending_deliveries_at_deadline_;

        for (const auto& rec : attempts_) {
            if (!rec.ack_received) {
                ++s.unacknowledged_requests;
            }
            if (rec.ack_ok && !rec.delivered) {
                ++s.missing_deliveries_after_drain;
            }
            if (rec.delivered && !rec.receipt_delivered) {
                ++s.outstanding_receipts;
            }
        }
        s.pending_acks_after_drain = s.unacknowledged_requests;
        s.wrong_recipients = wrong_recipients_;
        s.unexpected_messages = unexpected_messages_;
        s.duplicates_before_dedup = duplicates_before_dedup_;
        s.duplicates_after_dedup = duplicates_after_dedup_;
        s.errors = timed_plus_drain_errors_ + s.unacknowledged_requests;
        s.error_breakdown = err_breakdown_.to_json();
        s.error_breakdown["unacknowledged_requests"] = s.unacknowledged_requests;

        auto lats = latencies_ms_;
        std::sort(lats.begin(), lats.end());
        s.p50_latency_ms = compute_percentile(lats, 0.50);
        s.p95_latency_ms = compute_percentile(lats, 0.95);
        s.p99_latency_ms = compute_percentile(lats, 0.99);

        auto sched = sched_lateness_ms_;
        std::sort(sched.begin(), sched.end());
        s.sched_lateness_p50_ms = compute_percentile(sched, 0.50);
        s.sched_lateness_p95_ms = compute_percentile(sched, 0.95);
        s.sched_lateness_max_ms = sched.empty() ? 0.0 : sched.back();

        for (std::size_t sec = 0; sec < per_second_.size(); ++sec) {
            auto ps_lats = per_second_[sec].latencies_ms;
            std::sort(ps_lats.begin(), ps_lats.end());
            s.per_second.push_back({
                {"sec", sec + 1},
                {"offered", per_second_[sec].offered},
                {"acked_ok", per_second_[sec].acked_ok},
                {"delivered", per_second_[sec].delivered},
                {"errors", per_second_[sec].errors},
                {"p50_ms", compute_percentile(ps_lats, 0.50)},
                {"p95_ms", compute_percentile(ps_lats, 0.95)},
                {"p99_ms", compute_percentile(ps_lats, 0.99)},
            });
        }

        s.warmup_offered = warmup_offered_;
        s.warmup_acked_ok = warmup_acked_ok_;
        s.warmup_delivered = warmup_delivered_;
        s.warmup_errors = warmup_errors_;
        s.post_cutoff_acks = post_cutoff_acks_;
        s.post_cutoff_deliveries = post_cutoff_deliveries_;
        s.post_cutoff_receipts = post_cutoff_receipts_;

        s.passed = (s.offered_count > 0) && (timed_plus_drain_errors_ == 0) &&
                   (s.unacknowledged_requests == 0) && (s.committed_count == s.offered_count) &&
                   (s.unique_deliveries == s.offered_count) &&
                   (s.missing_deliveries_after_drain == 0) && (s.wrong_recipients == 0) &&
                   (s.unexpected_messages == 0) && (s.duplicates_after_dedup == 0) &&
                   (s.outstanding_receipts == 0);
        return s;
    }

private:
    std::atomic<BenchPhase> phase_{BenchPhase::Setup};
    std::mutex mu_;
    std::vector<AttemptRecord> attempts_;
    std::unordered_map<std::int64_t, std::uint64_t> msg_id_to_attempt_;
    std::unordered_set<std::int64_t> unmatched_receipt_msg_ids_;
    std::vector<PerSecondStats> per_second_;
    std::vector<double> latencies_ms_;
    std::vector<double> sched_lateness_ms_;
    ErrorBreakdown err_breakdown_;

    std::uint64_t acked_ok_total_ = 0;
    std::uint64_t delivered_total_ = 0;
    std::uint64_t receipts_confirmed_ = 0;
    std::uint64_t timed_plus_drain_errors_ = 0;

    std::uint64_t timed_window_acked_ok_ = 0;
    std::uint64_t timed_window_delivered_ = 0;
    std::uint64_t timed_window_errors_ = 0;
    std::uint64_t pending_acks_at_deadline_ = 0;
    std::uint64_t pending_deliveries_at_deadline_ = 0;

    std::uint64_t wrong_recipients_ = 0;
    std::uint64_t unexpected_messages_ = 0;
    std::uint64_t duplicates_before_dedup_ = 0;
    std::uint64_t duplicates_after_dedup_ = 0;

    std::uint64_t warmup_offered_ = 0;
    std::uint64_t warmup_acked_ok_ = 0;
    std::uint64_t warmup_delivered_ = 0;
    std::uint64_t warmup_errors_ = 0;
    std::uint64_t post_cutoff_acks_ = 0;
    std::uint64_t post_cutoff_deliveries_ = 0;
    std::uint64_t post_cutoff_receipts_ = 0;
};

}  // namespace cx::bench
