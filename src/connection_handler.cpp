#include "connection_handler.hpp"

#include <poll.h>

#include <algorithm>
#include <cerrno>
#include <thread>

#include "http_forwarder.hpp"
#include "logger.hpp"
#include "util.hpp"

namespace proxy {
namespace {

using Clock = std::chrono::steady_clock;

struct Exchange {
    Shared& sh;
    Gateway& gw;
    const Config& cfg;
    const std::atomic<bool>& stop;
    int fd;
    std::string id;
    std::uint64_t bytes_out = 0;
    int status = 0;
    std::string cache_state, backend;
};

std::string request_id_of(const HttpRequest& r) {
    const auto given = http::find(r.headers, "X-Request-ID");
    if (given && !given->empty() && given->size() <= 64 &&
        std::all_of(given->begin(), given->end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_' || c == '.';
        }))
        return *given;
    return util::random_hex(8);
}

bool send_client(Exchange& q, std::string_view data) {
    if (!net::send_all(q.fd, data, q.cfg.timeouts.idle, q.stop)) return false;
    q.bytes_out += data.size();
    q.sh.metrics.bytes_out.fetch_add(data.size(), std::memory_order_relaxed);
    return true;
}

void fail(Exchange& q, int status, std::string_view reason, const std::string& extra = {}) {
    q.status = status;
    q.sh.metrics.count_status(status);
    send_client(q, http::error_response(status, reason, extra + "X-Request-ID: " + q.id + "\r\n"));
}

// Resolves and connects. On failure `status` says what to tell the client.
net::Socket open_upstream(Exchange& q, const Target& target, int& status) {
    auto& m = q.sh.metrics;
    auto raw = q.sh.resolver.cached(target.host, target.port);
    if (!raw) raw = q.sh.resolver.resolve(target.host, target.port);
    const auto resolved = net::filter(*raw, target.trusted ? nullptr : &q.gw.address_policy());
    if (resolved.endpoints.empty()) {
        status = resolved.blocked ? 403 : 502;
        if (resolved.blocked) {
            m.acl_denied.fetch_add(1, std::memory_order_relaxed);
            log::audit("destination_blocked", {{"host", target.host}, {"request_id", q.id}});
        }
        return {};
    }
    status = 502;
    for (const auto& endpoint : resolved.endpoints) {
        const auto start = Clock::now();
        auto s = net::start_connect(endpoint);
        if (s.valid() && net::wait_for(s.fd(), POLLOUT, q.cfg.timeouts.connect, q.stop) &&
            net::connect_succeeded(s.fd())) {
            m.upstream_connects.fetch_add(1, std::memory_order_relaxed);
            m.connect_seconds.observe(std::chrono::duration<double>(Clock::now() - start).count());
            return s;
        }
        m.upstream_connect_failures.fetch_add(1, std::memory_order_relaxed);
    }
    return {};
}

// Copies bytes both ways without looking inside them. Each direction has its own bounded
// buffer, so a slow reader on one side never stalls the other direction.
void tunnel(Exchange& q, int client, int origin, const std::string& early) {
    constexpr std::size_t kHigh = 64 * 1024;
    struct Dir {
        int from, to;
        std::string pending;
        bool eof = false, shut = false;
    };
    Dir up{client, origin, early}, down{origin, client, {}};
    q.sh.metrics.active_tunnels.fetch_add(1);
    char buf[16 * 1024];
    auto last = Clock::now();
    while (!q.stop && !(up.shut && down.shut)) {
        pollfd fds[2] = {{client, 0, 0}, {origin, 0, 0}};
        if (!up.eof && up.pending.size() < kHigh) fds[0].events |= POLLIN;
        if (!down.pending.empty()) fds[0].events |= POLLOUT;
        if (!down.eof && down.pending.size() < kHigh) fds[1].events |= POLLIN;
        if (!up.pending.empty()) fds[1].events |= POLLOUT;
        const int rc = ::poll(fds, 2, 100);
        if (rc < 0 && errno != EINTR) break;
        if (rc <= 0) {
            if (Clock::now() - last > q.cfg.timeouts.tunnel_idle) break;
            continue;
        }
        bool broken = false;
        for (auto* d : {&up, &down}) {
            const auto& reader = fds[d == &up ? 0 : 1];
            const auto& writer = fds[d == &up ? 1 : 0];
            if ((reader.revents & (POLLIN | POLLHUP | POLLERR)) && !d->eof && d->pending.size() < kHigh) {
                const ssize_t n = ::recv(d->from, buf, sizeof(buf), 0);
                if (n > 0) {
                    d->pending.append(buf, static_cast<std::size_t>(n));
                    last = Clock::now();
                } else if (n == 0) {
                    d->eof = true;
                } else if (errno != EAGAIN && errno != EINTR) {
                    broken = true;
                }
            }
            if ((writer.revents & POLLOUT) && !d->pending.empty()) {
                const ssize_t n = ::send(d->to, d->pending.data(), d->pending.size(), MSG_NOSIGNAL);
                if (n > 0) {
                    d->pending.erase(0, static_cast<std::size_t>(n));
                    if (d == &down) q.bytes_out += static_cast<std::uint64_t>(n);
                    last = Clock::now();
                } else if (errno != EAGAIN && errno != EINTR) {
                    broken = true;
                }
            }
            if (d->eof && d->pending.empty() && !d->shut) {
                ::shutdown(d->to, SHUT_WR);  // pass the half-close on
                d->shut = true;
            }
        }
        if (broken) break;
    }
    q.sh.metrics.active_tunnels.fetch_sub(1);
}

bool idempotent(const std::string& m) {
    return m == "GET" || m == "HEAD" || m == "OPTIONS" || m == "PUT" || m == "DELETE";
}

void backoff(Exchange& q, int attempt) {
    const auto& u = q.cfg.upstream;
    const auto cap = std::min<long long>(u.backoff_max_ms, static_cast<long long>(u.backoff_base_ms) << std::min(attempt, 16));
    const auto wait = static_cast<long long>(util::random_u64() % static_cast<std::uint64_t>(cap + 1));  // full jitter
    for (long long waited = 0; waited < wait && !q.stop; waited += 5)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

void forward(Exchange& q, const HttpRequest& req, Plan& plan, RequestCtx& ctx, const std::string& leftover) {
    auto& d = plan.decision;
    auto& m = q.sh.metrics;
    std::vector<const Backend*> tried;
    const auto idle = q.cfg.timeouts.idle;

    for (int attempt = 0;; ++attempt) {
        q.backend = d.lease ? d.lease.get()->name : std::string();
        int fail_status = 502;
        bool retryable = true;
        auto origin = open_upstream(q, d.target, fail_status);
        if (origin.valid()) {
            UpstreamRequestInfo info;
            info.reverse = d.route != nullptr;
            if (d.route && d.route->host_header == "backend") info.host_header = d.lease.get()->name;
            info.client_ip = ctx.client_ip;
            info.via = q.sh.via_token;
            info.request_id = q.id;
            info.keep_alive = false;
            info.revalidate = plan.stale;

            RelayInit init;
            init.shared = &q.sh;
            init.head_request = req.method == "HEAD";
            init.upgrade_request = req.websocket;
            init.client_http10 = req.http10();
            init.client_keep_alive = false;
            init.allow_keep_alive = false;
            init.cache_enabled = q.cfg.cache.enabled;
            init.via = q.sh.via_token;
            init.request_id = q.id;
            init.x_cache = plan.cache_state;
            init.cache_key = plan.cache_key;
            init.invalidate_key = plan.invalidate_key;
            init.cache_ns = d.cache_namespace;
            init.host = req.host;
            init.port = req.port;
            init.request_headers = &req.headers;
            init.stale = plan.stale;
            ResponseRelay relay(std::move(init));

            bool sent = net::send_all(origin.fd(), build_upstream_request(req, info), idle, q.stop);
            char buf[16 * 1024];
            std::string out;
            bool malformed = false, eof = false;
            while (sent && !relay.complete() && !relay.upgraded()) {
                const auto wait = relay.head_sent() ? idle : q.cfg.timeouts.upstream_header;
                const auto n = net::recv_some(origin.fd(), buf, sizeof(buf), wait, q.stop);
                if (n == 0) { relay.finish(); eof = true; break; }
                if (n < 0) break;
                out.clear();
                if (!relay.feed({buf, static_cast<std::size_t>(n)}, out)) { malformed = true; break; }
                if (!out.empty() && !send_client(q, out)) return;  // client went away
                if (plan.flight && relay.head_sent() && !relay.cache_candidate()) plan.flight->finish(true);
            }
            if (relay.head_sent() && q.status == 0) {
                q.status = relay.status();
                m.count_status(q.status);
                q.cache_state = std::string(relay.cache_state());
            }
            if (relay.upgraded()) {
                d.lease.success();
                plan.flight.reset();
                m.websocket_upgrades.fetch_add(1, std::memory_order_relaxed);
                tunnel(q, q.fd, origin.fd(), leftover);
                return;
            }
            if (relay.complete()) {
                d.lease.success();
                plan.flight.reset();  // the cache already holds the result; wake the waiters
                return;
            }
            d.lease.failure();
            if (relay.head_sent()) {  // too late for an error page: cut the connection
                m.truncated_responses.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            fail_status = (malformed || eof) ? 502 : 504;  // EOF is a bad gateway; only silence is a timeout
            retryable = !malformed && idempotent(req.method);
        } else if (d.lease) {
            d.lease.failure();
        }

        // Retry on another backend, within the route's budget.
        auto* route = d.route.get();
        if (!route || attempt >= route->retries || !retryable || !route->budget.try_retry()) {
            fail(q, fail_status, http::reason_phrase(fail_status));
            return;
        }
        tried.push_back(d.lease.get());
        d.lease = {};  // release the previous claim (its outcome is already recorded)
        backoff(q, attempt);
        d.lease = q.gw.repick(*route, d.hash_input, tried);
        if (!d.lease) {
            fail(q, 503, "No Healthy Backend");
            return;
        }
        d.target = {d.lease.get()->host, d.lease.get()->port, true};
        m.upstream_retries.fetch_add(1, std::memory_order_relaxed);
    }
}

// Close politely: half-close, then swallow whatever the client still sends so that the
// kernel does not answer unread data with a reset that destroys our response.
void linger_close(int fd, const std::atomic<bool>& stop) {
    ::shutdown(fd, SHUT_WR);
    char buf[1024];
    const auto deadline = Clock::now() + std::chrono::milliseconds(500);
    while (!stop && Clock::now() < deadline) {
        if (!net::wait_for(fd, POLLIN, std::chrono::milliseconds(100), stop)) continue;
        if (::recv(fd, buf, sizeof(buf), 0) <= 0 && errno != EAGAIN) break;
    }
}

}  // namespace

void handle_connection(net::Socket client, ConnLimiter::Permit /*permit*/, Shared& sh,
                       const std::atomic<bool>& stop) {
    const auto gw = sh.gateway();
    const Config& cfg = gw->config();
    const int fd = client.fd();
    const auto start = Clock::now();
    auto& m = sh.metrics;
    m.active_connections.fetch_add(1);
    struct Done { Metrics& m; ~Done() { m.active_connections.fetch_sub(1); } } done{m};

    ParserLimits limits{cfg.limits.max_header_bytes, cfg.limits.max_body_bytes,
                        cfg.server.mode == ProxyMode::Reverse};
    RequestParser parser(limits);
    auto status = RequestParser::Status::NeedMore;
    char buffer[4096];
    Exchange q{sh, *gw, cfg, stop, fd, util::random_hex(8), 0, 0, {}, {}};

    const auto deadline = start + cfg.timeouts.header;
    while (status == RequestParser::Status::NeedMore) {
        // One overall deadline, so trickling a byte at a time cannot hold a worker forever.
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        const auto n = net::recv_some(fd, buffer, sizeof(buffer), left, stop);
        if (n <= 0) {
            if (n < 0 && !stop && Clock::now() >= deadline) {
                m.timeouts.fetch_add(1, std::memory_order_relaxed);
                fail(q, 408, "Request Timeout");
            }
            return linger_close(fd, stop);
        }
        m.bytes_in.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
        status = parser.feed({buffer, static_cast<std::size_t>(n)});
        if (status == RequestParser::Status::NeedMore && parser.take_continue() &&
            !net::send_all(fd, "HTTP/1.1 100 Continue\r\n\r\n", cfg.timeouts.idle, stop))
            return;
    }
    if (status == RequestParser::Status::Error) {
        fail(q, parser.error_status(), parser.error_reason());
        return linger_close(fd, stop);
    }

    HttpRequest request = parser.request();
    request.keep_alive = false;  // this engine closes after every response, and must say so on every path (hits too)
    m.requests.fetch_add(1, std::memory_order_relaxed);
    RequestCtx ctx;
    ctx.client_ip = net::peer_ip(fd);
    ctx.request_id = request_id_of(request);
    q.id = ctx.request_id;

    Plan plan;
    for (int round = 0; round < 4; ++round) {
        plan = make_plan(sh, *gw, request, ctx);
        if (plan.kind == Plan::Kind::NeedAuth) {
            ctx.auth = plan.auth_job();
        } else if (plan.kind == Plan::Kind::Coalesce) {
            plan.wait_on->wait_for(cfg.timeouts.coalesce);
            ctx.no_coalesce = true;  // whatever happened, fetch it ourselves next
        } else {
            break;
        }
    }

    switch (plan.kind) {
        case Plan::Kind::Reply:
            q.status = plan.status;
            q.cache_state = plan.cache_state;
            m.count_status(plan.status);
            send_client(q, plan.reply);
            break;
        case Plan::Kind::Forward:
            forward(q, request, plan, ctx, parser.leftover());
            break;
        case Plan::Kind::Tunnel: {
            int fail_status = 502;
            auto origin = open_upstream(q, plan.decision.target, fail_status);
            if (!origin.valid()) {
                fail(q, fail_status, http::reason_phrase(fail_status));
                break;
            }
            q.status = 200;
            m.tunnels.fetch_add(1, std::memory_order_relaxed);
            m.count_status(200);
            if (send_client(q, "HTTP/1.1 200 Connection Established\r\n\r\n"))
                tunnel(q, fd, origin.fd(), parser.leftover());
            break;
        }
        default:  // authentication or coalescing never settled: treat as a refusal
            fail(q, 503, "Service Unavailable");
    }

    m.request_seconds.observe(std::chrono::duration<double>(Clock::now() - start).count());
    if (log::access_enabled())
        log::access({{"request_id", q.id}, {"client", ctx.client_ip}, {"method", request.method},
                     {"host", request.host}, {"path", request.is_connect() ? "" : request.path.substr(0, request.path.find('?'))},
                     {"status", std::to_string(q.status)}, {"bytes", std::to_string(q.bytes_out)},
                     {"ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count())},
                     {"cache", q.cache_state}, {"backend", q.backend}});
    linger_close(fd, stop);
}

}  // namespace proxy
