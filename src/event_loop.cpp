// Multi-reactor, non-blocking proxy engine built on epoll.
//
// Each Reactor owns an epoll instance, a SO_REUSEPORT listening socket and every connection
// accepted on it, and runs on one thread; reactors share only the cache, the limiters and
// the metrics. Blocking work (getaddrinfo, password hashing) runs on Workers and comes back
// through an eventfd-backed inbox.
//
// A client connection is a small state machine (St below) that can serve many requests in
// sequence (keep-alive and pipelining; responses stay in request order because the next
// request is only parsed after the previous response has been queued).
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <deque>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>

#include "http_forwarder.hpp"
#include "logger.hpp"
#include "reactor.hpp"
#include "util.hpp"

namespace proxy {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kHigh = 256 * 1024;  // stop reading one side when this much waits for the other
constexpr std::uint64_t kListenerTag = (1u << 2) | 3;
constexpr std::uint64_t kWakeTag = (2u << 2) | 3;
constexpr std::uint64_t kFirstId = 16;

enum class St { ReadReq, Auth, Coalesce, Resolve, Connect, Backoff, Exchange, Tunnel, Respond, Linger };

bool idempotent(const std::string& m) {
    return m == "GET" || m == "HEAD" || m == "OPTIONS" || m == "PUT" || m == "DELETE";
}

}  // namespace

struct Reactor::Impl {
    struct Conn;
    using Task = std::function<void(Impl&)>;

    // Cross-thread mailbox. Workers hold it weakly, so a result that arrives after the reactor
    // is gone is simply dropped.
    struct Inbox {
        std::mutex mutex;
        std::vector<Task> tasks;
        net::Socket wake{::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
        void post(Task t) {
            {
                std::lock_guard lock(mutex);
                tasks.push_back(std::move(t));
            }
            const std::uint64_t one = 1;
            [[maybe_unused]] const auto n = ::write(wake.fd(), &one, sizeof(one));
        }
    };

    struct Conn {
        Conn(std::uint64_t id_, MemoryBudget* b) : id(id_), in(b), cout(b), uout(b) {}
        std::uint64_t id;
        net::Socket cs;
        std::string ip;
        std::optional<ConnLimiter::Permit> permit;
        Buffer in, cout;
        bool c_eof = false, c_shut = false;
        std::uint32_t c_reg = 0;

        net::Socket us;
        Buffer uout;
        bool u_eof = false, u_shut = false;
        std::uint32_t u_reg = 0;
        bool up_reused = false, force_fresh = false, stale_retried = false;
        bool up_sent_any = false, got_bytes = false, up_keepalive = false;

        St st = St::ReadReq;
        std::shared_ptr<Gateway> gw;
        std::unique_ptr<RequestParser> parser;
        RequestCtx rctx;
        Plan plan;
        std::unique_ptr<ResponseRelay> relay;
        std::vector<net::Endpoint> eps;
        std::size_t ep_next = 0;
        std::vector<const Backend*> tried;
        int attempt = 0;
        Clock::time_point t_first_byte, t_connect, deadline, total_deadline, scheduled = Clock::time_point::max();
        std::uint64_t seq = 0;
        unsigned served = 0;
        bool keep = false, req_started = false, body_timer = false, logged = false, tunnel_counted = false;
        bool dead = false;
        int status = 0;
        std::uint64_t bytes_out = 0;
        std::string cache_state, backend_name, up_key;
    };

    struct Timer {
        Clock::time_point when;
        std::uint64_t id;
        bool operator>(const Timer& o) const { return when > o.when; }
    };
    struct Idle {
        net::Socket socket;
        std::string key;
        Clock::time_point since;
    };

    Impl(std::size_t index, Shared& sh, net::Socket listener, Workers& workers, bool pin)
        : index_(index), sh_(sh), listener_(std::move(listener)), workers_(workers),
          inbox_(std::make_shared<Inbox>()), epoll_(::epoll_create1(EPOLL_CLOEXEC)),
          spare_(::open("/dev/null", O_RDONLY | O_CLOEXEC)), pin_(pin) {
        if (!epoll_.valid() || !inbox_->wake.valid()) throw std::runtime_error("epoll setup failed");
        add(listener_.fd(), kListenerTag, EPOLLIN);
        add(inbox_->wake.fd(), kWakeTag, EPOLLIN);
        refresh_gateway();
    }

    // ------------------------------------------------------------------ epoll plumbing

    void add(int fd, std::uint64_t tag, std::uint32_t events) {
        epoll_event e{};
        e.events = events;
        e.data.u64 = tag;
        if (::epoll_ctl(epoll_.fd(), EPOLL_CTL_ADD, fd, &e) != 0) throw std::runtime_error("epoll_ctl failed");
    }

    void reg(Conn& c, bool upstream, std::uint32_t mask) {
        net::Socket& s = upstream ? c.us : c.cs;
        std::uint32_t& cur = upstream ? c.u_reg : c.c_reg;
        if (!s.valid() || mask == cur) return;
        epoll_event e{};
        e.events = mask;
        e.data.u64 = (c.id << 2) | (upstream ? 1u : 0u);
        const int op = mask == 0 ? EPOLL_CTL_DEL : cur == 0 ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
        if (::epoll_ctl(epoll_.fd(), op, s.fd(), &e) != 0) c.dead = true;
        cur = mask;
    }

