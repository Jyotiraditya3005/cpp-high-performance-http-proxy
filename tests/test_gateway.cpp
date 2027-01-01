#include <gtest/gtest.h>

#include <deque>
#include <map>
#include <set>

#include "gateway.hpp"
#include "util.hpp"

using namespace proxy;
using namespace std::chrono_literals;

namespace {

struct Rig {
    Limiters limiters;
    Metrics metrics;
    std::shared_ptr<Gateway> gw;
    explicit Rig(const std::string& toml, const Gateway* prev = nullptr)
        : gw(std::make_shared<Gateway>(std::make_shared<const Config>(parse_config(toml)), limiters, metrics, "cpp-proxy-test", prev)) {}

    Decision decide(const std::string& raw, const std::string& ip = "198.51.100.7", RequestCtx* ctx_out = nullptr) {
        RequestParser p(ParserLimits{8192, 4096, gw->config().server.mode == ProxyMode::Reverse});
        EXPECT_EQ(p.feed(raw), RequestParser::Status::Complete) << raw;
        held.push_back(p.request());
        RequestCtx ctx;
        ctx.client_ip = ip;
        ctx.request_id = "rid";
        auto d = gw->decide(held.back(), ctx);
        if (ctx_out) *ctx_out = ctx;
        return d;
    }
    std::deque<HttpRequest> held;
};

std::string fwd(const std::string& host, int port = 80, const std::string& extra = "") {
    return "GET http://" + host + ":" + std::to_string(port) + "/ HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) + "\r\n" + extra + "\r\n";
}
std::string rev(const std::string& host, const std::string& path = "/", const std::string& extra = "") {
    return "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" + extra + "\r\n";
}

std::string reverse_config(const std::string& balance, const std::string& backends, const std::string& extra = "") {
    return "[server]\nmode = \"reverse\"\n[[route]]\nname = \"r\"\nbalance = \"" + balance + "\"\nbackends = " + backends + "\n" + extra;
}

std::map<std::string, int> distribution(Rig& rig, int n, const std::string& path = "/", const std::string& ip = "198.51.100.7") {
    std::map<std::string, int> counts;
    for (int i = 0; i < n; ++i) {
        auto d = rig.decide(rev("a.test", path), ip);
        EXPECT_EQ(d.kind, Decision::Kind::Allow);
        if (d.lease) ++counts[d.lease.get()->name];
    }
    return counts;
}

}  // namespace

// ---------------------------------------------------------------- forward-proxy policy

TEST(Gateway, AllowsOnlyConfiguredPorts) {
    Rig rig("");
    EXPECT_EQ(rig.decide(fwd("example.com", 80)).kind, Decision::Kind::Allow);
    const auto d = rig.decide(fwd("example.com", 8080));
    EXPECT_EQ(d.kind, Decision::Kind::Deny);
    EXPECT_EQ(d.status, 403);
    const auto c = rig.decide("CONNECT example.com:22 HTTP/1.1\r\nHost: example.com:22\r\n\r\n");
    EXPECT_EQ(c.status, 403);
    EXPECT_EQ(rig.decide("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n").kind, Decision::Kind::Allow);
}

TEST(Gateway, DomainAllowAndDenyLists) {
    Rig rig("[security]\nallow_domains = [\"*.example.com\", \"example.com\"]\ndeny_domains = [\"bad.example.com\"]\n");
    EXPECT_EQ(rig.decide(fwd("example.com")).kind, Decision::Kind::Allow);
    EXPECT_EQ(rig.decide(fwd("www.example.com")).kind, Decision::Kind::Allow);
    EXPECT_EQ(rig.decide(fwd("bad.example.com")).status, 403);
    EXPECT_EQ(rig.decide(fwd("evil.com")).status, 403);
    EXPECT_EQ(rig.decide(fwd("notexample.com")).status, 403);  // suffix match must respect the label boundary
}

TEST(Gateway, HostMatching) {
    EXPECT_TRUE(host_matches("example.com", "example.com"));
    EXPECT_TRUE(host_matches("*.example.com", "a.b.example.com"));
    EXPECT_FALSE(host_matches("*.example.com", "example.com"));
    EXPECT_FALSE(host_matches("*.example.com", "badexample.com"));
    EXPECT_TRUE(host_matches("*", "anything"));
    EXPECT_TRUE(host_matches("EXAMPLE.com", "example.COM"));
}

TEST(Gateway, DetectsForwardingLoopsByViaToken) {
    Rig rig("");
    const auto d = rig.decide(fwd("example.com", 80, "Via: 1.1 cpp-proxy-test\r\n"));
    EXPECT_EQ(d.kind, Decision::Kind::Deny);
    EXPECT_EQ(d.status, 508);
    EXPECT_EQ(rig.decide(fwd("example.com", 80, "Via: 1.1 some-other-proxy\r\n")).kind, Decision::Kind::Allow);
}

