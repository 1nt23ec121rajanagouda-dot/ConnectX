#pragma once

#include "cx/common/bounded_queue.hpp"
#include "cx/common/metrics.hpp"
#include "cx/db/store.hpp"

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace cx::db {

// Serializes all SQLite read/write work through a dedicated single writer thread,
// eliminating multi-thread SQLITE_BUSY write contention and keeping Asio I/O threads non-blocking.
class DbExecutor {
public:
    DbExecutor(std::shared_ptr<cx::common::ServerMetrics> metrics,
               std::size_t queue_capacity = 2048);
    ~DbExecutor();

    DbExecutor(const DbExecutor&) = delete;
    DbExecutor& operator=(const DbExecutor&) = delete;

    bool start(const std::string& db_path, int busy_timeout_ms, std::string& err);
    void stop();

    // Runs `fn(Store&)` on the dedicated DB thread, then posts `on_done(result)` onto `reply_exec`.
    template <typename Fn, typename Callback>
    bool submit(boost::asio::any_io_executor reply_exec, Fn&& fn, Callback&& on_done) {
        auto task = [this,
                     reply_exec = std::move(reply_exec),
                     fn = std::forward<Fn>(fn),
                     on_done = std::forward<Callback>(on_done)]() mutable {
            auto result = fn(store_);
            boost::asio::post(reply_exec,
                              [on_done = std::move(on_done), result = std::move(result)]() mutable {
                                  on_done(std::move(result));
                              });
        };
        return queue_.try_push(std::move(task));
    }

    // Synchronous helper for startup/tests before or outside async dispatch.
    template <typename Fn>
    auto run_sync(Fn&& fn) {
        return fn(store_);
    }

    [[nodiscard]] std::size_t queue_depth() const { return queue_.size(); }

private:
    void worker_loop();

    Store store_;
    std::shared_ptr<cx::common::ServerMetrics> metrics_;
    cx::common::BoundedQueue<std::function<void()>> queue_;
    std::thread worker_;
    bool running_ = false;
};

}  // namespace cx::db
