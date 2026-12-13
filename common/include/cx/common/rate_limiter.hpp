#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>

namespace cx::common {

// Token-bucket rate limiter keyed by caller identity (IP or canonical username).
// Uses steady_clock so system wall-clock jumps never break rate limiting.
class TokenBucketRateLimiter {
public:
    TokenBucketRateLimiter(double burst_capacity, double tokens_per_sec);

    bool allow(const std::string& key, double cost = 1.0);
    bool allow_at(const std::string& key,
                  std::chrono::steady_clock::time_point now,
                  double cost = 1.0);
    void prune_older_than(std::chrono::seconds max_idle);
    std::size_t bucket_count() const;

private:
    struct Bucket {
        double tokens;
        std::chrono::steady_clock::time_point last_refill;
    };

    double burst_;
    double rate_per_sec_;
    mutable std::mutex mu_;
    std::unordered_map<std::string, Bucket> buckets_;
};

}  // namespace cx::common
