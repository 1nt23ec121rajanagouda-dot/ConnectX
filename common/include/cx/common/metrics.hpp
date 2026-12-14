#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <nlohmann/json.hpp>

namespace cx::common {

// Lock-free fixed-bucket microsecond histogram.
struct LatencyHistogram {
    static constexpr std::size_t kNumBuckets = 14;
    // Upper bounds in microseconds: 50, 100, 250, 500, 1k, 2k, 5k, 10k, 25k, 50k, 100k, 250k, 1M, +inf
    static constexpr std::array<std::uint64_t, kNumBuckets - 1> kBoundsUs = {
        50, 100, 250, 500, 1000, 2000, 5000, 10000, 25000, 50000, 100000, 250000, 1000000};

    std::array<std::atomic<std::uint64_t>, kNumBuckets> buckets{};

    void record_us(std::uint64_t us) noexcept {
        std::size_t idx = kNumBuckets - 1;
        for (std::size_t i = 0; i < kBoundsUs.size(); ++i) {
            if (us <= kBoundsUs[i]) {
                idx = i;
                break;
            }
        }
        buckets[idx].fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] nlohmann::json to_json() const {
        static constexpr std::array<const char*, kNumBuckets> kLabels = {
            "<=50us",  "<=100us", "<=250us", "<=500us", "<=1ms",   "<=2ms",   "<=5ms",
            "<=10ms",  "<=25ms",  "<=50ms",  "<=100ms", "<=250ms", "<=1000ms", ">1000ms"};
        nlohmann::json j = nlohmann::json::object();
        for (std::size_t i = 0; i < kNumBuckets; ++i) {
            const auto cnt = buckets[i].load(std::memory_order_relaxed);
            if (cnt > 0) {
                j[kLabels[i]] = cnt;
            }
        }
        return j;
    }
};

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

    // Legacy counters preserved for backward compatibility:
    // Note: `db_commits` counts total DB executor tasks/batches executed; `db_commit_us_*`
    // measures full worker task execution time. Use `db_tx_*` and `db_task_service_*` below
    // for isolated transaction commit vs. queue wait vs. worker service times.
    std::atomic<std::uint64_t> db_commits{0};
    std::atomic<std::uint64_t> db_commit_us_total{0};
    std::atomic<std::uint64_t> db_commit_us_max{0};

    // Detailed DB executor & store instrumentation
    std::atomic<std::uint64_t> db_queue_submitted{0};
    std::atomic<std::uint64_t> db_queue_rejected{0};
    std::atomic<std::uint64_t> db_queue_high_water{0};
    std::atomic<std::uint64_t> db_ops_completed{0};

    std::atomic<std::uint64_t> db_queue_wait_us_total{0};
    std::atomic<std::uint64_t> db_queue_wait_us_max{0};
    LatencyHistogram db_queue_wait_hist;

    std::atomic<std::uint64_t> db_task_service_us_total{0};
    std::atomic<std::uint64_t> db_task_service_us_max{0};
    LatencyHistogram db_task_service_hist;

    std::atomic<std::uint64_t> db_tx_commits{0};
    std::atomic<std::uint64_t> db_tx_commit_us_total{0};
    std::atomic<std::uint64_t> db_tx_commit_us_max{0};
    LatencyHistogram db_tx_commit_hist;

    std::atomic<std::uint64_t> db_worker_busy_us_total{0};
    std::atomic<std::uint64_t> db_batches_executed{0};
    std::atomic<std::uint64_t> db_batch_ops_total{0};
    std::atomic<std::uint64_t> db_batch_max_size{0};

    // Operation-level server dispatch & rejection breakdown
    std::atomic<std::uint64_t> db_send_private_ok{0};
    std::atomic<std::uint64_t> db_send_private_rejected{0};
    std::atomic<std::uint64_t> db_send_private_errors{0};

    std::atomic<std::uint64_t> db_ack_delivered_frames{0};
    std::atomic<std::uint64_t> db_ack_delivered_ok{0};
    std::atomic<std::uint64_t> db_ack_delivered_rejected{0};
    std::atomic<std::uint64_t> db_ack_delivered_errors{0};

    std::atomic<std::uint64_t> db_other_ops_ok{0};
    std::atomic<std::uint64_t> db_other_ops_rejected{0};
    std::atomic<std::uint64_t> db_other_ops_errors{0};

    static void update_max(std::atomic<std::uint64_t>& target, std::uint64_t val) noexcept {
        auto prev = target.load(std::memory_order_relaxed);
        while (val > prev &&
               !target.compare_exchange_weak(prev, val, std::memory_order_relaxed)) {
        }
    }

    void on_connection_open() {
        connections_accepted.fetch_add(1, std::memory_order_relaxed);
        const auto cur = connections_active.fetch_add(1, std::memory_order_relaxed) + 1;
        update_max(connections_peak, cur);
    }

    void on_connection_close() {
        connections_active.fetch_sub(1, std::memory_order_relaxed);
    }

    void record_db_commit_us(std::uint64_t us) {
        db_commits.fetch_add(1, std::memory_order_relaxed);
        db_commit_us_total.fetch_add(us, std::memory_order_relaxed);
        update_max(db_commit_us_max, us);
    }

