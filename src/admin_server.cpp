#include "admin_server.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <sstream>

#include "logger.hpp"

namespace proxy {

namespace {
std::string response(int status, const char* reason, const std::string& body,
                     const char* type = "text/plain; charset=utf-8") {
    return "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " + type +
           "\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" + body;
}
}  // namespace

AdminServer::AdminServer(Shared& shared, const std::string& bind, std::uint16_t port)
    : shared_(shared), listener_(net::listen_on(bind, port)), port_(net::local_port(listener_)) {
    thread_ = std::thread([this] { run(); });
}

AdminServer::~AdminServer() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void AdminServer::run() {
    while (!stop_) {
        pollfd p{listener_.fd(), POLLIN, 0};
        if (::poll(&p, 1, 100) <= 0) continue;
        const int fd = ::accept4(listener_.fd(), nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        net::Socket s(fd);
        serve(fd);  // scrapes are tiny and infrequent: one at a time is fine
    }
}

void AdminServer::serve(int fd) {
    std::string req;
    char buf[2048];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        pollfd p{fd, POLLIN, 0};
        if (left.count() <= 0 || ::poll(&p, 1, static_cast<int>(left.count())) <= 0) return;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return;
        req.append(buf, static_cast<std::size_t>(n));
    }
    std::istringstream line(req.substr(0, req.find("\r\n")));
    std::string method, path, version;
    line >> method >> path >> version;
    std::string out;
    if (method != "GET" && method != "HEAD") {
        out = response(405, "Method Not Allowed", "method not allowed\n");
    } else if (path == "/healthz") {
        out = response(200, "OK", "ok\n");
    } else if (path == "/readyz") {
        const bool ready = !shared_.draining && shared_.gateway()->ready();
        out = ready ? response(200, "OK", "ready\n")
                    : response(503, "Service Unavailable", shared_.draining ? "draining\n" : "no healthy backend\n");
    } else if (path == "/metrics") {
        out = response(200, "OK", metrics_body(), "text/plain; version=0.0.4; charset=utf-8");
    } else {
        out = response(404, "Not Found", "not found\n");
    }
    if (method == "HEAD") out.resize(out.find("\r\n\r\n") + 4);
    std::size_t off = 0;
    while (off < out.size()) {
        const ssize_t n = ::send(fd, out.data() + off, out.size() - off, MSG_NOSIGNAL);
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
    }
}

std::string AdminServer::metrics_body() {
    auto& m = shared_.metrics;
    m.draining = shared_.draining ? 1 : 0;
    std::string out;
    m.render(out);
    render_process_metrics(out);
    const auto gauge = [&](const char* name, const char* help, double v) {
        out += std::string("# HELP ") + name + " " + help + "\n# TYPE " + name + " gauge\n" + name + " " +
               std::to_string(v) + "\n";
    };
    gauge("proxy_cache_bytes", "Bytes held by the response cache.", static_cast<double>(shared_.cache.size_bytes()));
    gauge("proxy_cache_entries", "Entries in the response cache.", static_cast<double>(shared_.cache.entries()));
    gauge("proxy_memory_budget_used_bytes", "Buffered bytes charged to the memory budget.", static_cast<double>(shared_.budget.used()));
    const auto gw = shared_.gateway();
    out += "# HELP proxy_backend_up 1 if the backend is healthy and its breaker is not open.\n# TYPE proxy_backend_up gauge\n";
    for (const auto& b : gw->backends())
        out += "proxy_backend_up{backend=\"" + b->name + "\"} " +
               std::to_string(b->healthy() && b->breaker() != Backend::BreakerState::Open ? 1 : 0) + "\n";
    out += "# HELP proxy_backend_breaker_state 0 closed, 1 half-open, 2 open.\n# TYPE proxy_backend_breaker_state gauge\n";
    for (const auto& b : gw->backends())
        out += "proxy_backend_breaker_state{backend=\"" + b->name + "\"} " + std::to_string(static_cast<int>(b->breaker())) + "\n";
    out += "# HELP proxy_backend_active_requests Requests in flight per backend.\n# TYPE proxy_backend_active_requests gauge\n";
    for (const auto& b : gw->backends())
        out += "proxy_backend_active_requests{backend=\"" + b->name + "\"} " + std::to_string(b->active()) + "\n";
    out += "# HELP proxy_backend_latency_seconds EWMA response time per backend.\n# TYPE proxy_backend_latency_seconds gauge\n";
    for (const auto& b : gw->backends())
        out += "proxy_backend_latency_seconds{backend=\"" + b->name + "\"} " + std::to_string(b->latency()) + "\n";
    return out;
}

}  // namespace proxy
