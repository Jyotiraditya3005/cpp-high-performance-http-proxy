#pragma once
#include <sys/socket.h>
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace proxy::net {

// Move-only owner of a file descriptor.
class Socket {
public:
    Socket() = default;
    explicit Socket(int fd) : fd_(fd) {}
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { reset(); }

    int fd() const { return fd_; }
    bool valid() const { return fd_ >= 0; }
    int release() { return std::exchange(fd_, -1); }
    void reset();

private:
    int fd_ = -1;
};

struct Endpoint {
    sockaddr_storage addr{};
    socklen_t len = 0;
    std::string text() const;  // "ip:port", used as the connection-pool key
    void set_port(std::uint16_t port);
};

// A network in CIDR notation (IPv4 or IPv6).
struct Cidr {
    sockaddr_storage net{};
    int bits = 0;
    static std::optional<Cidr> parse(std::string_view text);
    bool contains(const sockaddr* addr) const;
};

// Destination policy applied to resolved addresses. Every connection is checked, and the
// check is made on the very addresses that are then connected to, so a second DNS answer
// cannot slip in (DNS rebinding).
struct AddressPolicy {
    bool allow_private = false;
    std::vector<Cidr> allow;  // exempt from the private-range block (never from metadata)
    std::vector<Cidr> deny;   // always blocked
};

struct Resolution {
    std::vector<Endpoint> endpoints;
    bool blocked = false;  // an address was refused by policy
};

// Creates a non-blocking listening socket. Throws std::runtime_error on failure.
Socket listen_on(const std::string& address, std::uint16_t port, bool reuse_port = false);
std::uint16_t local_port(const Socket& socket);
std::string peer_ip(int fd);  // numeric address without port, "?" on error

// True for loopback, private, link-local, multicast and reserved addresses.
bool is_blocked_address(const sockaddr* addr);
// True for cloud instance-metadata endpoints; blocked even when private ranges are allowed.
bool is_metadata_address(const sockaddr* addr);
// nullptr policy = trusted destination (configured backend), nothing filtered.
Resolution filter(const std::vector<Endpoint>& endpoints, const AddressPolicy* policy);
// Raw getaddrinfo, port already set. Empty on failure.
std::vector<Endpoint> lookup(const std::string& host, std::uint16_t port);

// Starts a non-blocking connect. An invalid socket means immediate failure.
Socket start_connect(const Endpoint& endpoint);
bool connect_succeeded(int fd);

// poll()-based helpers for the thread-per-connection mode.
bool wait_for(int fd, short events, std::chrono::milliseconds timeout, const std::atomic<bool>& stop);
ssize_t recv_some(int fd, char* buffer, std::size_t size, std::chrono::milliseconds timeout,
                  const std::atomic<bool>& stop);
bool send_all(int fd, std::string_view data, std::chrono::milliseconds timeout,
              const std::atomic<bool>& stop);

}  // namespace proxy::net
