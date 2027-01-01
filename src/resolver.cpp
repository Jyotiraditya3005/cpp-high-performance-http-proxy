#include "resolver.hpp"

namespace proxy {

void Resolver::configure(int ttl_s, int negative_ttl_s) {
    std::lock_guard lock(mutex_);
    ttl_ = std::chrono::seconds(ttl_s);
    negative_ttl_ = std::chrono::seconds(negative_ttl_s);
}

std::optional<std::vector<net::Endpoint>> Resolver::cached(const std::string& host, std::uint16_t port) {
    std::lock_guard lock(mutex_);
    const auto it = cache_.find(host);
    if (it == cache_.end()) return std::nullopt;
    if (std::chrono::steady_clock::now() >= it->second.expires) {
        cache_.erase(it);
        return std::nullopt;
    }
    metrics_.dns_cache_hits.fetch_add(1, std::memory_order_relaxed);
    auto out = it->second.endpoints;
    for (auto& e : out) e.set_port(port);
    return out;
}

std::vector<net::Endpoint> Resolver::resolve(const std::string& host, std::uint16_t port) {
    const auto start = std::chrono::steady_clock::now();
    auto endpoints = net::lookup(host, port);
    metrics_.dns_lookups.fetch_add(1, std::memory_order_relaxed);
    metrics_.dns_seconds.observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
    {
        std::lock_guard lock(mutex_);
        if (cache_.size() > 8192) cache_.clear();
        Entry e;
        e.endpoints = endpoints;
        for (auto& ep : e.endpoints) ep.set_port(0);
        e.expires = std::chrono::steady_clock::now() + (endpoints.empty() ? negative_ttl_ : ttl_);
        if (e.expires > std::chrono::steady_clock::now()) cache_[host] = std::move(e);
    }
    return endpoints;
}

}  // namespace proxy
