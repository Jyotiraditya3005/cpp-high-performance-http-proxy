#include "proxy_server.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>

#include "admin_server.hpp"
#include "connection_handler.hpp"
#include "logger.hpp"

namespace proxy {

namespace {
std::size_t reactor_count(const Config& c) {
    if (c.server.reactors) return c.server.reactors;
    return std::max(1u, std::thread::hardware_concurrency());
}
}  // namespace

ProxyServer::ProxyServer(Config config) {
    validate(config);
    initial_ = std::make_shared<const Config>(std::move(config));
    const Config& c = *initial_;
    shared_ = std::make_unique<Shared>(initial_);

    if (c.server.io == IoMode::Threads) {
        listener_ = net::listen_on(c.server.bind, c.server.port);
        port_ = net::local_port(listener_);
    } else {
        // Reactor 0 picks the port when 0 was asked for; the others join it.
        const auto n = reactor_count(c);
        reactor_listeners_.push_back(net::listen_on(c.server.bind, c.server.port, true));
        port_ = net::local_port(reactor_listeners_[0]);
        for (std::size_t i = 1; i < n; ++i) reactor_listeners_.push_back(net::listen_on(c.server.bind, port_, true));
    }
    if (c.admin.enabled) admin_ = std::make_unique<AdminServer>(*shared_, c.admin.bind, c.admin.port);
}

ProxyServer::~ProxyServer() {
    shared_->stop = true;
    quit_ = true;
    admin_.reset();
    health_.reset();
    if (acceptor_.joinable()) acceptor_.join();
    for (auto& t : reactor_threads_) if (t.joinable()) t.join();
    if (sweeper_.joinable()) sweeper_.join();
    pool_.reset();
}

std::uint16_t ProxyServer::admin_port() const { return admin_ ? admin_->port() : 0; }

void ProxyServer::request_stop() noexcept {
    const int n = stop_requests_.fetch_add(1) + 1;
    if (n >= 2) shared_->stop = true;
}

void ProxyServer::reload(Config config) {
    validate(config);
    const auto old = shared_->gateway();
    const auto& o = old->config();
    if (config.server.bind != o.server.bind || config.server.port != o.server.port ||
        config.server.io != o.server.io || config.server.mode != o.server.mode ||
        config.server.reactors != o.server.reactors)
        log::warn("reload: bind, port, io, mode and reactors changed; these need a restart and were ignored");
    // Structural fields keep their running values.
    config.server.bind = o.server.bind;
    config.server.port = o.server.port;
    config.server.io = o.server.io;
    config.server.mode = o.server.mode;
    config.server.reactors = o.server.reactors;
    shared_->resolver.configure(config.dns.ttl_s, config.dns.negative_ttl_s);
    auto ptr = std::make_shared<const Config>(std::move(config));
    shared_->set_gateway(std::make_shared<Gateway>(ptr, shared_->limiters, shared_->metrics, shared_->via_token, old.get()));
    log::info("configuration reloaded");
}

void ProxyServer::sweep_loop() {
    while (!quit_ && !shared_->stop) {
        for (int i = 0; i < 10 && !quit_ && !shared_->stop; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        shared_->cache.sweep();
    }
}

void ProxyServer::accept_loop() {
    const auto& stop = shared_->stop;
    while (!stop && !shared_->draining) {
        if (!net::wait_for(listener_.fd(), POLLIN, std::chrono::milliseconds(100), stop)) continue;
        for (int i = 0; i < 64; ++i) {
            const int fd = ::accept4(listener_.fd(), nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) break;
            net::Socket client(fd);
            auto gw = shared_->gateway();
            const auto& cfg = gw->config();
            auto& m = shared_->metrics;
            m.connections_accepted.fetch_add(1);
            const auto refuse = [&](int status, const char* reason) {
                m.connections_rejected.fetch_add(1);
                const auto reply = http::error_response(status, reason);
                [[maybe_unused]] const auto n = ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            };
            if (static_cast<std::size_t>(m.active_connections.load()) >= cfg.server.max_connections) {
                refuse(503, "Service Unavailable");
                continue;
            }
            auto permit = shared_->limiters.connections.acquire(net::peer_ip(fd), cfg.limits.max_conns_per_ip);
            if (!permit) {
                refuse(429, "Too Many Connections");
                continue;
            }
            // The pool takes ownership of the socket only if it accepts the task; the shared
            // holder lets us refuse cleanly when the queue is full.
            auto holder = std::make_shared<std::pair<net::Socket, ConnLimiter::Permit>>(std::move(client), std::move(*permit));
            const bool ok = pool_->try_submit([this, holder] {
                handle_connection(std::move(holder->first), std::move(holder->second), *shared_, shared_->stop);
            });
            if (!ok) {
                m.overload_rejected.fetch_add(1);
                refuse(503, "Service Unavailable");
            }
        }
    }
}

void ProxyServer::run() {
    const Config& c = *initial_;
    health_ = std::make_unique<HealthChecker>(
        [this] { return shared_->gateway()->backends(); },
        [this] { return shared_->gateway()->config().upstream; });
    health_->start();
    sweeper_ = std::thread([this] { sweep_loop(); });

    if (c.server.io == IoMode::Threads) {
        pool_ = std::make_unique<ThreadPool>(c.server.workers, c.server.queue);
        acceptor_ = std::thread([this] { accept_loop(); });
        log::info("listening (thread pool)", {{"addr", c.server.bind + ":" + std::to_string(port_)},
                                              {"workers", std::to_string(c.server.workers)}});
    } else {
        workers_ = std::make_unique<Workers>(std::max<std::size_t>(c.dns.threads, 1));
        for (std::size_t i = 0; i < reactor_listeners_.size(); ++i)
            reactors_.push_back(std::make_unique<Reactor>(i, *shared_, std::move(reactor_listeners_[i]), *workers_, c.server.cpu_affinity));
        for (auto& r : reactors_) reactor_threads_.emplace_back([&r] { r->run(); });
        log::info("listening (epoll)", {{"addr", c.server.bind + ":" + std::to_string(port_)},
                                        {"reactors", std::to_string(reactors_.size())}});
    }

    bool drain_started = false;
    std::chrono::steady_clock::time_point drain_end;
    while (!shared_->stop) {
        if (reload_requested_.exchange(false)) {
            try {
                if (reload_source) reload(reload_source());
                else log::warn("reload requested but no configuration file is in use");
            } catch (const std::exception& e) {
                log::error("reload failed; keeping the running configuration", {{"error", e.what()}});
            }
        }
        if (stop_requests_ > 0 && !drain_started) {
            drain_started = true;
            shared_->draining = true;
            drain_end = std::chrono::steady_clock::now() + shared_->gateway()->config().timeouts.drain + std::chrono::milliseconds(500);
            for (auto& r : reactors_) r->begin_drain();
            log::info("draining: no new connections, finishing in-flight requests");
        }
        if (drain_started) {
            const bool done = shared_->metrics.active_connections.load() <= 0;
            if (done || std::chrono::steady_clock::now() >= drain_end) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    shared_->stop = true;
    if (acceptor_.joinable()) acceptor_.join();
    if (pool_) pool_->shutdown();
    for (auto& t : reactor_threads_) t.join();
    reactor_threads_.clear();
    log::info("stopped");
}

}  // namespace proxy