TEST(Gateway, PerClientRateLimit) {
    Rig rig("[limits]\nrate_rps_per_ip = 1\nrate_burst_per_ip = 3\n");
    int ok = 0, limited = 0;
    for (int i = 0; i < 10; ++i) {
        const auto d = rig.decide(fwd("example.com"), "203.0.113.9");
        (d.kind == Decision::Kind::Allow ? ok : limited)++;
        if (d.kind == Decision::Kind::Deny) EXPECT_EQ(d.status, 429);
    }
    EXPECT_EQ(ok, 3);
    EXPECT_EQ(limited, 7);
    EXPECT_EQ(rig.decide(fwd("example.com"), "203.0.113.10").kind, Decision::Kind::Allow);  // other clients unaffected
}

// ---------------------------------------------------------------- authentication and roles

namespace {
const std::string kAuthConfig = [] {
    return "[security]\nrequire_auth = true\n[[role]]\nname = \"dev\"\nallow_hosts = [\"*.example.com\"]\nallow_methods = [\"GET\"]\n"
           "[[role]]\nname = \"admin\"\n[[user]]\nname = \"alice\"\nrole = \"dev\"\npassword_hash = \"" +
           Authenticator::hash_password("pw", 1000) + "\"\n[[user]]\nname = \"root\"\nrole = \"admin\"\npassword_hash = \"" +
           Authenticator::hash_password("rootpw", 1000) + "\"\n";
}();
std::string cred(const std::string& u, const std::string& p) { return "Proxy-Authorization: Basic " + util::base64_encode(u + ":" + p) + "\r\n"; }
}  // namespace

TEST(GatewayAuth, ChallengesThenVerifiesOffTheEventLoop) {
    Rig rig(kAuthConfig);
    auto d = rig.decide(fwd("a.example.com"));
    EXPECT_EQ(d.kind, Decision::Kind::Deny);
    EXPECT_EQ(d.status, 407);
    EXPECT_NE(d.extra_headers.find("Proxy-Authenticate: Basic realm="), std::string::npos);

    d = rig.decide(fwd("a.example.com", 80, cred("alice", "pw")));
    ASSERT_EQ(d.kind, Decision::Kind::NeedAuth);  // the hash is slow: the caller runs the job on a worker
    const auto result = d.auth_job();
    EXPECT_TRUE(result.ok);

    RequestParser p(ParserLimits{});
    p.feed(fwd("a.example.com", 80, cred("alice", "pw")));
    RequestCtx ctx{"198.51.100.7", "rid", result, false};
    EXPECT_EQ(rig.gw->decide(p.request(), ctx).kind, Decision::Kind::Allow);
}

TEST(GatewayAuth, SuccessfulCredentialsAreServedFromTheCache) {
    Rig rig(kAuthConfig);
    auto d = rig.decide(fwd("a.example.com", 80, cred("alice", "pw")));
    ASSERT_EQ(d.kind, Decision::Kind::NeedAuth);
    const auto result = d.auth_job();
    RequestParser p(ParserLimits{});
    p.feed(fwd("a.example.com", 80, cred("alice", "pw")));
    RequestCtx ctx{"198.51.100.7", "rid", result, false};
    rig.gw->decide(p.request(), ctx);
    EXPECT_EQ(rig.decide(fwd("a.example.com", 80, cred("alice", "pw"))).kind, Decision::Kind::Allow);  // no job this time
}

TEST(GatewayAuth, WrongPasswordGets407AndRepeatedFailuresGet429) {
    Rig strict("[security]\nrequire_auth = true\nauth_failures_per_min = 3\n[[role]]\nname=\"r\"\n[[user]]\nname=\"u\"\nrole=\"r\"\npassword_hash=\"" +
               Authenticator::hash_password("pw", 1000) + "\"\n");
    int s407 = 0, s429 = 0;
    for (int i = 0; i < 8; ++i) {
        auto d = strict.decide(fwd("a.test", 80, cred("u", "nope" + std::to_string(i))), "203.0.113.5");
        if (d.kind == Decision::Kind::NeedAuth) {
            RequestCtx ctx{"203.0.113.5", "rid", d.auth_job(), false};
            RequestParser p(ParserLimits{});
            p.feed(fwd("a.test", 80, cred("u", "nope" + std::to_string(i))));
            d = strict.gw->decide(p.request(), ctx);
        }
        ASSERT_EQ(d.kind, Decision::Kind::Deny);
        (d.status == 407 ? s407 : s429)++;
    }
    EXPECT_GE(s407, 3);
    EXPECT_GE(s429, 1);
    EXPECT_GE(strict.metrics.auth_failures.load(), static_cast<std::uint64_t>(s407));  // locked-out clients are refused before hashing
}

