#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace proxy {

// Fixed-bucket histogram that Prometheus can turn into quantiles with histogram_quantile().
class Histogram {
public:
    explicit Histogram(std::vector<double> bounds);
    void observe(double value);
    void render(std::string& out, const std::string& name, const std::string& help) const;

private:
    std::vector<double> bounds_;
    std::unique_ptr<std::atomic<std::uint64_t>[]> counts_;  // one per bound, plus +Inf
    std::atomic<double> sum_{0};
    std::atomic<std::uint64_t> count_{0};
};

struct Metrics {
    Metrics();

    using Counter = std::atomic<std::uint64_t>;
    Counter connections_accepted{0}, connections_rejected{0}, requests{0};
    Counter cache_hits{0}, cache_misses{0}, cache_revalidated{0}, cache_bypass{0},
        cache_evictions{0}, cache_coalesced{0};
    Counter tunnels{0}, websocket_upgrades{0};
    Counter upstream_connects{0}, upstream_connect_failures{0}, pool_reuse{0}, upstream_retries{0};
    Counter truncated_responses{0}, timeouts{0};
    Counter auth_failures{0}, acl_denied{0}, rate_limited{0}, overload_rejected{0};
    Counter dns_lookups{0}, dns_cache_hits{0};
    Counter bytes_in{0}, bytes_out{0};

    std::atomic<std::int64_t> active_connections{0}, active_tunnels{0}, pool_idle{0};
    std::atomic<int> draining{0};

    std::array<Counter, 600> status{};  // indexed by HTTP status code
    std::array<std::atomic<std::uint64_t>, 64> loop_lag_max_us{};  // per reactor, reset on scrape

    Histogram request_seconds;
    Histogram dns_seconds;
    Histogram connect_seconds;

    void count_status(int code) {
        if (code >= 100 && code < 600) status[static_cast<std::size_t>(code)].fetch_add(1, std::memory_order_relaxed);
    }
    void note_loop_time(std::size_t reactor, std::uint64_t micros) {
        if (reactor >= loop_lag_max_us.size()) return;
        auto& slot = loop_lag_max_us[reactor];
        auto cur = slot.load(std::memory_order_relaxed);
        while (micros > cur && !slot.compare_exchange_weak(cur, micros, std::memory_order_relaxed)) {}
    }

    // Prometheus text format (version 0.0.4).
    void render(std::string& out);
};

// Process gauges read from /proc: cpu seconds, resident memory, open descriptors.
void render_process_metrics(std::string& out);

}  // namespace proxy
