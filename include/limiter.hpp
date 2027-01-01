#pragma once
#include <array>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

namespace proxy {

// Token-bucket limiter keyed by string (client address, user name, ...), sharded to keep
// lock contention low.
class RateLimiter {
public:
    using Clock = std::chrono::steady_clock;
    // Takes one token. rps <= 0 means unlimited.
    bool allow(const std::string& key, double rps, double burst, Clock::time_point now = Clock::now());
    // True if at least one token is available, without taking it.
    bool has_token(const std::string& key, double rps, double burst, Clock::time_point now = Clock::now());

private:
    struct Bucket {
        double tokens;
        Clock::time_point last;
    };
    struct Shard {
        std::mutex mutex;
        std::unordered_map<std::string, Bucket> buckets;
    };
    bool take(const std::string& key, double rps, double burst, Clock::time_point now, bool consume);
    std::array<Shard, 16> shards_;
};

// Limits simultaneous connections per client address.
class ConnLimiter {
public:
    class Permit {
    public:
        Permit() = default;
        Permit(ConnLimiter* l, std::string ip) : limiter_(l), ip_(std::move(ip)) {}
        Permit(Permit&& o) noexcept : limiter_(std::exchange(o.limiter_, nullptr)), ip_(std::move(o.ip_)) {}
        Permit& operator=(Permit&& o) noexcept {
            if (this != &o) {
                release();
                limiter_ = std::exchange(o.limiter_, nullptr);
                ip_ = std::move(o.ip_);
            }
            return *this;
        }
        Permit(const Permit&) = delete;
        Permit& operator=(const Permit&) = delete;
        ~Permit() { release(); }

    private:
        void release() {
            if (limiter_) limiter_->release(ip_);
            limiter_ = nullptr;
        }
        ConnLimiter* limiter_ = nullptr;
        std::string ip_;
    };

    // limit == 0 means unlimited (a permit is still returned).
    std::optional<Permit> acquire(const std::string& ip, std::size_t limit);

private:
    void release(const std::string& ip);
    std::mutex mutex_;
    std::unordered_map<std::string, std::size_t> counts_;
};

}  // namespace proxy
