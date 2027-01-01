#include "metrics.hpp"

#include <dirent.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>

namespace proxy {
namespace {

std::string num(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.9g", v);
    return buf;
}

void help(std::string& out, const char* name, const char* text, const char* type) {
    out += std::string("# HELP ") + name + " " + text + "\n# TYPE " + name + " " + type + "\n";
}

void counter(std::string& out, const char* name, const char* text, std::uint64_t v) {
    help(out, name, text, "counter");
    out += std::string(name) + " " + std::to_string(v) + "\n";
}

void gauge(std::string& out, const char* name, const char* text, double v) {
    help(out, name, text, "gauge");
    out += std::string(name) + " " + num(v) + "\n";
}

}  // namespace

Histogram::Histogram(std::vector<double> bounds)
    : bounds_(std::move(bounds)), counts_(new std::atomic<std::uint64_t>[bounds_.size() + 1]()) {}

void Histogram::observe(double value) {
    std::size_t i = 0;
    while (i < bounds_.size() && value > bounds_[i]) ++i;
    counts_[i].fetch_add(1, std::memory_order_relaxed);
    sum_.fetch_add(value, std::memory_order_relaxed);
    count_.fetch_add(1, std::memory_order_relaxed);
}

void Histogram::render(std::string& out, const std::string& name, const std::string& text) const {
    out += "# HELP " + name + " " + text + "\n# TYPE " + name + " histogram\n";
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < bounds_.size(); ++i) {
        cumulative += counts_[i].load(std::memory_order_relaxed);
        out += name + "_bucket{le=\"" + num(bounds_[i]) + "\"} " + std::to_string(cumulative) + "\n";
    }
    cumulative += counts_[bounds_.size()].load(std::memory_order_relaxed);
    out += name + "_bucket{le=\"+Inf\"} " + std::to_string(cumulative) + "\n";
    out += name + "_sum " + num(sum_.load()) + "\n";
    out += name + "_count " + std::to_string(count_.load()) + "\n";
}

Metrics::Metrics()
    : request_seconds({0.0005, 0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10, 30}),
      dns_seconds({0.0001, 0.0005, 0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1, 5}),
      connect_seconds({0.0001, 0.0005, 0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1, 5}) {}

