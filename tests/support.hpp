#pragma once
#include <sys/socket.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "proxy_server.hpp"

namespace testing_support {

// Connects to 127.0.0.1:port; returns -1 on failure.
int connect_to(std::uint16_t port);
bool send_all_fd(int fd, const std::string& data);
// Reads until EOF or until `timeout_ms` passes with no data.
std::string read_all(int fd, int timeout_ms = 3000);
// Reads until `marker` is seen in the accumulated data or the timeout passes.
std::string read_until(int fd, const std::string& marker, int timeout_ms = 3000);
// One connection: send, optionally half-close, read to EOF.
std::string exchange(std::uint16_t port, const std::string& raw, bool half_close = false, int timeout_ms = 3000);
std::string body_of(const std::string& response);
int status_of(const std::string& response);
std::string header_of(const std::string& response, const std::string& name);  // "" if absent
std::size_t count_occurrences(const std::string& text, const std::string& needle);

// A scriptable HTTP origin running in-process on an ephemeral loopback port.
class Origin {
public:
    struct Request {
        std::string raw, method, target, body;
        std::string header(const std::string& name) const;
    };
    // Returns the complete raw response. Return "" to close without answering.
    using Handler = std::function<std::string(const Request&)>;
    explicit Origin(Handler handler, bool keep_alive = false);
    ~Origin();
    std::uint16_t port() const { return port_; }
    int requests() const { return requests_; }
    int connections() const { return connections_; }

    static std::string reply(int status, const std::string& body, const std::string& headers = "");

private:
    void accept_loop();
    void serve(int fd);
    Handler handler_;
    bool keep_alive_;
    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> requests_{0}, connections_{0};
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::thread> handlers_;
};

// Accepts connections and hands each socket to `fn` on its own thread (for tunnels, echo and
// WebSocket peers that do not speak plain request/response).
class RawServer {
public:
    explicit RawServer(std::function<void(int fd)> fn);
    ~RawServer();
    std::uint16_t port() const { return port_; }
    int connections() const { return connections_; }

private:
    std::function<void(int)> fn_;
    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> connections_{0};
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::thread> handlers_;
};

// A running proxy on ephemeral ports.
struct Proxy {
    explicit Proxy(proxy::Config config);
    ~Proxy();
    std::uint16_t port() const { return server->port(); }
    std::uint16_t admin() const { return server->admin_port(); }
    std::unique_ptr<proxy::ProxyServer> server;
    std::thread thread;
};

// Config suitable for tests: loopback, ephemeral ports, private destinations allowed.
proxy::Config test_config(proxy::IoMode io, std::initializer_list<std::uint16_t> http_ports = {});

std::string get_request(const std::string& url, const std::string& extra_headers = "", const std::string& version = "HTTP/1.1");

}  // namespace testing_support
