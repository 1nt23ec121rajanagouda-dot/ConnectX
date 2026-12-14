#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace cx::common {

// Thread-safe bounded FIFO queue with clean shutdown signaling.
template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity > 0 ? capacity : 1) {}

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    // Non-blocking enqueue. Returns false if queue is full or closed.
    bool try_push(T item, std::size_t* out_size = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_ || queue_.size() >= capacity_) {
            return false;
        }
        queue_.push_back(std::move(item));
        if (out_size != nullptr) {
            *out_size = queue_.size();
        }
        not_empty_.notify_one();
        return true;
    }

    // Blocking enqueue until space is available or queue is closed.
    bool push(T item) {
        std::unique_lock<std::mutex> lock(mu_);
        not_full_.wait(lock, [&] { return closed_ || queue_.size() < capacity_; });
        if (closed_) {
            return false;
        }
        queue_.push_back(std::move(item));
        not_empty_.notify_one();
        return true;
    }

    // Blocking dequeue. Returns false only when closed AND empty.
    bool pop(T& out) {
        std::unique_lock<std::mutex> lock(mu_);
        not_empty_.wait(lock, [&] { return closed_ || !queue_.empty(); });
        if (queue_.empty()) {
            return false;
        }
        out = std::move(queue_.front());
        queue_.pop_front();
        not_full_.notify_one();
        return true;
    }

    // Dequeues one item, and if it is compatible (batchable), coalesces adjacent compatible items
    // without reordering past incompatible barrier items. Avoids waiting when idle unless
    // wait_when_loaded is true or multiple items were already queued.
    template <typename Pred>
    bool pop_batch(std::vector<T>& out,
                   std::size_t max_batch,
                   std::chrono::microseconds max_wait,
                   bool wait_when_loaded,
                   Pred&& is_compatible) {
        out.clear();
        std::unique_lock<std::mutex> lock(mu_);
        not_empty_.wait(lock, [&] { return closed_ || !queue_.empty(); });
        if (queue_.empty()) {
            return false;
        }

        out.push_back(std::move(queue_.front()));
        queue_.pop_front();

        if (max_batch > 1 && is_compatible(out.front())) {
            auto drain_compatible = [&]() {
                while (out.size() < max_batch && !queue_.empty() && is_compatible(queue_.front())) {
                    out.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
            };
            drain_compatible();

            if (max_wait.count() > 0 && out.size() < max_batch && !closed_ &&
                queue_.empty() && (wait_when_loaded || out.size() >= 4)) {
                const auto deadline = std::chrono::steady_clock::now() + max_wait;
                while (out.size() < max_batch && !closed_) {
                    drain_compatible();
                    if (out.size() >= max_batch) break;
                    if (!queue_.empty() && !is_compatible(queue_.front())) break;
                    if (not_empty_.wait_until(lock, deadline) == std::cv_status::timeout) {
                        drain_compatible();
                        break;
                    }
                }
            }
        }

        if (out.size() > 1) {
            not_full_.notify_all();
        } else {
            not_full_.notify_one();
        }
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            closed_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    [[nodiscard]] bool is_closed() const {
        std::lock_guard<std::mutex> lock(mu_);
        return closed_;
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return queue_.size();
    }

    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    const std::size_t capacity_;
    mutable std::mutex mu_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<T> queue_;
    bool closed_ = false;
};

}  // namespace cx::common