TEST(GatewayAuth, RoleBasedAccessControl) {
    Rig rig(kAuthConfig);
    const auto decide_as = [&](const std::string& user, const std::string& pw, const std::string& host, const std::string& method = "GET") {
        const std::string raw = method + " http://" + host + ":80/ HTTP/1.1\r\nHost: " + host + ":80\r\n" + cred(user, pw) + "\r\n";
        RequestParser p(ParserLimits{});
        EXPECT_EQ(p.feed(raw), RequestParser::Status::Complete);
        RequestCtx ctx{"198.51.100.7", "rid", std::nullopt, false};
        auto d = rig.gw->decide(p.request(), ctx);
        if (d.kind == Decision::Kind::NeedAuth) {
            ctx.auth = d.auth_job();
            d = rig.gw->decide(p.request(), ctx);
        }
        return d;
    };
    EXPECT_EQ(decide_as("alice", "pw", "a.example.com").kind, Decision::Kind::Allow);
    EXPECT_EQ(decide_as("alice", "pw", "other.org").status, 403);                    // host outside the role
    EXPECT_EQ(decide_as("alice", "pw", "a.example.com", "POST").status, 403);        // method outside the role
    EXPECT_EQ(decide_as("root", "rootpw", "other.org").kind, Decision::Kind::Allow);  // admin: unrestricted
}

// ---------------------------------------------------------------- reverse proxy routing

TEST(Routing, HostAndLongestPrefixMatch) {
    Rig rig(R"(
        [server]
        mode = "reverse"
        [[route]]
        name = "root"
        path_prefix = "/"
        backends = ["10.0.0.1:80"]
        [[route]]
        name = "api"
        path_prefix = "/api"
        backends = ["10.0.0.2:80"]
        [[route]]
        name = "admin"
        host = "admin.test"
        path_prefix = "/"
        backends = ["10.0.0.3:80"]
    )");
    EXPECT_EQ(rig.decide(rev("a.test", "/x")).lease.get()->name, "10.0.0.1:80");
    EXPECT_EQ(rig.decide(rev("a.test", "/api/v1")).lease.get()->name, "10.0.0.2:80");
    EXPECT_EQ(rig.decide(rev("admin.test", "/api")).lease.get()->name, "10.0.0.2:80");  // longer prefix wins
    EXPECT_EQ(rig.decide(rev("admin.test", "/")).lease.get()->name, "10.0.0.3:80");     // host route beats wildcard route
    EXPECT_EQ(rig.decide(rev("a.test", "/apix")).lease.get()->name, "10.0.0.2:80") ;   // documents prefix (not segment) semantics
}

TEST(Routing, NoRouteIs404AndNoBackendIs503) {
    Rig rig(R"(
        [server]
        mode = "reverse"
        [[route]]
        name = "only"
        host = "only.test"
        backends = ["10.0.0.1:80"]
    )");
    EXPECT_EQ(rig.decide(rev("other.test")).status, 404);
    for (auto& b : rig.gw->backends()) for (int i = 0; i < 5; ++i) b->note_probe(false, 1, 1);
    EXPECT_EQ(rig.decide(rev("only.test")).status, 503);
    EXPECT_FALSE(rig.gw->ready());
}

TEST(Routing, ReverseModeRefusesConnect) {
    Rig rig(reverse_config("round_robin", "[\"10.0.0.1:80\"]"));
    RequestParser p(ParserLimits{8192, 4096, true});
    EXPECT_EQ(p.feed("CONNECT a:443 HTTP/1.1\r\nHost: a:443\r\n\r\n"), RequestParser::Status::Error);
}

// ---------------------------------------------------------------- balancing algorithms

TEST(Balancing, RoundRobinIsEven) {
    Rig rig(reverse_config("round_robin", "[\"10.0.0.1:80\", \"10.0.0.2:80\", \"10.0.0.3:80\"]"));
    for (const auto& [name, n] : distribution(rig, 300)) EXPECT_EQ(n, 100) << name;
}

