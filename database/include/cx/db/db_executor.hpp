#pragma once

#include "cx/common/bounded_queue.hpp"
#include "cx/common/metrics.hpp"
#include "cx/common/time_util.hpp"
#include "cx/db/store.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace cx::db {

// Serializes all SQLite read/write work through a dedicated single writer thread,
// eliminating multi-thread SQLITE_BUSY write contention and keeping Asio I/O threads non-blocking.
class DbExecutor {
public:
    DbExecutor(std::shared_ptr<cx::common::ServerMetrics> metrics,
               std::size_t queue_capacity = 2048,
               std::size_t max_batch_size = 32,
               std::chrono::microseconds batch_max_wait = std::chrono::microseconds(250));
    ~DbExecutor();

    DbExecutor(const DbExecutor&) = delete;
    DbExecutor& operator=(const DbExecutor&) = delete;

    bool start(const std::string& db_path, int busy_timeout_ms, std::string& err);
    void stop();

    // Runs `fn(Store&)` as a non-batchable barrier task on the DB thread (flushing any preceding
    // compatible write batch first so linear operation order is strictly preserved).
    template <typename Fn, typename Callback>
    bool submit(boost::asio::any_io_executor reply_exec, Fn&& fn, Callback&& on_done) {
        const std::int64_t enqueue_us = cx::common::steady_now_us();
        QueuedTask op;
        op.kind = BatchKind::Barrier;
        op.enqueue_us = enqueue_us;
        op.barrier_fn = [this,
                         enqueue_us,
                         reply_exec = std::move(reply_exec),
                         fn = std::forward<Fn>(fn),
                         on_done = std::forward<Callback>(on_done)]() mutable {
            const std::int64_t svc_start = cx::common::steady_now_us();
            if (metrics_ && svc_start >= enqueue_us) {
                metrics_->record_db_queue_wait_us(static_cast<std::uint64_t>(svc_start - enqueue_us));
            }
            auto result = fn(store_);
            const std::int64_t svc_end = cx::common::steady_now_us();
            if (metrics_) {
                metrics_->db_ops_completed.fetch_add(1, std::memory_order_relaxed);
                if (svc_end >= svc_start) {
                    const auto dt = static_cast<std::uint64_t>(svc_end - svc_start);
                    metrics_->record_db_task_service_us(dt);
                    metrics_->record_db_commit_us(dt);
                    metrics_->db_worker_busy_us_total.fetch_add(dt, std::memory_order_relaxed);
                }
            }
            boost::asio::post(reply_exec,
                              [on_done = std::move(on_done), result = std::move(result)]() mutable {
                                  on_done(std::move(result));
                              });
        };
        return enqueue_task(std::move(op));
    }

    // Submits a compatible private-message write that can micro-batch with adjacent writes.
    bool submit_private_message(boost::asio::any_io_executor reply_exec,
                                BatchPrivateWrite req,
                                std::function<void(StoredMessageResult)> on_done);

    // Submits a compatible delivered-receipt update that can micro-batch with adjacent writes.
    bool submit_mark_delivered(boost::asio::any_io_executor reply_exec,
                               BatchDeliveredWrite req,
                               std::function<void(BatchDeliveredResult)> on_done);

    // Synchronous helper for startup/tests before or outside async dispatch.
    template <typename Fn>
    auto run_sync(Fn&& fn) {
        return fn(store_);
    }

    [[nodiscard]] std::size_t queue_depth() const { return queue_.size(); }
    [[nodiscard]] std::size_t max_batch_size() const noexcept { return max_batch_size_; }

private:
    enum class BatchKind : std::uint8_t {
        Barrier = 0,
        PrivateMessage = 1,
        MarkDelivered = 2
    };

    struct QueuedTask {
        BatchKind kind = BatchKind::Barrier;
        std::int64_t enqueue_us = 0;
        boost::asio::any_io_executor reply_exec;
        BatchPrivateWrite priv_req;
        std::function<void(StoredMessageResult)> on_priv_done;
        BatchDeliveredWrite deliv_req;
        std::function<void(BatchDeliveredResult)> on_deliv_done;
        std::function<void()> barrier_fn;
    };

    bool enqueue_task(QueuedTask task);
    void worker_loop();

    Store store_;
    std::shared_ptr<cx::common::ServerMetrics> metrics_;
    cx::common::BoundedQueue<QueuedTask> queue_;
    const std::size_t max_batch_size_;
    const std::chrono::microseconds batch_max_wait_;
    std::thread worker_;
    bool running_ = false;
};

}  // namespace cx::db
