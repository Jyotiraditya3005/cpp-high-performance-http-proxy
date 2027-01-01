#include "socket_manager.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <system_error>

#include "http_common.hpp"

namespace proxy::net {

namespace {
// strerror() may share a static buffer between threads; the category's message() does not.
std::string errno_message(int err) { return std::generic_category().message(err); }
}  // namespace

void Socket::reset() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

std::string Endpoint::text() const {
    char buf[INET6_ADDRSTRLEN] = "?";
    std::uint16_t port = 0;
    if (addr.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(&addr);
        inet_ntop(AF_INET, &a->sin_addr, buf, sizeof(buf));
        port = ntohs(a->sin_port);
    } else if (addr.ss_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&addr);
        inet_ntop(AF_INET6, &a->sin6_addr, buf, sizeof(buf));
        port = ntohs(a->sin6_port);
    }
    return std::string(buf) + ":" + std::to_string(port);
}

void Endpoint::set_port(std::uint16_t port) {
    if (addr.ss_family == AF_INET) reinterpret_cast<sockaddr_in*>(&addr)->sin_port = htons(port);
    else if (addr.ss_family == AF_INET6) reinterpret_cast<sockaddr_in6*>(&addr)->sin6_port = htons(port);
}

Socket listen_on(const std::string& address, std::uint16_t port, bool reuse_port) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, address.c_str(), &addr.sin_addr) != 1)
        throw std::runtime_error("invalid IPv4 bind address: " + address);

    Socket s(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!s.valid()) throw std::runtime_error("socket() failed");
    const int yes = 1;
    setsockopt(s.fd(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (reuse_port) setsockopt(s.fd(), SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes));
    if (::bind(s.fd(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        throw std::runtime_error(std::string("bind() failed: ") + errno_message(errno));
    if (::listen(s.fd(), SOMAXCONN) != 0)
        throw std::runtime_error(std::string("listen() failed: ") + errno_message(errno));
    return s;
}

std::uint16_t local_port(const Socket& socket) {
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (getsockname(socket.fd(), reinterpret_cast<sockaddr*>(&addr), &len) != 0) return 0;
    return ntohs(addr.sin_port);
}

std::string peer_ip(int fd) {
    sockaddr_storage addr{};
    socklen_t len = sizeof(addr);
    char text[INET6_ADDRSTRLEN] = "?";
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) return "?";
    if (addr.ss_family == AF_INET)
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(&addr)->sin_addr, text, sizeof(text));
    else if (addr.ss_family == AF_INET6)
        inet_ntop(AF_INET6, &reinterpret_cast<sockaddr_in6*>(&addr)->sin6_addr, text, sizeof(text));
    return text;
}

// ---------------------------------------------------------------- CIDR and address policy

std::optional<Cidr> Cidr::parse(std::string_view text) {
    Cidr c;
    const auto slash = text.find('/');
    const std::string ip(text.substr(0, slash));
    auto* v4 = reinterpret_cast<sockaddr_in*>(&c.net);
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&c.net);
    int max_bits = 0;
    if (inet_pton(AF_INET, ip.c_str(), &v4->sin_addr) == 1) {
        v4->sin_family = AF_INET;
        max_bits = 32;
    } else if (inet_pton(AF_INET6, ip.c_str(), &v6->sin6_addr) == 1) {
        v6->sin6_family = AF_INET6;
        max_bits = 128;
    } else {
        return std::nullopt;
    }
    c.bits = max_bits;
    if (slash != std::string_view::npos) {
        const auto b = http::parse_number(text.substr(slash + 1));
        if (!b || static_cast<int>(*b) > max_bits) return std::nullopt;
        c.bits = static_cast<int>(*b);
    }
    return c;
}

