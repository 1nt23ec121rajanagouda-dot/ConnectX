#pragma once

#include <atomic>
#include <cstdint>
#include <nlohmann/json.hpp>

namespace cx::common {

struct ServerMetrics {
    std::atomic<std::uint64_t> connections_accepted{0};
    std::atomic<std::uint64_t> connections_active{0};
    std::atomic<std::uint64_t> connections_peak{0};
    std::atomic<std::uint64_t> tls_handshake_failures{0};

    std::atomic<std::uint64_t> auth_requests{0};
    std::atomic<std::uint64_t> auth_failures{0};
    std::atomic<std::uint64_t> auth_queue_rejected{0};
    std::atomic<std::uint64_t> auth_latency_us_total{0};

    std::atomic<std::uint64_t> messages_stored{0};
    std::atomic<std::uint64_t> messages_idempotent_hits{0};
    std::atomic<std::uint64_t> broadcasts_sent{0};
    std::atomic<std::uint64_t> deliveries_sent{0};
    std::atomic<std::uint64_t> replays_sent{0};
    std::atomic<std::uint64_t> receipts_updated{0};

    std::atomic<std::uint64_t> frames_in{0};
    std::atomic<std::uint64_t> frames_out{0};
    std::atomic<std::uint64_t> bytes_in{0};
    std::atomic<std::uint64_t> bytes_out{0};

    std::atomic<std::uint64_t> slow_reader_disconnects{0};
    std::atomic<std::uint64_t> rate_limited_requests{0};
    std::atomic<std::uint64_t> protocol_errors{0};

    std::atomic<std::uint64_t> db_commits{0};
    std::atomic<std::uint64_t> db_commit_us_total{0};
    std::atomic<std::uint64_t> db_commit_us_max{0};

    void on_connection_open() {
        connections_accepted.fetch_add(1, std::memory_order_relaxed);
        const auto cur = connections_active.fetch_add(1, std::memory_order_relaxed) + 1;
        auto prev_peak = connections_peak.load(std::memory_order_relaxed);
        while (cur > prev_peak &&
               !connections_peak.compare_exchange_weak(prev_peak, cur, std::memory_order_relaxed)) {
        }
    }

    void on_connection_close() {
        connections_active.fetch_sub(1, std::memory_order_relaxed);
    }

    void record_db_commit_us(std::uint64_t us) {
        db_commits.fetch_add(1, std::memory_order_relaxed);
        db_commit_us_total.fetch_add(us, std::memory_order_relaxed);
        auto prev = db_commit_us_max.load(std::memory_order_relaxed);
        while (us > prev &&
               !db_commit_us_max.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
        }
    }

    [[nodiscard]] nlohmann::json snapshot() const {
        const auto db_cnt = db_commits.load(std::memory_order_relaxed);
        const auto db_tot = db_commit_us_total.load(std::memory_order_relaxed);
        const auto auth_cnt = auth_requests.load(std::memory_order_relaxed);
        const auto auth_tot = auth_latency_us_total.load(std::memory_order_relaxed);

        return nlohmann::json{
            {"connections_accepted", connections_accepted.load(std::memory_order_relaxed)},
            {"connections_active", connections_active.load(std::memory_order_relaxed)},
            {"connections_peak", connections_peak.load(std::memory_order_relaxed)},
            {"tls_handshake_failures", tls_handshake_failures.load(std::memory_order_relaxed)},
            {"auth_requests", auth_cnt},
            {"auth_failures", auth_failures.load(std::memory_order_relaxed)},
            {"auth_queue_rejected", auth_queue_rejected.load(std::memory_order_relaxed)},
            {"auth_avg_ms", auth_cnt > 0 ? static_cast<double>(auth_tot) / (1000.0 * auth_cnt) : 0.0},
            {"messages_stored", messages_stored.load(std::memory_order_relaxed)},
            {"messages_idempotent_hits", messages_idempotent_hits.load(std::memory_order_relaxed)},
            {"broadcasts_sent", broadcasts_sent.load(std::memory_order_relaxed)},
            {"deliveries_sent", deliveries_sent.load(std::memory_order_relaxed)},
            {"replays_sent", replays_sent.load(std::memory_order_relaxed)},
            {"receipts_updated", receipts_updated.load(std::memory_order_relaxed)},
            {"frames_in", frames_in.load(std::memory_order_relaxed)},
            {"frames_out", frames_out.load(std::memory_order_relaxed)},
            {"bytes_in", bytes_in.load(std::memory_order_relaxed)},
            {"bytes_out", bytes_out.load(std::memory_order_relaxed)},
            {"slow_reader_disconnects", slow_reader_disconnects.load(std::memory_order_relaxed)},
            {"rate_limited_requests", rate_limited_requests.load(std::memory_order_relaxed)},
            {"protocol_errors", protocol_errors.load(std::memory_order_relaxed)},
            {"db_commits", db_cnt},
            {"db_avg_commit_ms", db_cnt > 0 ? static_cast<double>(db_tot) / (1000.0 * db_cnt) : 0.0},
            {"db_max_commit_ms", static_cast<double>(db_commit_us_max.load(std::memory_order_relaxed)) / 1000.0}};
    }
};

}  // namespace cx::common
