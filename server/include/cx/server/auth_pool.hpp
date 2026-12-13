#pragma once

#include "cx/common/bounded_queue.hpp"
#include "cx/common/metrics.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

namespace cx::server {

class AuthPool {
public:
    AuthPool(std::shared_ptr<cx::common::ServerMetrics> metrics,
             std::size_t num_workers,
             std::size_t queue_capacity);
    ~AuthPool();

    AuthPool(const AuthPool&) = delete;
    AuthPool& operator=(const AuthPool&) = delete;

    void start();
    void stop();

    template <typename Fn, typename Callback>
    bool submit(boost::asio::any_io_executor reply_exec, Fn&& fn, Callback&& on_done) {
        auto task = [reply_exec = std::move(reply_exec),
                     fn = std::forward<Fn>(fn),
                     on_done = std::forward<Callback>(on_done)]() mutable {
            auto result = fn();
            boost::asio::post(reply_exec,
                              [on_done = std::move(on_done), result = std::move(result)]() mutable {
                                  on_done(std::move(result));
                              });
        };
        if (!queue_.try_push(std::move(task))) {
            if (metrics_) {
                metrics_->auth_queue_rejected.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        return true;
    }

    [[nodiscard]] std::size_t queue_depth() const { return queue_.size(); }

private:
    void worker_loop();

    std::shared_ptr<cx::common::ServerMetrics> metrics_;
    std::size_t num_workers_;
    cx::common::BoundedQueue<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    bool running_ = false;
};

}  // namespace cx::server
