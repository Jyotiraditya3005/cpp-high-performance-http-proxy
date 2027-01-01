#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "buffer.hpp"
#include "cache_manager.hpp"
#include "config.hpp"
#include "gateway.hpp"
#include "metrics.hpp"
#include "resolver.hpp"

namespace proxy {

// Everything the connection layers share. Configuration-dependent policy lives in the
// Gateway, which is replaced on reload; long-lived state (cache, limiters, metrics) stays.
struct Shared {
    explicit Shared(std::shared_ptr<const Config> config);

    Metrics metrics;
    Limiters limiters;
    MemoryBudget budget;
    CacheManager cache;
    FlightTable flights;
    Resolver resolver;
    std::string via_token;  // unique per process; lets us recognise our own Via header
    std::string instance_id;
    std::atomic<bool> draining{false};
    std::atomic<bool> stop{false};

    std::shared_ptr<Gateway> gateway() const {
        std::lock_guard lock(mutex_);
        return gateway_;
    }
    void set_gateway(std::shared_ptr<Gateway> g) {
        std::lock_guard lock(mutex_);
        gateway_ = std::move(g);
        generation.fetch_add(1);
    }
    std::atomic<std::uint64_t> generation{0};  // bumped on every configuration reload

private:
    mutable std::mutex mutex_;
    std::shared_ptr<Gateway> gateway_;
};

}  // namespace proxy