    std::uint32_t wanted_client(const Conn& c) const {
        std::uint32_t m = c.cout.empty() ? 0u : static_cast<std::uint32_t>(EPOLLOUT);
        bool read = !c.c_eof;
        if (c.st == St::Tunnel) read = read && c.uout.size() < kHigh;
        else if (c.st != St::Linger) read = read && c.in.size() < gw_->config().limits.max_pipeline_bytes;
        return read ? m | EPOLLIN : m;
    }

    std::uint32_t wanted_up(const Conn& c) const {
        if (!c.us.valid()) return 0;
        if (c.st == St::Connect) return EPOLLOUT;
        if (c.st != St::Exchange && c.st != St::Tunnel) return 0;
        std::uint32_t m = c.uout.empty() ? 0u : static_cast<std::uint32_t>(EPOLLOUT);
        if (!c.u_eof && c.cout.size() < kHigh) m |= EPOLLIN;
        return m;
    }

    void update(Conn& c) {
        reg(c, false, wanted_client(c));
        reg(c, true, wanted_up(c));
    }

    void close_upstream(Conn& c) {
        c.us.reset();  // closing removes it from epoll
        c.u_reg = 0;
        c.u_eof = c.u_shut = false;
        c.uout.clear();
    }

    // ------------------------------------------------------------------ timers

    void set_deadline(Conn& c, Clock::time_point when) {
        c.deadline = std::min(when, c.total_deadline);
        if (c.deadline < c.scheduled) {
            c.scheduled = c.deadline;
            timers_.push({c.deadline, c.id});
        }
    }

    void run_timers(Clock::time_point now) {
        while (!timers_.empty() && timers_.top().when <= now) {
            const auto t = timers_.top();
            timers_.pop();
            const auto it = conns_.find(t.id);
            if (it == conns_.end() || t.when != it->second->scheduled) continue;  // stale entry
            Conn& c = *it->second;
            c.scheduled = Clock::time_point::max();
            if (c.deadline > now) {  // the deadline moved later since this entry was queued
                c.scheduled = c.deadline;
                timers_.push({c.deadline, c.id});
                continue;
            }
            on_timeout(c, now);
            settle(c);
        }
    }

    void on_timeout(Conn& c, Clock::time_point now) {
        sh_.metrics.timeouts.fetch_add(1, std::memory_order_relaxed);
        const bool total = now >= c.total_deadline && c.st != St::ReadReq && c.st != St::Tunnel;
        switch (c.st) {
            case St::ReadReq:
                if (c.req_started) reply_error(c, 408, "Request Timeout");
                else c.dead = true;  // idle keep-alive connection
                break;
            case St::Coalesce:
                c.rctx.no_coalesce = true;
                run_plan(c);
                break;
            case St::Connect:
                if (total) upstream_failed(c, 504, "Gateway Timeout");
                else { sh_.metrics.upstream_connect_failures.fetch_add(1); connect_next(c); }
                break;
            case St::Backoff:
                retry_after_backoff(c);
                break;
            case St::Auth:
            case St::Resolve:
                reply_error(c, 504, "Gateway Timeout");
                break;
            case St::Exchange:
                if (c.relay && c.relay->head_sent()) { sh_.metrics.truncated_responses.fetch_add(1); c.dead = true; }
                else upstream_failed(c, 504, "Gateway Timeout");
                break;
            default:
                c.dead = true;  // Tunnel, Respond and Linger: idle or too slow
        }
    }

    // ------------------------------------------------------------------ accepting

