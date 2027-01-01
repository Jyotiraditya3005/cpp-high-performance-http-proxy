#pragma once
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "metrics.hpp"
#include "socket_manager.hpp"

namespace proxy {

// getaddrinfo() with a positive and a negative cache. Only raw addresses are cached; the
// destination policy is applied afresh for every connection.
class Resolver {
public:
    explicit Resolver(Metrics& metrics) : metrics_(metrics) {}
    void configure(int ttl_s, int negative_ttl_s);

    // Cached answer with the port filled in. An empty vector is a cached failure.
    std::optional<std::vector<net::Endpoint>> cached(const std::string& host, std::uint16_t port);
    // Blocking lookup that populates the cache. Run it off the event loop.
    std::vector<net::Endpoint> resolve(const std::string& host, std::uint16_t port);

private:
    struct Entry {
        std::vector<net::Endpoint> endpoints;  // port 0
        std::chrono::steady_clock::time_point expires;
    };
    Metrics& metrics_;
    std::mutex mutex_;
    std::unordered_map<std::string, Entry> cache_;
    std::chrono::seconds ttl_{30}, negative_ttl_{5};
};

}  // namespace proxy