TEST(Balancing, WeightedRoundRobinFollowsWeightsAndInterleaves) {
    Rig rig(reverse_config("weighted_round_robin", "[\"10.0.0.1:80@5\", \"10.0.0.2:80@1\"]"));
    const auto c = distribution(rig, 600);
    EXPECT_EQ(c.at("10.0.0.1:80"), 500);
    EXPECT_EQ(c.at("10.0.0.2:80"), 100);
    // Smooth WRR never sends a long run to the heavy backend.
    int run = 0, longest = 0;
    for (int i = 0; i < 60; ++i) {
        auto d = rig.decide(rev("a.test"));
        run = d.lease.get()->name == "10.0.0.1:80" ? run + 1 : 0;
        longest = std::max(longest, run);
    }
    EXPECT_LE(longest, 5);
}

TEST(Balancing, LeastConnectionsPrefersTheIdleBackend) {
    Rig rig(reverse_config("least_connections", "[\"10.0.0.1:80\", \"10.0.0.2:80\"]"));
    std::vector<Decision> held;  // leases stay open: these requests are "in flight"
    for (int i = 0; i < 4; ++i) held.push_back(rig.decide(rev("a.test")));
    std::map<std::string, int> open;
    for (auto& d : held) ++open[d.lease.get()->name];
    EXPECT_EQ(open["10.0.0.1:80"], 2);
    EXPECT_EQ(open["10.0.0.2:80"], 2);
    held.erase(held.begin());  // release one on whichever backend it was
    const auto freed = open.begin()->first;
    (void)freed;
    auto next = rig.decide(rev("a.test"));
    EXPECT_EQ(next.lease.get()->active(), 2);  // went to the backend that now has one fewer
}

TEST(Balancing, LeastResponseTimePrefersTheFasterBackend) {
    Rig rig(reverse_config("least_response_time", "[\"10.0.0.1:80\", \"10.0.0.2:80\"]"));
    auto backends = rig.gw->backends();
    for (int i = 0; i < 20; ++i) {
        for (auto& b : backends) {
            ASSERT_TRUE(b->try_begin());
            b->add_active(1);
            b->end(true, b->name == "10.0.0.1:80" ? 0.200 : 0.010);
            b->add_active(-1);
        }
    }
    const auto c = distribution(rig, 100);
    EXPECT_GT(c.at("10.0.0.2:80"), 80);
}

TEST(Balancing, ConsistentHashIsStickyAndMinimallyDisruptive) {
    Rig rig(reverse_config("consistent_hash", "[\"10.0.0.1:80\", \"10.0.0.2:80\", \"10.0.0.3:80\", \"10.0.0.4:80\"]", "hash_key = \"uri\"\n"));
    std::map<std::string, std::string> before;
    for (int i = 0; i < 400; ++i) {
        const auto path = "/item/" + std::to_string(i);
        auto d = rig.decide(rev("a.test", path));
        before[path] = d.lease.get()->name;
        EXPECT_EQ(rig.decide(rev("a.test", path)).lease.get()->name, before[path]);  // sticky
    }
    std::set<std::string> used;
    for (auto& [_, b] : before) used.insert(b);
    EXPECT_EQ(used.size(), 4u);  // all backends receive keys

    for (auto& b : rig.gw->backends()) if (b->name == "10.0.0.4:80") for (int i = 0; i < 5; ++i) b->note_probe(false, 1, 1);
    int moved = 0;
    for (auto& [path, owner] : before) {
        const auto now = rig.decide(rev("a.test", path)).lease.get()->name;
        EXPECT_NE(now, "10.0.0.4:80");
        if (owner != "10.0.0.4:80" && now != owner) ++moved;
    }
    EXPECT_EQ(moved, 0);  // keys owned by surviving backends do not move
}

TEST(Balancing, ConsistentHashByClientIp) {
    Rig rig(reverse_config("consistent_hash", "[\"10.0.0.1:80\", \"10.0.0.2:80\", \"10.0.0.3:80\"]"));
    for (int i = 0; i < 20; ++i) {
        const auto ip = "198.51.100." + std::to_string(i);
        const auto first = rig.decide(rev("a.test"), ip).lease.get()->name;
        for (int j = 0; j < 5; ++j) EXPECT_EQ(rig.decide(rev("a.test"), ip).lease.get()->name, first);
    }
}

// ---------------------------------------------------------------- health, breaker, retry budget

TEST(Health, UnhealthyBackendsAreSkippedAndRecover) {
    Rig rig(reverse_config("round_robin", "[\"10.0.0.1:80\", \"10.0.0.2:80\"]"));
    auto backends = rig.gw->backends();
    backends[0]->note_probe(false, 2, 2);
    EXPECT_TRUE(backends[0]->healthy());  // one failure is below the threshold
    backends[0]->note_probe(false, 2, 2);
    EXPECT_FALSE(backends[0]->healthy());
    const auto c = distribution(rig, 20);
    EXPECT_EQ(c.size(), 1u);
    backends[0]->note_probe(true, 2, 2);
    EXPECT_FALSE(backends[0]->healthy());  // needs two passes
    backends[0]->note_probe(true, 2, 2);
    EXPECT_TRUE(backends[0]->healthy());
    EXPECT_EQ(distribution(rig, 20).size(), 2u);
}

