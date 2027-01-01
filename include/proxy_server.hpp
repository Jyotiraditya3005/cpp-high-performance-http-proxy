#pragma once
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "config.hpp"
#include "reactor.hpp"
#include "shared.hpp"
#include "thread_pool.hpp"
#include "upstream.hpp"
#include <functional>

namespace proxy {

class AdminServer;

// Owns the listeners, the I/O engine (reactors or a thread pool), the health checker, the
// cache sweeper and the admin endpoint, and coordinates graceful shutdown and reload.
class ProxyServer {
public:
    explicit ProxyServer(Config config);  // binds immediately, throws on failure
    ~ProxyServer();

    // Blocks until stopped. Handles drain requests, forced stops and reload requests.
    void run();

    // Async-signal-safe. The first call drains (stop accepting, finish in-flight requests,
    // bounded by timeouts.drain); a second call stops immediately.
    void request_stop() noexcept;
    void request_reload() noexcept { reload_requested_ = true; }  // async-signal-safe
    // Applies policy changes (routes, ACLs, users, timeouts, limits). Bind address, port,
    // I/O mode and reactor count need a restart; a warning is logged if they changed.
    void reload(Config config);
    std::function<Config()> reload_source;  // called on reload requests; throws on a bad file

    std::uint16_t port() const { return port_; }
    std::uint16_t admin_port() const;
    Shared& shared() { return *shared_; }

private:
    void accept_loop();
    void sweep_loop();

    std::shared_ptr<const Config> initial_;
    std::unique_ptr<Shared> shared_;
    std::uint16_t port_ = 0;
    net::Socket listener_;  // thread mode
    std::vector<net::Socket> reactor_listeners_;
    std::unique_ptr<Workers> workers_;
    std::vector<std::unique_ptr<Reactor>> reactors_;
    std::vector<std::thread> reactor_threads_;
    std::unique_ptr<ThreadPool> pool_;
    std::thread acceptor_, sweeper_;
    std::unique_ptr<HealthChecker> health_;
    std::unique_ptr<AdminServer> admin_;
    std::atomic<int> stop_requests_{0};
    std::atomic<bool> reload_requested_{false};
    std::atomic<bool> quit_{false};
};

}  // namespace proxy