bool Cidr::contains(const sockaddr* addr) const {
    if (addr->sa_family != net.ss_family) return false;
    const unsigned char* a;
    const unsigned char* b;
    if (addr->sa_family == AF_INET) {
        a = reinterpret_cast<const unsigned char*>(&reinterpret_cast<const sockaddr_in*>(addr)->sin_addr);
        b = reinterpret_cast<const unsigned char*>(&reinterpret_cast<const sockaddr_in*>(&net)->sin_addr);
    } else {
        a = reinterpret_cast<const unsigned char*>(&reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr);
        b = reinterpret_cast<const unsigned char*>(&reinterpret_cast<const sockaddr_in6*>(&net)->sin6_addr);
    }
    const int full = bits / 8;
    if (std::memcmp(a, b, static_cast<std::size_t>(full)) != 0) return false;
    const int rem = bits % 8;
    if (!rem) return true;
    const auto mask = static_cast<unsigned char>(0xFF << (8 - rem));
    return (a[full] & mask) == (b[full] & mask);
}

namespace {

bool blocked_v4(std::uint32_t ip) {  // host byte order
    const auto in = [ip](std::uint32_t net, int bits) {
        return (ip >> (32 - bits)) == (net >> (32 - bits));
    };
    return in(0x00000000, 8) || in(0x0A000000, 8) || in(0x64400000, 10) || in(0x7F000000, 8) ||
           in(0xA9FE0000, 16) || in(0xAC100000, 12) || in(0xC0000000, 24) ||
           in(0xC0000200, 24) || in(0xC0586300, 24) || in(0xC0A80000, 16) ||
           in(0xC6120000, 15) || in(0xC6336400, 24) || in(0xCB007100, 24) ||
           in(0xE0000000, 4) || in(0xF0000000, 4);
}

// IPv4 embedded in an IPv4-mapped (::ffff:a.b.c.d) IPv6 address.
bool mapped_v4(const unsigned char* b, std::uint32_t& ip) {
    static const unsigned char prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (std::memcmp(b, prefix, 12) != 0) return false;
    ip = (std::uint32_t(b[12]) << 24) | (std::uint32_t(b[13]) << 16) | (std::uint32_t(b[14]) << 8) | b[15];
    return true;
}

}  // namespace

bool is_blocked_address(const sockaddr* addr) {
    if (addr->sa_family == AF_INET)
        return blocked_v4(ntohl(reinterpret_cast<const sockaddr_in*>(addr)->sin_addr.s_addr));
    if (addr->sa_family == AF_INET6) {
        const auto* b = reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr.s6_addr;
        std::uint32_t mapped = 0;
        if (mapped_v4(b, mapped)) return blocked_v4(mapped);  // ::ffff:a.b.c.d is judged as a.b.c.d
        if ((b[0] & 0xE0) != 0x20) return true;         // only global unicast 2000::/3
        if (b[0] == 0x20 && b[1] == 0x02) return true;  // 6to4 can embed a private IPv4
        if (b[0] == 0x20 && b[1] == 0x01) {
            if (b[2] == 0x00 && b[3] == 0x00) return true;  // Teredo
            if (b[2] == 0x0d && b[3] == 0xb8) return true;  // documentation
        }
        return false;
    }
    return true;
}

bool is_metadata_address(const sockaddr* addr) {
    if (addr->sa_family == AF_INET) {
        const auto ip = ntohl(reinterpret_cast<const sockaddr_in*>(addr)->sin_addr.s_addr);
        return ip == 0xA9FEA9FE      // 169.254.169.254: AWS, GCP, Azure, OpenStack
               || ip == 0xA9FEA97C   // 169.254.169.124
               || ip == 0x646464C8;  // 100.100.100.200: Alibaba Cloud
    }
    if (addr->sa_family == AF_INET6) {
        const auto* b = reinterpret_cast<const sockaddr_in6*>(addr)->sin6_addr.s6_addr;
        std::uint32_t v4 = 0;
        if (mapped_v4(b, v4)) {
            sockaddr_in m{};
            m.sin_family = AF_INET;
            m.sin_addr.s_addr = htonl(v4);
            return is_metadata_address(reinterpret_cast<sockaddr*>(&m));
        }
        static const unsigned char aws[16] = {0xfd, 0, 0x0e, 0xc2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x54};
        return std::memcmp(b, aws, 16) == 0;  // fd00:ec2::254
    }
    return false;
}

