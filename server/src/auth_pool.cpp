#include "cx/server/auth_pool.hpp"

namespace cx::server {

AuthPool::AuthPool(std::shared_ptr<cx::common::ServerMetrics> metrics,
                   std::size_t num_workers,
                   std::size_t queue_capacity)
    : metrics_(std::move(metrics)),
      num_workers_(num_workers > 0 ? num_workers : 1),
      queue_(queue_capacity) {}

AuthPool::~AuthPool() {
    stop();
}

void AuthPool::start() {
    if (running_) return;
    running_ = true;
    workers_.reserve(num_workers_);
    for (std::size_t i = 0; i < num_workers_; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
}

void AuthPool::stop() {
    if (!running_) return;
    queue_.close();
    for (auto& w : workers_) {
        if (w.joinable()) {
            w.join();
        }
    }
    workers_.clear();
    running_ = false;
}

void AuthPool::worker_loop() {
    std::function<void()> task;
    while (queue_.pop(task)) {
        task();
    }
}

}  // namespace cx::server
