#pragma once
#include <atomic>
#include <functional>
#include <thread>

#include "shared.hpp"
#include "socket_manager.hpp"

namespace proxy {

// Small blocking HTTP server on its own listener for /healthz, /readyz and /metrics. It is
// kept off the proxy port so that it is never reachable through the proxy itself and so that
// a saturated proxy can still be scraped.
class AdminServer {
public:
    AdminServer(Shared& shared, const std::string& bind, std::uint16_t port);
    ~AdminServer();
    std::uint16_t port() const { return port_; }

private:
    void run();
    void serve(int fd);
    std::string metrics_body();

    Shared& shared_;
    net::Socket listener_;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace proxy