Resolution filter(const std::vector<Endpoint>& endpoints, const AddressPolicy* policy) {
    Resolution out;
    for (const auto& e : endpoints) {
        const auto* sa = reinterpret_cast<const sockaddr*>(&e.addr);
        if (policy) {
            std::uint32_t v4 = 0;
            sockaddr_in unmapped{};
            const sockaddr* effective = sa;
            if (sa->sa_family == AF_INET6 &&
                mapped_v4(reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr.s6_addr, v4)) {
                unmapped.sin_family = AF_INET;  // judge ::ffff:10.0.0.1 as 10.0.0.1
                unmapped.sin_addr.s_addr = htonl(v4);
                effective = reinterpret_cast<const sockaddr*>(&unmapped);
            }
            const auto in = [&](const std::vector<Cidr>& list) {
                return std::any_of(list.begin(), list.end(), [&](const Cidr& c) { return c.contains(effective); });
            };
            const bool blocked = is_metadata_address(effective) || in(policy->deny) ||
                                 (!policy->allow_private && !in(policy->allow) && is_blocked_address(effective));
            if (blocked) {
                out.blocked = true;
                continue;
            }
        }
        out.endpoints.push_back(e);
    }
    return out;
}

std::vector<Endpoint> lookup(const std::string& host, std::uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    std::vector<Endpoint> out;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list) != 0) return out;
    for (auto* it = list; it != nullptr; it = it->ai_next) {
        Endpoint e;
        std::memcpy(&e.addr, it->ai_addr, it->ai_addrlen);
        e.len = it->ai_addrlen;
        out.push_back(e);
    }
    freeaddrinfo(list);
    return out;
}

Socket start_connect(const Endpoint& endpoint) {
    Socket s(::socket(endpoint.addr.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!s.valid()) return s;
    const int yes = 1;
    setsockopt(s.fd(), IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    if (::connect(s.fd(), reinterpret_cast<const sockaddr*>(&endpoint.addr), endpoint.len) != 0 &&
        errno != EINPROGRESS)
        s.reset();
    return s;
}

bool connect_succeeded(int fd) {
    int error = 0;
    socklen_t len = sizeof(error);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 && error == 0;
}

bool wait_for(int fd, short events, std::chrono::milliseconds timeout, const std::atomic<bool>& stop) {
    using clock = std::chrono::steady_clock;
    const auto deadline = clock::now() + timeout;
    while (!stop) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - clock::now());
        if (left.count() <= 0) return false;
        pollfd p{fd, events, 0};
        // Short slices so shutdown is noticed quickly.
        const int rc = ::poll(&p, 1, static_cast<int>(std::min<long long>(left.count(), 100)));
        if (rc > 0) return true;
        if (rc < 0 && errno != EINTR) return false;
    }
    return false;
}

ssize_t recv_some(int fd, char* buffer, std::size_t size, std::chrono::milliseconds timeout,
                  const std::atomic<bool>& stop) {
    while (wait_for(fd, POLLIN, timeout, stop)) {
        const ssize_t n = ::recv(fd, buffer, size, 0);
        if (n >= 0) return n;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    }
    return -1;
}

bool send_all(int fd, std::string_view data, std::chrono::milliseconds timeout,
              const std::atomic<bool>& stop) {
    while (!data.empty()) {
        const ssize_t n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (n > 0) {
            data.remove_prefix(static_cast<std::size_t>(n));
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!wait_for(fd, POLLOUT, timeout, stop)) return false;
        } else if (!(n < 0 && errno == EINTR)) {
            return false;
        }
    }
    return true;
}

}  // namespace proxy::net