    void record_db_queue_depth(std::uint64_t depth) {
        update_max(db_queue_high_water, depth);
    }

    void record_db_queue_wait_us(std::uint64_t us) {
        db_queue_wait_us_total.fetch_add(us, std::memory_order_relaxed);
        update_max(db_queue_wait_us_max, us);
        db_queue_wait_hist.record_us(us);
    }

    void record_db_task_service_us(std::uint64_t us) {
        db_task_service_us_total.fetch_add(us, std::memory_order_relaxed);
        update_max(db_task_service_us_max, us);
        db_task_service_hist.record_us(us);
    }

    void record_db_tx_commit_us(std::uint64_t us) {
        db_tx_commits.fetch_add(1, std::memory_order_relaxed);
        db_tx_commit_us_total.fetch_add(us, std::memory_order_relaxed);
        update_max(db_tx_commit_us_max, us);
        db_tx_commit_hist.record_us(us);
    }

    void record_db_batch(std::uint64_t op_count) {
        db_batches_executed.fetch_add(1, std::memory_order_relaxed);
        db_batch_ops_total.fetch_add(op_count, std::memory_order_relaxed);
        update_max(db_batch_max_size, op_count);
    }

    [[nodiscard]] nlohmann::json snapshot() const {
        const auto db_cnt = db_commits.load(std::memory_order_relaxed);
        const auto db_tot = db_commit_us_total.load(std::memory_order_relaxed);
        const auto auth_cnt = auth_requests.load(std::memory_order_relaxed);
        const auto auth_tot = auth_latency_us_total.load(std::memory_order_relaxed);
        const auto ops_done = db_ops_completed.load(std::memory_order_relaxed);
        const auto q_wait_tot = db_queue_wait_us_total.load(std::memory_order_relaxed);
        const auto svc_tot = db_task_service_us_total.load(std::memory_order_relaxed);
        const auto tx_cnt = db_tx_commits.load(std::memory_order_relaxed);
        const auto tx_tot = db_tx_commit_us_total.load(std::memory_order_relaxed);
        const auto batches = db_batches_executed.load(std::memory_order_relaxed);
        const auto batch_ops = db_batch_ops_total.load(std::memory_order_relaxed);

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
            {"db_max_commit_ms", static_cast<double>(db_commit_us_max.load(std::memory_order_relaxed)) / 1000.0},
            {"db_queue_submitted", db_queue_submitted.load(std::memory_order_relaxed)},
            {"db_queue_rejected", db_queue_rejected.load(std::memory_order_relaxed)},
            {"db_queue_high_water", db_queue_high_water.load(std::memory_order_relaxed)},
            {"db_ops_completed", ops_done},
            {"db_avg_queue_wait_ms", ops_done > 0 ? static_cast<double>(q_wait_tot) / (1000.0 * ops_done) : 0.0},
            {"db_max_queue_wait_ms", static_cast<double>(db_queue_wait_us_max.load(std::memory_order_relaxed)) / 1000.0},
            {"db_queue_wait_hist", db_queue_wait_hist.to_json()},
            {"db_avg_service_ms", ops_done > 0 ? static_cast<double>(svc_tot) / (1000.0 * ops_done) : 0.0},
            {"db_max_service_ms", static_cast<double>(db_task_service_us_max.load(std::memory_order_relaxed)) / 1000.0},
            {"db_service_hist", db_task_service_hist.to_json()},
            {"db_tx_commits", tx_cnt},
            {"db_tx_avg_commit_ms", tx_cnt > 0 ? static_cast<double>(tx_tot) / (1000.0 * tx_cnt) : 0.0},
            {"db_tx_max_commit_ms", static_cast<double>(db_tx_commit_us_max.load(std::memory_order_relaxed)) / 1000.0},
            {"db_tx_commit_hist", db_tx_commit_hist.to_json()},
            {"db_worker_busy_ms", static_cast<double>(db_worker_busy_us_total.load(std::memory_order_relaxed)) / 1000.0},
            {"db_batches_executed", batches},
            {"db_batch_avg_size", batches > 0 ? static_cast<double>(batch_ops) / static_cast<double>(batches) : 0.0},
            {"db_batch_max_size", db_batch_max_size.load(std::memory_order_relaxed)},
            {"db_send_private_ok", db_send_private_ok.load(std::memory_order_relaxed)},
            {"db_send_private_rejected", db_send_private_rejected.load(std::memory_order_relaxed)},
            {"db_send_private_errors", db_send_private_errors.load(std::memory_order_relaxed)},
            {"db_ack_delivered_frames", db_ack_delivered_frames.load(std::memory_order_relaxed)},
            {"db_ack_delivered_ok", db_ack_delivered_ok.load(std::memory_order_relaxed)},
            {"db_ack_delivered_rejected", db_ack_delivered_rejected.load(std::memory_order_relaxed)},
            {"db_ack_delivered_errors", db_ack_delivered_errors.load(std::memory_order_relaxed)},
            {"db_other_ops_ok", db_other_ops_ok.load(std::memory_order_relaxed)},
            {"db_other_ops_rejected", db_other_ops_rejected.load(std::memory_order_relaxed)},
            {"db_other_ops_errors", db_other_ops_errors.load(std::memory_order_relaxed)}};
    }
};

}  // namespace cx::common
