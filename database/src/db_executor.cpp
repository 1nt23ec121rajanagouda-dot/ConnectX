#include "cx/db/db_executor.hpp"

#include "cx/common/time_util.hpp"

namespace cx::db {

DbExecutor::DbExecutor(std::shared_ptr<cx::common::ServerMetrics> metrics,
                       std::size_t queue_capacity)
    : metrics_(std::move(metrics)), queue_(queue_capacity) {}

DbExecutor::~DbExecutor() {
    stop();
}

bool DbExecutor::start(const std::string& db_path, int busy_timeout_ms, std::string& err) {
    if (running_) return true;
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

void DbExecutor::worker_loop() {
    std::function<void()> task;
    while (queue_.pop(task)) {
        const auto start_us = cx::common::steady_now_us();
        task();
        const auto elapsed_us = cx::common::steady_now_us() - start_us;
        if (metrics_ && elapsed_us >= 0) {
            metrics_->record_db_commit_us(static_cast<std::uint64_t>(elapsed_us));
        }
    }
}

}  // namespace cx::db