    void accept_ready() {
        for (int i = 0; i < 64; ++i) {  // bounded so one busy listener cannot starve the others
            const int fd = ::accept4(listener_.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (fd < 0) {
                if (errno == EMFILE || errno == ENFILE) shed_one();
                else if (errno == ECONNABORTED || errno == EINTR) continue;
                return;
            }
            net::Socket s(fd);
            auto& m = sh_.metrics;
            m.connections_accepted.fetch_add(1, std::memory_order_relaxed);
            const auto& cfg = gw_->config();
            const auto refuse = [&](int status, const char* reason) {
                m.connections_rejected.fetch_add(1, std::memory_order_relaxed);
                const auto reply = http::error_response(status, reason);
                [[maybe_unused]] const auto n = ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            };
            if (sh_.draining || static_cast<std::size_t>(m.active_connections.load()) >= cfg.server.max_connections) {
                refuse(503, "Service Unavailable");
                continue;
            }
            if (sh_.budget.over()) {  // memory budget exhausted: shed load instead of growing
                m.overload_rejected.fetch_add(1, std::memory_order_relaxed);
                refuse(503, "Service Unavailable");
                continue;
            }
            auto ip = net::peer_ip(fd);
            auto permit = sh_.limiters.connections.acquire(ip, cfg.limits.max_conns_per_ip);
            if (!permit) {
                refuse(429, "Too Many Connections");
                log::audit("connection_limit", {{"client", ip}});
                continue;
            }
            const int yes = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            auto conn = std::make_unique<Conn>(next_id_++, &sh_.budget);
            Conn& c = *conn;
            c.cs = std::move(s);
            c.ip = std::move(ip);
            c.permit = std::move(permit);
            c.total_deadline = Clock::time_point::max();
            m.active_connections.fetch_add(1);
            conns_.emplace(c.id, std::move(conn));
            enter_read(c, false);
            update(c);
        }
    }

    // Out of descriptors: borrow the spare one to accept and immediately refuse a connection,
    // instead of leaving it queued forever or sleeping the loop.
    void shed_one() {
        spare_.reset();
        const int fd = ::accept4(listener_.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd >= 0) {
            const auto reply = http::error_response(503, "Service Unavailable");
            [[maybe_unused]] const auto n = ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            ::close(fd);
            sh_.metrics.connections_rejected.fetch_add(1, std::memory_order_relaxed);
            sh_.metrics.overload_rejected.fetch_add(1, std::memory_order_relaxed);
        }
        spare_ = net::Socket(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    }

    // Prepare to read the next request. `idle` distinguishes a kept-alive connection (long
    // idle allowance) from a fresh one (the request must arrive within the header timeout).
    void enter_read(Conn& c, bool idle) {
        const auto& t = gw_->config().timeouts;
        c.st = St::ReadReq;
        c.req_started = false;
        c.body_timer = false;
        c.total_deadline = Clock::time_point::max();
        set_deadline(c, Clock::now() + (idle ? t.idle : t.header));
    }

    // ------------------------------------------------------------------ dispatch

    Conn* find(std::uint64_t id) {
        const auto it = conns_.find(id);
        return it == conns_.end() ? nullptr : it->second.get();
    }

    void dispatch(const epoll_event& ev) {
        const auto tag = ev.data.u64;
        const auto kind = tag & 3;
        if (kind == 3) {
            if (tag == kListenerTag) accept_ready();
            else run_inbox();
            return;
        }
        if (kind == 2) {
            idle_event(tag >> 2);
            return;
        }
        Conn* c = find(tag >> 2);
        if (!c) return;  // closed earlier in this batch
        if (kind == 0) client_event(*c, ev.events);
        else upstream_event(*c, ev.events);
        settle(*c);
    }

    void run_inbox() {
        std::uint64_t n = 0;
        [[maybe_unused]] const auto r = ::read(inbox_->wake.fd(), &n, sizeof(n));
        std::vector<Task> tasks;
        {
            std::lock_guard lock(inbox_->mutex);
            tasks.swap(inbox_->tasks);
        }
        for (auto& t : tasks) t(*this);
    }

    void client_event(Conn& c, std::uint32_t ev) {
        if (ev & EPOLLERR) { c.dead = true; return; }
        if ((ev & EPOLLOUT) && !flush_client(c)) return;
        if (ev & (EPOLLIN | EPOLLHUP)) read_client(c);
        if ((ev & EPOLLHUP) && c.st != St::Tunnel) c.dead = true;  // both directions are gone
    }

    void upstream_event(Conn& c, std::uint32_t ev) {
        if (c.st == St::Connect) return on_connected(c);
        if (ev & EPOLLOUT) flush_upstream(c);
        if ((ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) && c.us.valid()) {
            if (c.st == St::Exchange) read_upstream(c);
            else if (c.st == St::Tunnel) read_tunnel_upstream(c);
        }
    }

    // ------------------------------------------------------------------ socket I/O

    bool flush_client(Conn& c) {
        while (!c.cout.empty()) {
            const auto v = c.cout.view();
            const ssize_t n = ::send(c.cs.fd(), v.data(), v.size(), MSG_NOSIGNAL);
            if (n > 0) {
                c.cout.consume(static_cast<std::size_t>(n));
                sh_.metrics.bytes_out.fetch_add(static_cast<std::uint64_t>(n), std::memory_order_relaxed);
                if (c.st == St::Tunnel) set_deadline(c, Clock::now() + gw_->config().timeouts.tunnel_idle);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return true;
            } else {
                c.dead = true;
                return false;
            }
        }
        return true;
    }

    void flush_upstream(Conn& c) {
        while (c.us.valid() && !c.uout.empty()) {
            const auto v = c.uout.view();
            const ssize_t n = ::send(c.us.fd(), v.data(), v.size(), MSG_NOSIGNAL);
            if (n > 0) {
                c.uout.consume(static_cast<std::size_t>(n));
                c.up_sent_any = true;
                if (c.st == St::Tunnel) set_deadline(c, Clock::now() + gw_->config().timeouts.tunnel_idle);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            } else {
                // The origin may have answered early and closed. Keep reading: the read path
                // reports EOF or the response, whichever it turns out to be.
                c.uout.clear();
                if (c.st == St::Tunnel) c.dead = true;
                return;
            }
        }
    }

    void read_client(Conn& c) {
        char buf[16 * 1024];
        const ssize_t n = ::recv(c.cs.fd(), buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) c.dead = true;
            return;
        }
        if (n == 0) {
            c.c_eof = true;
            if (c.st == St::ReadReq || c.st == St::Linger) c.dead = true;  // nothing useful left to say
            return;
        }
        const std::string_view data(buf, static_cast<std::size_t>(n));
        sh_.metrics.bytes_in.fetch_add(data.size(), std::memory_order_relaxed);
        switch (c.st) {
            case St::Linger: break;  // swallow
            case St::Tunnel:
                c.uout.append(data);
                set_deadline(c, Clock::now() + gw_->config().timeouts.tunnel_idle);
                break;
            default:
                c.in.append(data);
        }
    }

    void read_tunnel_upstream(Conn& c) {
        char buf[16 * 1024];
        const ssize_t n = ::recv(c.us.fd(), buf, sizeof(buf), 0);
        if (n > 0) {
            c.cout.append({buf, static_cast<std::size_t>(n)});
            set_deadline(c, Clock::now() + gw_->config().timeouts.tunnel_idle);
        } else if (n == 0) {
            c.u_eof = true;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            c.dead = true;
        }
    }

    // ------------------------------------------------------------------ the request pipeline

    // Turns buffered client bytes into a request. Called from settle() while a connection is
    // waiting for one.
    void pump(Conn& c) {
        const auto& cfg = gw_->config();
        if (!c.parser) {
            ParserLimits limits{cfg.limits.max_header_bytes, cfg.limits.max_body_bytes,
                                cfg.server.mode == ProxyMode::Reverse};
            c.parser = std::make_unique<RequestParser>(limits);
            c.rctx = RequestCtx{};
            c.gw = gw_;
        }
        if (!c.req_started) {
            c.req_started = true;
            c.t_first_byte = Clock::now();
            c.total_deadline = c.t_first_byte + cfg.timeouts.total;
            set_deadline(c, c.t_first_byte + cfg.timeouts.header);  // absolute: trickling buys nothing
            c.logged = false;
            c.status = 0;
            c.bytes_out = 0;
            c.cache_state.clear();
            c.backend_name.clear();
        }
        const std::string data(c.in.view());
        c.in.clear();
        const auto status = c.parser->feed(data);
        if (status == RequestParser::Status::NeedMore) {
            if (c.parser->take_continue()) c.cout.append("HTTP/1.1 100 Continue\r\n\r\n");
            if (c.parser->head_done() && !c.body_timer) {
                c.body_timer = true;
                set_deadline(c, Clock::now() + cfg.timeouts.body);
            }
            return;
        }
        if (status == RequestParser::Status::Error) {
            c.rctx.request_id = util::random_hex(8);
            return reply_error(c, c.parser->error_status(), c.parser->error_reason());
        }
        c.in.append(c.parser->leftover());  // pipelined bytes wait for their turn
        start_request(c);
    }

    void start_request(Conn& c) {
        const auto& r = c.parser->request();
        ++c.seq;
        sh_.metrics.requests.fetch_add(1, std::memory_order_relaxed);
        c.rctx.client_ip = c.ip;
        const auto given = http::find(r.headers, "X-Request-ID");
        c.rctx.request_id = given && !given->empty() && given->size() <= 64 &&
                                    std::all_of(given->begin(), given->end(), [](unsigned char ch) {
                                        return std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.';
                                    })
                                ? *given
                                : util::random_hex(8);
        c.keep = r.keep_alive && !sh_.draining && c.served < 100000;
        c.tried.clear();
        c.attempt = 0;
        c.stale_retried = c.force_fresh = false;
        run_plan(c);
    }

    void run_plan(Conn& c) {
        const auto& r = c.parser->request();
        c.plan = make_plan(sh_, *c.gw, r, c.rctx);
        switch (c.plan.kind) {
            case Plan::Kind::Reply:
                c.cache_state = c.plan.cache_state;
                queue_reply(c, c.plan.reply, c.plan.status, c.plan.keep_alive);
                break;
            case Plan::Kind::NeedAuth:
                c.st = St::Auth;
                set_deadline(c, Clock::now() + c.gw->config().timeouts.dns);
                offload(c, St::Auth, [job = std::move(c.plan.auth_job)]() {
                    const auto result = job();
                    return [result](Impl& self, Conn& conn) {
                        conn.rctx.auth = result;
                        self.run_plan(conn);
                    };
                });
                break;
            case Plan::Kind::Coalesce: {
                c.st = St::Coalesce;
                set_deadline(c, Clock::now() + c.gw->config().timeouts.coalesce);
                const auto weak = std::weak_ptr<Inbox>(inbox_);
                const auto id = c.id;
                const auto seq = c.seq;
                const bool waiting = c.plan.wait_on->add_waiter([weak, id, seq] {
                    if (auto in = weak.lock())
                        in->post([id, seq](Impl& self) {
                            Conn* conn = self.find(id);
                            if (!conn || conn->seq != seq || conn->st != St::Coalesce) return;
                            conn->rctx.no_coalesce = true;  // take what the leader left in the cache, or fetch
                            self.run_plan(*conn);
                            self.settle(*conn);
                        });
                });
                if (!waiting) {  // the leader finished between planning and waiting
                    c.rctx.no_coalesce = true;
                    run_plan(c);
                }
                break;
            }
            case Plan::Kind::Tunnel:
            case Plan::Kind::Forward:
                begin_upstream(c);
                break;
        }
    }

    // Runs `job` on a worker. Its result is applied only if the same request is still waiting
    // in state `expected` when it comes back.
    void offload(Conn& c, St expected, std::function<std::function<void(Impl&, Conn&)>()> job) {
        const auto weak = std::weak_ptr<Inbox>(inbox_);
        const auto id = c.id;
        const auto seq = c.seq;
        const bool ok = workers_.submit([weak, id, seq, expected, job = std::move(job)] {
            auto continuation = job();
            if (auto in = weak.lock())
                in->post([id, seq, expected, continuation = std::move(continuation)](Impl& self) {
                    Conn* conn = self.find(id);
                    if (!conn || conn->seq != seq || conn->st != expected) return;
                    continuation(self, *conn);
                    self.settle(*conn);
                });
        });
        if (!ok) reply_error(c, 503, "Service Unavailable");
    }

    void begin_upstream(Conn& c) {
        const auto& t = c.plan.decision.target;
        c.st = St::Resolve;
        c.eps.clear();
        c.ep_next = 0;
        c.up_sent_any = c.got_bytes = false;
        if (c.plan.decision.lease) c.backend_name = c.plan.decision.lease.get()->name;
        if (auto cached = sh_.resolver.cached(t.host, t.port)) return resolved(c, *cached);
        set_deadline(c, Clock::now() + c.gw->config().timeouts.dns);
        offload(c, St::Resolve, [this_resolver = &sh_.resolver, host = t.host, port = t.port]() {
            auto raw = this_resolver->resolve(host, port);
            return [raw = std::move(raw)](Impl& self, Conn& conn) { self.resolved(conn, raw); };
        });
    }

    void resolved(Conn& c, const std::vector<net::Endpoint>& raw) {
        const auto& t = c.plan.decision.target;
        const auto res = net::filter(raw, t.trusted ? nullptr : &c.gw->address_policy());
        if (res.endpoints.empty()) {
            if (res.blocked) {
                sh_.metrics.acl_denied.fetch_add(1, std::memory_order_relaxed);
                log::audit("destination_blocked", {{"host", t.host}, {"request_id", c.rctx.request_id}});
                return reply_error(c, 403, "Destination Not Allowed");
            }
            return upstream_failed(c, 502, "Bad Gateway");
        }
        c.eps = res.endpoints;
        c.ep_next = 0;
        connect_next(c);
    }

    bool can_pool(const Conn& c) const {
        return c.plan.kind == Plan::Kind::Forward && !c.parser->request().websocket &&
               gw_->config().upstream.pool_idle_per_host > 0;
    }

    void connect_next(Conn& c) {
        close_upstream(c);
        if (can_pool(c) && !c.force_fresh && c.ep_next == 0 && !c.eps.empty()) {
            const auto key = c.eps.front().text();
            if (auto s = pool_acquire(key)) {
                c.us = std::move(*s);
                c.up_reused = true;
                c.up_key = key;
                sh_.metrics.pool_reuse.fetch_add(1, std::memory_order_relaxed);
                return upstream_ready(c);
            }
        }
        c.force_fresh = false;
        while (c.ep_next < c.eps.size()) {
            const auto& ep = c.eps[c.ep_next++];
            c.us = net::start_connect(ep);
            if (c.us.valid()) {
                c.up_key = ep.text();
                c.up_reused = false;
                c.st = St::Connect;
                c.t_connect = Clock::now();
                set_deadline(c, c.t_connect + c.gw->config().timeouts.connect);
                return;
            }
            sh_.metrics.upstream_connect_failures.fetch_add(1, std::memory_order_relaxed);
        }
        upstream_failed(c, 502, "Bad Gateway");
    }

    void on_connected(Conn& c) {
        if (!net::connect_succeeded(c.us.fd())) {
            sh_.metrics.upstream_connect_failures.fetch_add(1, std::memory_order_relaxed);
            return connect_next(c);
        }
        sh_.metrics.upstream_connects.fetch_add(1, std::memory_order_relaxed);
        sh_.metrics.connect_seconds.observe(std::chrono::duration<double>(Clock::now() - c.t_connect).count());
        upstream_ready(c);
    }

    void upstream_ready(Conn& c) {
        const auto& cfg = c.gw->config();
        const auto& r = c.parser->request();
        if (c.plan.kind == Plan::Kind::Tunnel) {
            c.st = St::Tunnel;
            c.status = 200;
            sh_.metrics.count_status(200);
            sh_.metrics.tunnels.fetch_add(1, std::memory_order_relaxed);
            sh_.metrics.active_tunnels.fetch_add(1);
            c.tunnel_counted = true;
            c.keep = false;
            c.cout.append("HTTP/1.1 200 Connection Established\r\n\r\n");
            c.uout.append(c.in.view());  // the start of the TLS handshake may already be here
            c.in.clear();
            set_deadline(c, Clock::now() + cfg.timeouts.tunnel_idle);
            return;
        }
        auto& d = c.plan.decision;
        UpstreamRequestInfo info;
        info.reverse = d.route != nullptr;
        if (d.route && d.route->host_header == "backend" && d.lease) info.host_header = d.lease.get()->name;
        info.client_ip = c.ip;
        info.via = sh_.via_token;
        info.request_id = c.rctx.request_id;
        info.keep_alive = can_pool(c);
        info.revalidate = c.plan.stale;
        c.up_keepalive = info.keep_alive;
        c.uout.append(build_upstream_request(r, info));

        RelayInit init;
        init.shared = &sh_;
        init.head_request = r.method == "HEAD";
        init.upgrade_request = r.websocket;
        init.client_http10 = r.http10();
        init.client_keep_alive = c.keep;
        init.allow_keep_alive = true;
        init.cache_enabled = cfg.cache.enabled;
        init.via = sh_.via_token;
        init.request_id = c.rctx.request_id;
        init.x_cache = c.plan.cache_state;
        init.cache_key = c.plan.cache_key;
        init.invalidate_key = c.plan.invalidate_key;
        init.cache_ns = d.cache_namespace;
        init.host = r.host;
        init.port = r.port;
        init.request_headers = &r.headers;
        init.stale = c.plan.stale;
        c.relay = std::make_unique<ResponseRelay>(std::move(init));
        c.st = St::Exchange;
        set_deadline(c, Clock::now() + cfg.timeouts.upstream_header);
        flush_upstream(c);
    }

    void read_upstream(Conn& c) {
        char buf[16 * 1024];
        const ssize_t n = ::recv(c.us.fd(), buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            return upstream_failed(c, 502, "Bad Gateway");
        }
        if (n == 0) {
            c.u_eof = true;
            c.relay->finish();
            if (c.relay->complete()) return finish_exchange(c);
            if (c.relay->head_sent()) {
                sh_.metrics.truncated_responses.fetch_add(1, std::memory_order_relaxed);
                if (c.plan.decision.lease) c.plan.decision.lease.failure();
                c.dead = true;  // headers are out; the only honest signal left is closing
                return;
            }
            return upstream_failed(c, 502, "Bad Gateway");
        }
        c.got_bytes = true;
        std::string out;
        if (!c.relay->feed({buf, static_cast<std::size_t>(n)}, out)) {
            if (c.relay->head_sent()) {
                sh_.metrics.truncated_responses.fetch_add(1, std::memory_order_relaxed);
                if (c.plan.decision.lease) c.plan.decision.lease.failure();
                c.dead = true;
                return;
            }
            return upstream_failed(c, 502, "Bad Gateway", true);
        }
        if (!out.empty()) {
            c.bytes_out += out.size();
            c.cout.append(out);
        }
        if (c.relay->head_sent() && c.status == 0) {
            c.status = c.relay->status();
            sh_.metrics.count_status(c.status);
            c.cache_state = std::string(c.relay->cache_state());
        }
        // A leader whose response turned out not to be cacheable releases its waiters now.
        if (c.plan.flight && c.relay->head_sent() && !c.relay->cache_candidate()) c.plan.flight->finish(true);
        if (c.relay->upgraded()) return switch_to_tunnel(c);
        if (c.relay->complete()) return finish_exchange(c);
        set_deadline(c, Clock::now() + c.gw->config().timeouts.idle);
    }

    void switch_to_tunnel(Conn& c) {
        c.st = St::Tunnel;
        c.keep = false;
        if (c.plan.decision.lease) c.plan.decision.lease.success();
        c.plan.flight.reset();
        sh_.metrics.websocket_upgrades.fetch_add(1, std::memory_order_relaxed);
        sh_.metrics.active_tunnels.fetch_add(1);
        c.tunnel_counted = true;
        c.uout.append(c.in.view());
        c.in.clear();
        end_request(c);
        set_deadline(c, Clock::now() + c.gw->config().timeouts.tunnel_idle);
    }

    void finish_exchange(Conn& c) {
        if (c.plan.decision.lease) c.plan.decision.lease.success();
        const bool reusable = c.relay->origin_reusable() && c.up_keepalive && c.uout.empty() &&
                              !c.u_eof && can_pool(c);
        c.plan.flight.reset();  // the cache holds the result by now: wake the waiters
        if (reusable) pool_release(c);
        else close_upstream(c);
        c.keep = c.keep && c.relay->client_keep_alive();
        c.st = St::Respond;
        end_request(c);
        set_deadline(c, Clock::now() + c.gw->config().timeouts.idle);
    }

    // ------------------------------------------------------------------ failures and retries

    void upstream_failed(Conn& c, int status, std::string_view reason, bool malformed = false) {
        auto& d = c.plan.decision;
        if (d.lease) d.lease.failure();
        if (c.relay && c.relay->head_sent()) {
            sh_.metrics.truncated_responses.fetch_add(1, std::memory_order_relaxed);
            c.dead = true;
            return;
        }
        const auto& method = c.parser->request().method;
        const bool safe = !malformed && (!c.up_sent_any || idempotent(method));

        // A pooled connection the origin had already closed is not the origin's fault.
        if (c.up_reused && !c.stale_retried && safe && !c.got_bytes) {
            c.stale_retried = c.force_fresh = true;
            sh_.metrics.upstream_retries.fetch_add(1, std::memory_order_relaxed);
            c.relay.reset();
            c.up_sent_any = false;
            c.up_reused = false;
            c.ep_next = 0;
            if (c.eps.empty()) return begin_upstream(c);
            return connect_next(c);
        }
        if (auto* route = d.route.get();
            route && safe && c.attempt < route->retries && route->budget.try_retry()) {
            c.tried.push_back(d.lease.get());
            d.lease = {};
            ++c.attempt;
            sh_.metrics.upstream_retries.fetch_add(1, std::memory_order_relaxed);
            close_upstream(c);
            c.relay.reset();
            const auto& u = c.gw->config().upstream;
            const auto cap = std::min<long long>(u.backoff_max_ms, static_cast<long long>(u.backoff_base_ms) << std::min(c.attempt, 16));
            c.st = St::Backoff;  // exponential backoff with full jitter
            set_deadline(c, Clock::now() + std::chrono::milliseconds(util::random_u64() % static_cast<std::uint64_t>(cap + 1)));
            return;
        }
        reply_error(c, status, reason);
    }

    void retry_after_backoff(Conn& c) {
        auto& d = c.plan.decision;
        d.lease = c.gw->repick(*d.route, d.hash_input, c.tried);
        if (!d.lease) return reply_error(c, 503, "No Healthy Backend");
        d.target = {d.lease.get()->host, d.lease.get()->port, true};
        begin_upstream(c);
    }

    // ------------------------------------------------------------------ responding

    void reply_error(Conn& c, int status, std::string_view reason, const std::string& extra = {}) {
        if (c.plan.decision.lease) c.plan.decision.lease.failure();
        c.relay.reset();
        close_upstream(c);
        if (c.rctx.request_id.empty()) c.rctx.request_id = util::random_hex(8);
        const auto body = http::error_response(status, reason, extra + "X-Request-ID: " + c.rctx.request_id + "\r\n");
        queue_reply(c, body, status, false);
    }

    void queue_reply(Conn& c, const std::string& bytes, int status, bool keep) {
        c.plan.flight.reset();
        c.cout.append(bytes);
        c.bytes_out += bytes.size();
        c.status = status;
        sh_.metrics.count_status(status);
        c.keep = keep && c.keep;
        c.st = St::Respond;
        end_request(c);
        set_deadline(c, Clock::now() + gw_->config().timeouts.idle);
    }

    // Exactly once per request: latency histogram and access log. Also gives back the
    // backend claim and any coalescing claim so they do not outlive the response.
    void end_request(Conn& c) {
        if (c.logged) return;
        c.logged = true;
        c.plan.decision.lease = {};
        c.plan.flight.reset();
        const auto now = Clock::now();
        sh_.metrics.request_seconds.observe(std::chrono::duration<double>(now - c.t_first_byte).count());
        if (log::access_enabled() && c.parser) {
            const auto& r = c.parser->request();
            log::access({{"request_id", c.rctx.request_id}, {"client", c.ip}, {"method", r.method},
                         {"host", r.host}, {"path", r.is_connect() ? "" : r.path.substr(0, r.path.find('?'))},
                         {"status", std::to_string(c.status)}, {"bytes", std::to_string(c.bytes_out)},
                         {"ms", std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - c.t_first_byte).count())},
                         {"cache", c.cache_state}, {"backend", c.backend_name}, {"user", ""}});
        }
    }

