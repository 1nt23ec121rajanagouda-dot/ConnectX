#include "cx/common/rate_limiter.hpp"

#include <algorithm>

namespace cx::common {

TokenBucketRateLimiter::TokenBucketRateLimiter(double burst_capacity, double tokens_per_sec)
    : burst_(std::max(1.0, burst_capacity)), rate_per_sec_(std::max(0.01, tokens_per_sec)) {}

bool TokenBucketRateLimiter::allow(const std::string& key, double cost) {
    return allow_at(key, std::chrono::steady_clock::now(), cost);
}

bool TokenBucketRateLimiter::allow_at(const std::string& key,
                                      std::chrono::steady_clock::time_point now,
                                      double cost) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = buckets_.find(key);
    if (it == buckets_.end()) {
        if (cost > burst_) {
            return false;
        }
        buckets_.emplace(key, Bucket{burst_ - cost, now});
        return true;
    }

    Bucket& b = it->second;
    if (now > b.last_refill) {
        const double elapsed_sec =
            std::chrono::duration<double>(now - b.last_refill).count();
        b.tokens = std::min(burst_, b.tokens + elapsed_sec * rate_per_sec_);
        b.last_refill = now;
    }

    if (b.tokens + 1e-9 < cost) {
        return false;
    }
    b.tokens = std::max(0.0, b.tokens - cost);
    return true;
}

void TokenBucketRateLimiter::prune_older_than(std::chrono::seconds max_idle) {
    const auto cutoff = std::chrono::steady_clock::now() - max_idle;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = buckets_.begin(); it != buckets_.end();) {
        if (it->second.last_refill < cutoff) {
            it = buckets_.erase(it);
        } else {
            ++it;
        }
    }
}

std::size_t TokenBucketRateLimiter::bucket_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return buckets_.size();
}

}  // namespace cx::common
