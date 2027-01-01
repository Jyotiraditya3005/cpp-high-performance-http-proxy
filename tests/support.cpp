#include "support.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <sstream>

#include "http_common.hpp"
#include "logger.hpp"

namespace testing_support {

int connect_to(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_all_fd(int fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n <= 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

std::string read_until(int fd, const std::string& marker, int timeout_ms) {
    std::string out;
    char buf[8192];
    for (;;) {
        if (!marker.empty() && out.find(marker) != std::string::npos) return out;
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, timeout_ms) <= 0) return out;
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return out;
        out.append(buf, static_cast<std::size_t>(n));
    }
}

std::string read_all(int fd, int timeout_ms) { return read_until(fd, "", timeout_ms); }

std::string exchange(std::uint16_t port, const std::string& raw, bool half_close, int timeout_ms) {
    const int fd = connect_to(port);
    if (fd < 0) return "";
    send_all_fd(fd, raw);
    if (half_close) ::shutdown(fd, SHUT_WR);
    auto out = read_all(fd, timeout_ms);
    ::close(fd);
    return out;
}

std::string body_of(const std::string& r) {
    const auto p = r.find("\r\n\r\n");
    return p == std::string::npos ? "" : r.substr(p + 4);
}

int status_of(const std::string& r) {
    if (r.size() < 12) return 0;
    return std::atoi(r.c_str() + 9);
}

std::string header_of(const std::string& r, const std::string& name) {
    const auto head = r.substr(0, r.find("\r\n\r\n"));
    std::size_t pos = head.find("\r\n");
    while (pos != std::string::npos) {
        const auto end = head.find("\r\n", pos + 2);
        const auto line = head.substr(pos + 2, end == std::string::npos ? std::string::npos : end - pos - 2);
        const auto colon = line.find(':');
        if (colon != std::string::npos && proxy::http::iequals(line.substr(0, colon), name))
            return std::string(proxy::http::trim(line.substr(colon + 1)));
        pos = end;
    }
    return "";
}

std::size_t count_occurrences(const std::string& t, const std::string& n) {
    std::size_t c = 0;
    for (auto p = t.find(n); p != std::string::npos; p = t.find(n, p + n.size())) ++c;
    return c;
}

std::string Origin::Request::header(const std::string& name) const {
    return header_of(raw, name);
}

std::string Origin::reply(int status, const std::string& body, const std::string& headers) {
    return "HTTP/1.1 " + std::to_string(status) + " " + std::string(proxy::http::reason_phrase(status)) +
           "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + headers + "\r\n" + body;
}

Origin::Origin(Handler handler, bool keep_alive) : handler_(std::move(handler)), keep_alive_(keep_alive) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    const int yes = 1;
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    ::listen(listener_, 128);
    socklen_t len = sizeof(a);
    getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { accept_loop(); });
}

Origin::~Origin() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    std::vector<std::thread> hs;
    {
        std::lock_guard lock(mutex_);
        hs.swap(handlers_);
    }
    for (auto& t : hs) t.join();
    ::close(listener_);
}

void Origin::accept_loop() {
    while (!stop_) {
        pollfd p{listener_, POLLIN, 0};
        if (::poll(&p, 1, 50) <= 0) continue;
        const int fd = ::accept(listener_, nullptr, nullptr);
        if (fd < 0) continue;
        ++connections_;
        std::lock_guard lock(mutex_);
        handlers_.emplace_back([this, fd] { serve(fd); ::close(fd); });
    }
}

void Origin::serve(int fd) {
    std::string buf;
    char tmp[8192];
    while (!stop_) {
        while (buf.find("\r\n\r\n") == std::string::npos) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 100) <= 0) {
                if (stop_) return;
                continue;
            }
            const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            buf.append(tmp, static_cast<std::size_t>(n));
        }
        const auto head_end = buf.find("\r\n\r\n") + 4;
        Request r;
        std::size_t len = 0;
        if (const auto cl = header_of(buf.substr(0, head_end), "Content-Length"); !cl.empty()) len = std::stoul(cl);
        while (buf.size() < head_end + len) {
            pollfd p{fd, POLLIN, 0};
            if (::poll(&p, 1, 2000) <= 0) return;
            const ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) return;
            buf.append(tmp, static_cast<std::size_t>(n));
        }
        r.raw = buf.substr(0, head_end + len);
        r.body = buf.substr(head_end, len);
        buf.erase(0, head_end + len);
        std::istringstream line(r.raw.substr(0, r.raw.find("\r\n")));
        std::string version;
        line >> r.method >> r.target >> version;
        ++requests_;
        const auto out = handler_(r);
        if (out.empty()) return;
        if (!send_all_fd(fd, out)) return;
        if (!keep_alive_) return;
    }
}

RawServer::RawServer(std::function<void(int)> fn) : fn_(std::move(fn)) {
    listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    ::listen(listener_, 128);
    socklen_t len = sizeof(a);
    getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &len);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] {
        while (!stop_) {
            pollfd p{listener_, POLLIN, 0};
            if (::poll(&p, 1, 50) <= 0) continue;
            const int fd = ::accept(listener_, nullptr, nullptr);
            if (fd < 0) continue;
            ++connections_;
            std::lock_guard lock(mutex_);
            handlers_.emplace_back([this, fd] { fn_(fd); ::close(fd); });
        }
    });
}

RawServer::~RawServer() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    std::vector<std::thread> hs;
    {
        std::lock_guard lock(mutex_);
        hs.swap(handlers_);
    }
    for (auto& t : hs) t.join();
    ::close(listener_);
}

proxy::Config test_config(proxy::IoMode io, std::initializer_list<std::uint16_t> http_ports) {
    proxy::Config c;
    c.server.io = io;
    c.server.port = 0;
    c.server.reactors = 2;
    c.server.workers = 16;
    c.server.queue = 64;
    c.admin.port = 0;
    c.security.allow_private = true;
    for (auto p : http_ports) {
        c.security.http_ports.insert(p);
        c.security.connect_ports.insert(p);
    }
    c.timeouts.drain = std::chrono::milliseconds(1500);
    c.timeouts.header = std::chrono::milliseconds(2000);
    return c;
}

Proxy::Proxy(proxy::Config config) {
    proxy::log::set_enabled(false);
    server = std::make_unique<proxy::ProxyServer>(std::move(config));
    thread = std::thread([this] { server->run(); });
    for (int i = 0; i < 100; ++i) {  // wait until it accepts
        const int fd = connect_to(server->port());
        if (fd >= 0) { ::close(fd); break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // The readiness probe above is itself a connection; wait until the proxy has noticed it closed,
    // so tests that count connections start from zero.
    for (int i = 0; i < 100 && server->admin_port(); ++i) {
        const auto m = exchange(server->admin_port(), "GET /metrics HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
        if (m.find("\nproxy_active_connections 0\n") != std::string::npos &&
            m.find("\nproxy_connections_accepted_total 0\n") == std::string::npos) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));  // let the permit be released too
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

Proxy::~Proxy() {
    server->request_stop();
    server->request_stop();
    if (thread.joinable()) thread.join();
}

std::string get_request(const std::string& url, const std::string& extra, const std::string& version) {
    const auto scheme = url.find("://");
    const auto rest = url.substr(scheme + 3);
    const auto host = rest.substr(0, rest.find('/'));
    return "GET " + url + " " + version + "\r\nHost: " + host + "\r\n" + extra + "\r\n";
}

}  // namespace testing_support
