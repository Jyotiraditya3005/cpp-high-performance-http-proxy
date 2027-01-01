#include "limiter.hpp"

#include <algorithm>

namespace proxy {

bool RateLimiter::take(const std::string& key, double rps, double burst, Clock::time_point now,
                       bool consume) {
    if (rps <= 0) return true;
    if (burst < 1) burst = std::max(1.0, rps);
    auto& shard = shards_[std::hash<std::string>{}(key) % shards_.size()];
    std::lock_guard lock(shard.mutex);
    if (shard.buckets.size() > 50000) {  // forget buckets that have been idle long enough to be full
        for (auto it = shard.buckets.begin(); it != shard.buckets.end();)
            it = now - it->second.last > std::chrono::seconds(120) ? shard.buckets.erase(it) : std::next(it);
    }
    auto [it, fresh] = shard.buckets.try_emplace(key, Bucket{burst, now});
    auto& b = it->second;
    if (!fresh) {
        const double elapsed = std::chrono::duration<double>(now - b.last).count();
        b.tokens = std::min(burst, b.tokens + elapsed * rps);
        b.last = now;
    }
    if (b.tokens < 1) return false;
    if (consume) b.tokens -= 1;
    return true;
}

bool RateLimiter::allow(const std::string& key, double rps, double burst, Clock::time_point now) {
    return take(key, rps, burst, now, true);
}
bool RateLimiter::has_token(const std::string& key, double rps, double burst, Clock::time_point now) {
    return take(key, rps, burst, now, false);
}

std::optional<ConnLimiter::Permit> ConnLimiter::acquire(const std::string& ip, std::size_t limit) {
    std::lock_guard lock(mutex_);
    auto& n = counts_[ip];
    if (limit && n >= limit) {
        return std::nullopt;
    }
    ++n;
    return Permit(this, ip);
}

void ConnLimiter::release(const std::string& ip) {
    std::lock_guard lock(mutex_);
    const auto it = counts_.find(ip);
    if (it != counts_.end() && --it->second == 0) counts_.erase(it);
}

}  // namespace proxy
