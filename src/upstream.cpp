#include "upstream.hpp"

#include <algorithm>
#include <cmath>
#include <poll.h>

#include "http_common.hpp"
#include "socket_manager.hpp"
#include "util.hpp"

namespace proxy {

bool host_matches(const std::string& pattern, const std::string& host) {
    if (pattern.empty() || pattern == "*") return true;
    if (pattern.rfind("*.", 0) == 0) {
        const auto suffix = pattern.substr(1);  // ".example.com"
        return host.size() > suffix.size() && http::iequals(std::string_view(host).substr(host.size() - suffix.size()), suffix);
    }
    return http::iequals(pattern, host);
}

// ---------------------------------------------------------------- Backend

Backend::Backend(std::string h, std::uint16_t p, int w, const UpstreamConfig& config)
    : host(std::move(h)), port(p), weight(w),
      name((host.find(':') != std::string::npos ? "[" + host + "]" : host) + ":" + std::to_string(p)) {
    configure(config);
}

void Backend::configure(const UpstreamConfig& c) {
    std::lock_guard lock(mutex_);
    breaker_failures_ = c.cb_failures;
    breaker_cooldown_ms_ = c.cb_cooldown_ms;
}

bool Backend::usable(Clock::time_point now) const {
    if (!healthy_.load()) return false;
    std::lock_guard lock(mutex_);
    switch (state_) {
        case BreakerState::Closed: return true;
        case BreakerState::Open: return now >= open_until_;
        case BreakerState::HalfOpen: return !trial_inflight_;
    }
    return false;
}

bool Backend::try_begin(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (state_ == BreakerState::Open) {
        if (now < open_until_) return false;
        state_ = BreakerState::HalfOpen;  // cooldown over: let exactly one request through
        trial_inflight_ = true;
        return true;
    }
    if (state_ == BreakerState::HalfOpen) {
        if (trial_inflight_) return false;
        trial_inflight_ = true;
    }
    return true;
}

void Backend::end(bool success, double latency, Clock::time_point now) {
    requests_.fetch_add(1, std::memory_order_relaxed);
    if (success) {
        const double old = latency_.load();
        latency_.store(old == 0 ? latency : old * 0.8 + latency * 0.2);
    } else {
        failures_.fetch_add(1, std::memory_order_relaxed);
    }
    std::lock_guard lock(mutex_);
    if (success) {
        consecutive_failures_ = 0;
        state_ = BreakerState::Closed;
        trial_inflight_ = false;
    } else {
        ++consecutive_failures_;
        if (state_ == BreakerState::HalfOpen || consecutive_failures_ >= breaker_failures_) {
            state_ = BreakerState::Open;
            open_until_ = now + std::chrono::milliseconds(breaker_cooldown_ms_);
            trial_inflight_ = false;
        }
    }
}

void Backend::abandon() {
    std::lock_guard lock(mutex_);
    if (state_ == BreakerState::HalfOpen) trial_inflight_ = false;
}

Backend::BreakerState Backend::breaker() const {
    std::lock_guard lock(mutex_);
    return state_;
}

void Backend::note_probe(bool ok, int fail_threshold, int pass_threshold) {
    std::lock_guard lock(mutex_);
    if (ok) {
        probe_fail_ = 0;
        if (++probe_pass_ >= pass_threshold) healthy_ = true;
    } else {
        probe_pass_ = 0;
        if (++probe_fail_ >= fail_threshold) healthy_ = false;
    }
}

BackendLease::BackendLease(std::shared_ptr<Backend> backend)
    : backend_(std::move(backend)), start_(Backend::Clock::now()) {
    backend_->add_active(1);
}

void BackendLease::success() {
    if (backend_ && !done_) {
        backend_->end(true, std::chrono::duration<double>(Backend::Clock::now() - start_).count());
        done_ = true;
    }
}

void BackendLease::failure() {
    if (backend_ && !done_) {
        backend_->end(false, 0);
        done_ = true;
    }
}

void BackendLease::release() {
    if (!backend_) return;
    if (!done_) backend_->abandon();
    backend_->add_active(-1);
    backend_.reset();
}

// ---------------------------------------------------------------- retry budget

void RetryBudget::configure(double ratio, int minimum) {
    std::lock_guard lock(mutex_);
    ratio_ = ratio;
    cap_ = std::max<double>(minimum, 100);
    tokens_ = minimum;
}

void RetryBudget::on_request() {
    std::lock_guard lock(mutex_);
    tokens_ = std::min(cap_, tokens_ + ratio_);
}

bool RetryBudget::try_retry() {
    std::lock_guard lock(mutex_);
    if (tokens_ < 1 - 1e-9) return false;  // tolerate float error from fractional ratios
    tokens_ = std::max(0.0, tokens_ - 1);
    return true;
}

// ---------------------------------------------------------------- Route and balancing

void Route::build() {
    if (balance == "weighted_round_robin") algo_ = Algo::Weighted;
    else if (balance == "least_connections") algo_ = Algo::LeastConn;
    else if (balance == "consistent_hash") algo_ = Algo::Hash;
    else if (balance == "least_response_time") algo_ = Algo::LeastTime;
    else algo_ = Algo::RoundRobin;
    wrr_current_.assign(backends.size(), 0);
    ring_.clear();
    if (algo_ == Algo::Hash)
        for (std::size_t i = 0; i < backends.size(); ++i)
            for (int v = 0; v < 160 * backends[i]->weight; ++v)
                ring_.emplace_back(util::fnv1a(backends[i]->name + "#" + std::to_string(v)), i);
    std::sort(ring_.begin(), ring_.end());
}

bool Route::matches(const std::string& host, const std::string& path) const {
    if (!host_matches(host_pattern, host)) return false;
    return path.compare(0, path_prefix.size(), path_prefix) == 0;
}

BackendLease Route::pick(const std::string& hash_input, const std::vector<const Backend*>& exclude) {
    const auto now = Backend::Clock::now();
    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < backends.size(); ++i) {
        if (std::find(exclude.begin(), exclude.end(), backends[i].get()) != exclude.end()) continue;
        if (backends[i]->usable(now)) candidates.push_back(i);
    }
    while (!candidates.empty()) {
        std::size_t chosen = candidates.front();
        switch (algo_) {
            case Algo::RoundRobin:
                chosen = candidates[rr_.fetch_add(1) % candidates.size()];
                break;
            case Algo::Weighted: {  // smooth weighted round robin (as in nginx)
                std::lock_guard lock(wrr_mutex_);
                int total = 0;
                for (auto i : candidates) {
                    wrr_current_[i] += backends[i]->weight;
                    total += backends[i]->weight;
                    if (wrr_current_[i] > wrr_current_[chosen]) chosen = i;
                }
                wrr_current_[chosen] -= total;
                break;
            }
            case Algo::LeastConn: {
                double best = 1e18;
                const auto start = rr_.fetch_add(1);  // rotate the start so ties spread out
                for (std::size_t k = 0; k < candidates.size(); ++k) {
                    const auto i = candidates[(start + k) % candidates.size()];
                    const double load = static_cast<double>(backends[i]->active()) / backends[i]->weight;
                    if (load < best) { best = load; chosen = i; }
                }
                break;
            }
            case Algo::LeastTime: {
                double best = 1e18;
                const auto start = rr_.fetch_add(1);
                for (std::size_t k = 0; k < candidates.size(); ++k) {
                    const auto i = candidates[(start + k) % candidates.size()];
                    // Unmeasured backends score 0 so they get traffic and a first measurement.
                    const double score = backends[i]->latency() * (backends[i]->active() + 1);
                    if (score < best) { best = score; chosen = i; }
                }
                break;
            }
            case Algo::Hash: {
                const auto h = util::fnv1a(hash_input);
                auto it = std::lower_bound(ring_.begin(), ring_.end(), std::make_pair(h, std::size_t{0}));
                for (std::size_t n = 0; n < ring_.size(); ++n, ++it) {
                    if (it == ring_.end()) it = ring_.begin();
                    if (std::find(candidates.begin(), candidates.end(), it->second) != candidates.end()) {
                        chosen = it->second;
                        break;
                    }
                }
                break;
            }
        }
        if (backends[chosen]->try_begin(now)) return BackendLease(backends[chosen]);
        candidates.erase(std::remove(candidates.begin(), candidates.end(), chosen), candidates.end());
    }
    return {};
}