TEST(CircuitBreaker, OpensAfterConsecutiveFailuresThenProbesOnce) {
    UpstreamConfig cfg;
    cfg.cb_failures = 3;
    cfg.cb_cooldown_ms = 1000;
    Backend b("h", 1, 1, cfg);
    const auto t0 = Backend::Clock::now();
    EXPECT_EQ(b.breaker(), Backend::BreakerState::Closed);
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(b.try_begin(t0));
        b.end(false, 0.01, t0);
    }
    EXPECT_EQ(b.breaker(), Backend::BreakerState::Open);
    EXPECT_FALSE(b.usable(t0 + 500ms));
    EXPECT_FALSE(b.try_begin(t0 + 500ms));

    EXPECT_TRUE(b.usable(t0 + 1100ms));
    ASSERT_TRUE(b.try_begin(t0 + 1100ms));           // the single trial request
    EXPECT_EQ(b.breaker(), Backend::BreakerState::HalfOpen);
    EXPECT_FALSE(b.try_begin(t0 + 1100ms));          // no second request while the trial is out
    b.end(false, 0.01, t0 + 1200ms);                  // trial failed: open again
    EXPECT_EQ(b.breaker(), Backend::BreakerState::Open);

    ASSERT_TRUE(b.try_begin(t0 + 2300ms));
    b.end(true, 0.01, t0 + 2400ms);
    EXPECT_EQ(b.breaker(), Backend::BreakerState::Closed);
    EXPECT_TRUE(b.try_begin(t0 + 2500ms));
}

TEST(CircuitBreaker, SuccessResetsTheFailureStreak) {
    UpstreamConfig cfg;
    cfg.cb_failures = 3;
    Backend b("h", 1, 1, cfg);
    for (int round = 0; round < 5; ++round) {
        for (int i = 0; i < 2; ++i) { ASSERT_TRUE(b.try_begin()); b.end(false, 0.01); }
        ASSERT_TRUE(b.try_begin());
        b.end(true, 0.01);
    }
    EXPECT_EQ(b.breaker(), Backend::BreakerState::Closed);
}

TEST(RetryBudget, AllowsAMinimumThenTracksRequestRate) {
    RetryBudget rb;
    rb.configure(0.2, 3);
    int granted = 0;
    for (int i = 0; i < 10; ++i) granted += rb.try_retry();
    EXPECT_EQ(granted, 3);  // the floor, then nothing
    for (int i = 0; i < 50; ++i) rb.on_request();  // 50 requests earn 10 retries at 20%
    granted = 0;
    for (int i = 0; i < 20; ++i) granted += rb.try_retry();
    EXPECT_EQ(granted, 10);
}

TEST(Lease, ReleasesActiveCountAndReportsOutcome) {
    UpstreamConfig cfg;
    cfg.cb_failures = 2;
    auto b = std::make_shared<Backend>("h", 1, 1, cfg);
    ASSERT_TRUE(b->try_begin());
    {
        BackendLease lease(b);
        EXPECT_EQ(b->active(), 1);
        lease.failure();
    }
    EXPECT_EQ(b->active(), 0);
    EXPECT_EQ(b->failures(), 1u);
    ASSERT_TRUE(b->try_begin());
    { BackendLease lease(b); }  // dropped without a verdict (client vanished): not a failure
    EXPECT_EQ(b->failures(), 1u);
    EXPECT_EQ(b->breaker(), Backend::BreakerState::Closed);
}

TEST(Reload, UnchangedBackendsKeepTheirState) {
    Rig a(reverse_config("round_robin", "[\"10.0.0.1:80\", \"10.0.0.2:80\"]"));
    a.gw->backends()[0]->note_probe(false, 1, 1);
    auto cfg = std::make_shared<const Config>(parse_config(reverse_config("round_robin", "[\"10.0.0.1:80\", \"10.0.0.3:80\"]")));
    Gateway next(cfg, a.limiters, a.metrics, "cpp-proxy-test", a.gw.get());
    const auto nb = next.backends();
    ASSERT_EQ(nb.size(), 2u);
    EXPECT_EQ(nb[0]->name, "10.0.0.1:80");
    EXPECT_FALSE(nb[0]->healthy());  // carried over
    EXPECT_TRUE(nb[1]->healthy());   // new backend starts healthy
}
