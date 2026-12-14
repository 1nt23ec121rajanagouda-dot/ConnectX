#include "cx/db/db_executor.hpp"

#include "cx/common/time_util.hpp"

namespace cx::db {

DbExecutor::DbExecutor(std::shared_ptr<cx::common::ServerMetrics> metrics,
                       std::size_t queue_capacity,
                       std::size_t max_batch_size,
                       std::chrono::microseconds batch_max_wait)
    : metrics_(std::move(metrics)),
      queue_(queue_capacity),
      max_batch_size_(max_batch_size > 0 ? max_batch_size : 1),
      batch_max_wait_(batch_max_wait) {}

DbExecutor::~DbExecutor() {
    stop();
}

bool DbExecutor::start(const std::string& db_path, int busy_timeout_ms, std::string& err) {
    if (running_) return true;
    store_.set_metrics(metrics_.get());
    if (!store_.open_and_migrate(db_path, busy_timeout_ms, err)) {
        return false;
    }
    running_ = true;
    worker_ = std::thread([this] { worker_loop(); });
    return true;
}

void DbExecutor::stop() {
    if (!running_) {
        store_.close();
        return;
    }
    queue_.close();
    if (worker_.joinable()) {
        worker_.join();
    }
    running_ = false;
    store_.close();
}

bool DbExecutor::enqueue_task(QueuedTask task) {
    if (metrics_) {
        metrics_->db_queue_submitted.fetch_add(1, std::memory_order_relaxed);
    }
    std::size_t new_depth = 0;
    if (!queue_.try_push(std::move(task), &new_depth)) {
        if (metrics_) {
            metrics_->db_queue_rejected.fetch_add(1, std::memory_order_relaxed);
        }
        return false;
    }
    if (metrics_) {
        metrics_->record_db_queue_depth(static_cast<std::uint64_t>(new_depth));
    }
    return true;
}

bool DbExecutor::submit_private_message(boost::asio::any_io_executor reply_exec,
                                        BatchPrivateWrite req,
                                        std::function<void(StoredMessageResult)> on_done) {
    QueuedTask op;
    op.kind = BatchKind::PrivateMessage;
    op.enqueue_us = cx::common::steady_now_us();
    op.reply_exec = std::move(reply_exec);
    op.priv_req = std::move(req);
    op.on_priv_done = std::move(on_done);
    return enqueue_task(std::move(op));
}

bool DbExecutor::submit_mark_delivered(boost::asio::any_io_executor reply_exec,
                                       BatchDeliveredWrite req,
                                       std::function<void(BatchDeliveredResult)> on_done) {
    QueuedTask op;
    op.kind = BatchKind::MarkDelivered;
    op.enqueue_us = cx::common::steady_now_us();
    op.reply_exec = std::move(reply_exec);
    op.deliv_req = std::move(req);
    op.on_deliv_done = std::move(on_done);
    return enqueue_task(std::move(op));
}

void DbExecutor::worker_loop() {
    std::vector<QueuedTask> batch;
    batch.reserve(max_batch_size_);
    std::vector<BatchWriteItem> items;
    items.reserve(max_batch_size_);
    std::vector<BatchWriteResult> results;
    results.reserve(max_batch_size_);
    bool prev_batch_loaded = false;

    while (queue_.pop_batch(batch,
                            max_batch_size_,
                            batch_max_wait_,
                            prev_batch_loaded,
                            [](const QueuedTask& op) { return op.kind != BatchKind::Barrier; })) {
        if (batch.empty()) continue;

        if (batch.front().kind == BatchKind::Barrier) {
            prev_batch_loaded = false;
            batch.front().barrier_fn();
            batch.clear();
            continue;
        }

        const std::int64_t svc_start = cx::common::steady_now_us();
        if (metrics_) {
            for (const auto& op : batch) {
                if (svc_start >= op.enqueue_us) {
                    metrics_->record_db_queue_wait_us(
                        static_cast<std::uint64_t>(svc_start - op.enqueue_us));
                }
            }
        }

        items.clear();
        for (const auto& op : batch) {
            BatchWriteItem item;
            if (op.kind == BatchKind::PrivateMessage) {
                item.kind = BatchWriteItem::Kind::PrivateMessage;
                item.priv = op.priv_req;
            } else {
                item.kind = BatchWriteItem::Kind::MarkDelivered;
                item.deliv = op.deliv_req;
            }
            items.push_back(std::move(item));
        }

        std::string commit_err;
        (void)store_.execute_write_batch(items, results, commit_err);
        const std::int64_t svc_end = cx::common::steady_now_us();

        if (metrics_) {
            metrics_->record_db_batch(static_cast<std::uint64_t>(batch.size()));
            metrics_->db_ops_completed.fetch_add(
                static_cast<std::uint64_t>(batch.size()), std::memory_order_relaxed);
            if (svc_end >= svc_start) {
                const auto dt = static_cast<std::uint64_t>(svc_end - svc_start);
                metrics_->record_db_task_service_us(dt);
                metrics_->record_db_commit_us(dt);
                metrics_->db_worker_busy_us_total.fetch_add(dt, std::memory_order_relaxed);
            }
        }

        // Dispatch callbacks back onto each caller's original strand ONLY after execute_write_batch
        // has either durably committed or safely rolled back.
        for (std::size_t i = 0; i < batch.size(); ++i) {
            if (batch[i].kind == BatchKind::PrivateMessage) {
                auto cb = std::move(batch[i].on_priv_done);
                auto res = std::move(results[i].priv);
                boost::asio::post(batch[i].reply_exec,
                                  [cb = std::move(cb), res = std::move(res)]() mutable {
                                      cb(std::move(res));
                                  });
            } else {
                auto cb = std::move(batch[i].on_deliv_done);
                auto res = std::move(results[i].deliv);
                boost::asio::post(batch[i].reply_exec,
                                  [cb = std::move(cb), res = std::move(res)]() mutable {
                                      cb(std::move(res));
                                  });
            }
        }

        prev_batch_loaded = (batch.size() >= 4);
        batch.clear();
    }
}

}  // namespace cx::db