    // After a response has been completely handed to the kernel.
    void finish_cycle(Conn& c) {
        c.relay.reset();
        c.plan = Plan{};
        c.parser.reset();
        ++c.served;
        if (!c.keep || c.c_eof || sh_.draining) {
            ::shutdown(c.cs.fd(), SHUT_WR);  // then swallow what the client still sends, so no RST eats our reply
            c.c_shut = true;
            c.st = St::Linger;
            set_deadline(c, Clock::now() + std::chrono::seconds(1));
            return;
        }
        enter_read(c, true);
    }

    // ------------------------------------------------------------------ the settle loop

    void tunnel_progress(Conn& c) {
        if (c.c_eof && c.uout.empty() && !c.u_shut && c.us.valid()) {
            ::shutdown(c.us.fd(), SHUT_WR);
            c.u_shut = true;
        }
        if (c.u_eof && c.cout.empty() && !c.c_shut) {
            ::shutdown(c.cs.fd(), SHUT_WR);
            c.c_shut = true;
        }
        if (c.u_shut && c.c_shut) c.dead = true;
    }

    // Brings a connection to rest after any event: writes what can be written, advances state
    // machines that were waiting on a flush or on buffered input, re-arms epoll, and destroys
    // the connection if it is finished.
    void settle(Conn& c) {
        bool progress = true;
        while (progress && !c.dead) {
            progress = false;
            if (!c.cout.empty() && !flush_client(c)) break;
            if (c.us.valid() && c.st != St::Connect && !c.uout.empty()) flush_upstream(c);
            if (c.dead) break;
            if (c.st == St::Respond && c.cout.empty()) {
                finish_cycle(c);
                progress = true;
            } else if (c.st == St::Tunnel) {
                tunnel_progress(c);
            } else if (c.st == St::ReadReq && !c.in.empty() && !draining_idle_close(c)) {
                pump(c);
                progress = true;
            } else if (c.st == St::Linger && c.c_eof) {
                c.dead = true;
            }
        }
        if (!c.dead) update(c);
        if (c.dead) destroy(c);
    }