void Metrics::render(std::string& out) {
    const auto v = [](const Counter& c) { return c.load(std::memory_order_relaxed); };
    counter(out, "proxy_connections_accepted_total", "Client connections accepted.", v(connections_accepted));
    counter(out, "proxy_connections_rejected_total", "Client connections refused (limits, overload).", v(connections_rejected));
    counter(out, "proxy_requests_total", "HTTP requests received.", v(requests));
    counter(out, "proxy_cache_hits_total", "Requests served from the cache.", v(cache_hits));
    counter(out, "proxy_cache_misses_total", "Cacheable requests that went upstream.", v(cache_misses));
    counter(out, "proxy_cache_revalidated_total", "Stale entries refreshed with a 304.", v(cache_revalidated));
    counter(out, "proxy_cache_bypass_total", "Requests that skipped the cache.", v(cache_bypass));
    counter(out, "proxy_cache_evictions_total", "Entries evicted to stay within the size limit.", v(cache_evictions));
    counter(out, "proxy_cache_coalesced_total", "Requests that waited for another fetch of the same URL.", v(cache_coalesced));
    counter(out, "proxy_tunnels_total", "CONNECT tunnels opened.", v(tunnels));
    counter(out, "proxy_websocket_upgrades_total", "WebSocket upgrades relayed.", v(websocket_upgrades));
    counter(out, "proxy_upstream_connects_total", "New upstream TCP connections.", v(upstream_connects));
    counter(out, "proxy_upstream_connect_failures_total", "Failed upstream connection attempts.", v(upstream_connect_failures));
    counter(out, "proxy_upstream_pool_reuse_total", "Requests sent on a pooled upstream connection.", v(pool_reuse));
    counter(out, "proxy_upstream_retries_total", "Requests retried on another backend or connection.", v(upstream_retries));
    counter(out, "proxy_truncated_responses_total", "Responses cut short after headers were sent.", v(truncated_responses));
    counter(out, "proxy_timeouts_total", "Connections closed by a deadline.", v(timeouts));
    counter(out, "proxy_auth_failures_total", "Failed proxy authentications.", v(auth_failures));
    counter(out, "proxy_acl_denied_total", "Requests denied by destination policy.", v(acl_denied));
    counter(out, "proxy_rate_limited_total", "Requests rejected by rate limits.", v(rate_limited));
    counter(out, "proxy_overload_rejected_total", "Connections refused because a resource budget was exhausted.", v(overload_rejected));
    counter(out, "proxy_dns_lookups_total", "Resolver lookups that reached getaddrinfo.", v(dns_lookups));
    counter(out, "proxy_dns_cache_hits_total", "Resolver lookups answered from the DNS cache.", v(dns_cache_hits));
    counter(out, "proxy_bytes_received_total", "Bytes read from clients.", v(bytes_in));
    counter(out, "proxy_bytes_sent_total", "Bytes written to clients.", v(bytes_out));
    gauge(out, "proxy_active_connections", "Open client connections.", static_cast<double>(active_connections.load()));
    gauge(out, "proxy_active_tunnels", "Open CONNECT and WebSocket tunnels.", static_cast<double>(active_tunnels.load()));
    gauge(out, "proxy_upstream_pool_idle", "Idle pooled upstream connections.", static_cast<double>(pool_idle.load()));
    gauge(out, "proxy_draining", "1 while the proxy is shutting down gracefully.", draining.load());

    help(out, "proxy_responses_total", "Responses by status code.", "counter");
    for (int code = 100; code < 600; ++code) {
        const auto n = status[static_cast<std::size_t>(code)].load(std::memory_order_relaxed);
        if (n) out += "proxy_responses_total{code=\"" + std::to_string(code) + "\"} " + std::to_string(n) + "\n";
    }
    help(out, "proxy_event_loop_busy_seconds_max",
         "Longest single event-loop iteration since the last scrape (loop lag).", "gauge");
    for (std::size_t i = 0; i < loop_lag_max_us.size(); ++i) {
        const auto us = loop_lag_max_us[i].exchange(0);
        if (us) out += "proxy_event_loop_busy_seconds_max{reactor=\"" + std::to_string(i) + "\"} " + num(us / 1e6) + "\n";
    }
    request_seconds.render(out, "proxy_request_duration_seconds", "Time from first request byte to last response byte.");
    dns_seconds.render(out, "proxy_dns_duration_seconds", "Resolver lookup time.");
    connect_seconds.render(out, "proxy_upstream_connect_duration_seconds", "Upstream TCP connect time.");
}

void render_process_metrics(std::string& out) {
    std::ifstream stat("/proc/self/stat");
    std::string line;
    std::getline(stat, line);
    const auto close = line.rfind(')');
    if (close != std::string::npos) {
        std::istringstream rest(line.substr(close + 2));
        std::string field;
        double utime = 0, stime = 0;
        for (int i = 3; rest >> field; ++i) {  // field 14 is utime, 15 is stime
            if (i == 14) utime = std::stod(field);
            if (i == 15) { stime = std::stod(field); break; }
        }
        const double hz = static_cast<double>(sysconf(_SC_CLK_TCK));
        counter(out, "process_cpu_seconds_total", "User plus system CPU time.",
                static_cast<std::uint64_t>((utime + stime) / hz));
    }
    std::ifstream statm("/proc/self/statm");
    double pages = 0, resident = 0;
    if (statm >> pages >> resident)
        gauge(out, "process_resident_memory_bytes", "Resident set size.", resident * static_cast<double>(sysconf(_SC_PAGESIZE)));
    std::size_t fds = 0;
    if (DIR* d = opendir("/proc/self/fd")) {
        while (readdir(d)) ++fds;  // NOLINT(concurrency-mt-unsafe): glibc readdir is safe per-DIR*
        closedir(d);
        gauge(out, "process_open_fds", "Open file descriptors.", static_cast<double>(fds > 3 ? fds - 3 : 0));
    }
}

}  // namespace proxy
