#pragma once
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"

namespace proxy {

// One origin server in a reverse-proxy route: connection count, latency estimate, passive
// health (circuit breaker) and active health (probe results).
class Backend {
public:
    using Clock = std::chrono::steady_clock;
    enum class BreakerState { Closed = 0, HalfOpen = 1, Open = 2 };

    Backend(std::string host, std::uint16_t port, int weight, const UpstreamConfig& config);

    const std::string host;
    const std::uint16_t port;
    const int weight;
    const std::string name;  // host:port

    void configure(const UpstreamConfig& config);

    // Picking is two-step: usable() is a side-effect-free filter, try_begin() claims the
    // request (and the single trial request while the breaker is half-open).
    bool usable(Clock::time_point now = Clock::now()) const;
    bool try_begin(Clock::time_point now = Clock::now());
    void end(bool success, double latency_seconds, Clock::time_point now = Clock::now());
    void abandon();  // the request ended without a verdict (client went away)

    BreakerState breaker() const;
    bool healthy() const { return healthy_.load(); }
    void note_probe(bool ok, int fail_threshold, int pass_threshold);

    int active() const { return active_.load(); }
    void add_active(int delta) { active_.fetch_add(delta); }
    double latency() const { return latency_.load(); }  // EWMA, seconds; 0 until measured
    std::uint64_t requests() const { return requests_.load(); }
    std::uint64_t failures() const { return failures_.load(); }

    std::atomic<std::int64_t> next_probe_ns{0};

private:
    mutable std::mutex mutex_;
    BreakerState state_ = BreakerState::Closed;
    int consecutive_failures_ = 0;
    bool trial_inflight_ = false;
    Clock::time_point open_until_{};
    int breaker_failures_, breaker_cooldown_ms_;

    std::atomic<bool> healthy_{true};
    int probe_fail_ = 0, probe_pass_ = 0;
    std::atomic<int> active_{0};
    std::atomic<double> latency_{0};
    std::atomic<std::uint64_t> requests_{0}, failures_{0};
};

// RAII claim on a backend for one request: counts it as active and makes sure the breaker
// hears about the outcome.
class BackendLease {
public:
    BackendLease() = default;
    explicit BackendLease(std::shared_ptr<Backend> backend);
    BackendLease(BackendLease&& o) noexcept
        : backend_(std::move(o.backend_)), done_(o.done_), start_(o.start_) { o.backend_.reset(); }
    BackendLease& operator=(BackendLease&& o) noexcept {
        if (this != &o) {
            release();
            backend_ = std::move(o.backend_);
            done_ = o.done_;
            start_ = o.start_;
            o.backend_.reset();
        }
        return *this;
    }
    BackendLease(const BackendLease&) = delete;
    BackendLease& operator=(const BackendLease&) = delete;
    ~BackendLease() { release(); }

    explicit operator bool() const { return backend_ != nullptr; }
    Backend* get() const { return backend_.get(); }
    const std::shared_ptr<Backend>& shared() const { return backend_; }
    void success();
    void failure();
    void release();

private:
    std::shared_ptr<Backend> backend_;
    bool done_ = false;
    Backend::Clock::time_point start_{};
};

// Retries are limited to a fraction of the request rate so that a failing backend cannot
// turn a small error rate into a retry storm.
class RetryBudget {
public:
    void configure(double ratio, int minimum);
    void on_request();
    bool try_retry();

private:
    std::mutex mutex_;
    double tokens_ = 10, ratio_ = 0.2, cap_ = 100;
};

struct Route {
    std::string name, host_pattern, path_prefix, balance, hash_key, host_header, cache_namespace;
    int retries = 1;
    std::vector<std::shared_ptr<Backend>> backends;
    RetryBudget budget;

    void build();  // call once after backends are set
    bool matches(const std::string& host, const std::string& path) const;
    // Chooses a usable backend and claims it. `exclude` lists backends already tried.
    BackendLease pick(const std::string& hash_input, const std::vector<const Backend*>& exclude);

private:
    enum class Algo { RoundRobin, Weighted, LeastConn, Hash, LeastTime } algo_ = Algo::RoundRobin;
    std::atomic<std::uint64_t> rr_{0};
    std::mutex wrr_mutex_;
    std::vector<int> wrr_current_;
    std::vector<std::pair<std::uint64_t, std::size_t>> ring_;
};

bool host_matches(const std::string& pattern, const std::string& host);

// Active health checks: a TCP connect, or an HTTP GET when health_path is set.
class HealthChecker {
public:
    using Provider = std::function<std::vector<std::shared_ptr<Backend>>()>;
    HealthChecker(Provider backends, std::function<UpstreamConfig()> config)
        : backends_(std::move(backends)), config_(std::move(config)) {}
    ~HealthChecker() { stop(); }
    void start();
    void stop();

private:
    void run();
    bool probe(const Backend& backend, const UpstreamConfig& config);

    Provider backends_;
    std::function<UpstreamConfig()> config_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace proxy