    bool draining_idle_close(Conn&) { return false; }

    void destroy(Conn& c) {
        sh_.metrics.active_connections.fetch_sub(1);
        if (c.tunnel_counted) sh_.metrics.active_tunnels.fetch_sub(1);
        conns_.erase(c.id);  // `c` is invalid from here
    }

    // ------------------------------------------------------------------ upstream connection pool

    std::optional<net::Socket> pool_acquire(const std::string& key) {
        const auto it = idle_by_key_.find(key);
        if (it == idle_by_key_.end()) return std::nullopt;
        auto& q = it->second;
        while (!q.empty()) {
            const auto id = q.back();
            q.pop_back();
            const auto e = idle_.find(id);
            if (e == idle_.end()) continue;
            net::Socket s = std::move(e->second.socket);
            ::epoll_ctl(epoll_.fd(), EPOLL_CTL_DEL, s.fd(), nullptr);  // the connection will register it again
            idle_.erase(e);
            sh_.metrics.pool_idle.fetch_sub(1);
            char probe;  // an idle connection must be quiet: EOF or stray data means do not reuse it
            if (::recv(s.fd(), &probe, 1, MSG_PEEK | MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (q.empty()) idle_by_key_.erase(it);
                return s;
            }
        }
        idle_by_key_.erase(it);
        return std::nullopt;
    }

    void pool_release(Conn& c) {
        auto& q = idle_by_key_[c.up_key];
        if (q.size() >= gw_->config().upstream.pool_idle_per_host) return close_upstream(c);
        const auto id = next_id_++;
        epoll_event e{};
        e.events = EPOLLIN;  // readable or hung up means the origin closed it
        e.data.u64 = (id << 2) | 2;
        if (c.u_reg != 0) ::epoll_ctl(epoll_.fd(), EPOLL_CTL_DEL, c.us.fd(), nullptr);  // drop the connection's tag
        Idle idle{std::move(c.us), c.up_key, Clock::now()};
        c.u_reg = 0;
        c.u_eof = c.u_shut = false;
        if (::epoll_ctl(epoll_.fd(), EPOLL_CTL_ADD, idle.socket.fd(), &e) != 0) return;
        q.push_back(id);
        idle_.emplace(id, std::move(idle));
        sh_.metrics.pool_idle.fetch_add(1);
    }

    void idle_event(std::uint64_t id) {
        const auto it = idle_.find(id);
        if (it == idle_.end()) return;
        auto& q = idle_by_key_[it->second.key];
        q.erase(std::remove(q.begin(), q.end(), id), q.end());
        idle_.erase(it);
        sh_.metrics.pool_idle.fetch_sub(1);
    }

    void sweep_pool(Clock::time_point now) {
        const auto limit = gw_->config().timeouts.upstream_idle;
        for (auto it = idle_.begin(); it != idle_.end();) {
            if (now - it->second.since > limit) {
                auto& q = idle_by_key_[it->second.key];
                q.erase(std::remove(q.begin(), q.end(), it->first), q.end());
                it = idle_.erase(it);
                sh_.metrics.pool_idle.fetch_sub(1);
            } else {
                ++it;
            }
        }
    }

    // ------------------------------------------------------------------ drain and main loop

    void start_drain() {
        if (draining_) return;
        draining_ = true;
        drain_deadline_ = Clock::now() + gw_->config().timeouts.drain;
        if (listener_.valid()) listener_.reset();  // stop accepting; the kernel drops queued handshakes
        std::vector<std::uint64_t> idle_ids;
        for (auto& [id, c] : conns_)
            if (c->st == St::ReadReq && !c->req_started && c->in.empty()) idle_ids.push_back(id);
        for (auto id : idle_ids)
            if (Conn* c = find(id)) destroy(*c);
    }

    void refresh_gateway() {
        if (gen_ == sh_.generation.load() && gw_) return;
        gen_ = sh_.generation.load();
        gw_ = sh_.gateway();
    }

    void run() {
        if (pin_) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(index_ % std::max(1u, std::thread::hardware_concurrency()), &set);
            pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        }
        epoll_event events[256];
        auto next_sweep = Clock::now();
        for (;;) {
            refresh_gateway();
            auto timeout_ms = 100;
            if (!timers_.empty()) {
                const auto left = std::chrono::ceil<std::chrono::milliseconds>(timers_.top().when - Clock::now());
                timeout_ms = static_cast<int>(std::clamp<long long>(left.count(), 0, 100));
            }
            const int n = ::epoll_wait(epoll_.fd(), events, 256, timeout_ms);
            const auto t0 = Clock::now();
            if (n < 0 && errno != EINTR) break;
            for (int i = 0; i < n; ++i) dispatch(events[i]);
            run_timers(Clock::now());
            if (t0 >= next_sweep) {
                sweep_pool(t0);
                next_sweep = t0 + std::chrono::seconds(1);
            }
            sh_.metrics.note_loop_time(index_, static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()));
            conn_count_.store(conns_.size(), std::memory_order_relaxed);
            if (sh_.stop) break;
            if (draining_ && (conns_.empty() || Clock::now() >= drain_deadline_)) break;
        }
        // Remaining connections are closed by their destructors.
        for (auto it = conns_.begin(); it != conns_.end();) {
            sh_.metrics.active_connections.fetch_sub(1);
            if (it->second->tunnel_counted) sh_.metrics.active_tunnels.fetch_sub(1);
            it = conns_.erase(it);
        }
        sh_.metrics.pool_idle.fetch_sub(static_cast<std::int64_t>(idle_.size()));
        idle_.clear();
    }

    std::size_t index_;
    Shared& sh_;
    net::Socket listener_;
    Workers& workers_;
    std::shared_ptr<Inbox> inbox_;
    net::Socket epoll_, spare_;
    bool pin_;
    std::shared_ptr<Gateway> gw_;
    std::uint64_t gen_ = 0;
    std::unordered_map<std::uint64_t, std::unique_ptr<Conn>> conns_;
    std::uint64_t next_id_ = kFirstId;
    std::priority_queue<Timer, std::vector<Timer>, std::greater<>> timers_;
    std::unordered_map<std::uint64_t, Idle> idle_;
    std::unordered_map<std::string, std::deque<std::uint64_t>> idle_by_key_;
    bool draining_ = false;
    Clock::time_point drain_deadline_;
    std::atomic<std::size_t> conn_count_{0};
};

Reactor::Reactor(std::size_t index, Shared& shared, net::Socket listener, Workers& workers, bool pin)
    : impl_(std::make_unique<Impl>(index, shared, std::move(listener), workers, pin)) {}
Reactor::~Reactor() = default;
void Reactor::run() { impl_->run(); }
void Reactor::post(std::function<void()> task) {
    impl_->inbox_->post([t = std::move(task)](Impl&) { t(); });
}
void Reactor::begin_drain() {
    impl_->inbox_->post([](Impl& self) { self.start_drain(); });
}
std::size_t Reactor::connections() const { return impl_->conn_count_.load(std::memory_order_relaxed); }

}  // namespace proxy