// ---------------------------------------------------------------- health checks

void HealthChecker::start() { thread_ = std::thread([this] { run(); }); }

void HealthChecker::stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void HealthChecker::run() {
    while (!stop_) {
        const auto config = config_();
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        for (const auto& b : backends_()) {
            if (stop_) return;
            if (now < b->next_probe_ns.load()) continue;
            const bool ok = probe(*b, config);
            b->note_probe(ok, config.fail_threshold, config.pass_threshold);
            b->next_probe_ns = std::chrono::steady_clock::now().time_since_epoch().count() +
                               static_cast<std::int64_t>(config.health_interval_ms) * 1000000;
        }
        for (int i = 0; i < 10 && !stop_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool HealthChecker::probe(const Backend& backend, const UpstreamConfig& config) {
    const std::chrono::milliseconds timeout(config.health_timeout_ms);
    for (const auto& endpoint : net::lookup(backend.host, backend.port)) {
        auto s = net::start_connect(endpoint);
        if (!s.valid() || !net::wait_for(s.fd(), POLLOUT, timeout, stop_) || !net::connect_succeeded(s.fd()))
            continue;
        if (config.health_path.empty()) return true;
        const std::string request = "GET " + config.health_path + " HTTP/1.1\r\nHost: " + backend.name +
                                    "\r\nConnection: close\r\nUser-Agent: cpp-proxy-health\r\n\r\n";
        char buf[64];
        if (!net::send_all(s.fd(), request, timeout, stop_)) continue;
        const auto n = net::recv_some(s.fd(), buf, sizeof(buf), timeout, stop_);
        // "HTTP/1.x 2xx" or 3xx
        return n >= 12 && std::string_view(buf, 7) == "HTTP/1." && (buf[9] == '2' || buf[9] == '3');
    }
    return false;
}

}  // namespace proxy
