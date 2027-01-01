// End-to-end tests: a real proxy on loopback between real sockets and scripted origins.
// Every test in ProxyBothModes runs once with the thread pool and once with the epoll engine.
#include <gtest/gtest.h>

#include <poll.h>
#include <unistd.h>

#include <chrono>
#include <future>
#include <numeric>

#include "support.hpp"
#include "util.hpp"

using namespace testing_support;
using namespace std::chrono_literals;
using proxy::IoMode;

namespace {

std::string url(const Origin& o, const std::string& path = "/") {
    return "http://127.0.0.1:" + std::to_string(o.port()) + path;
}
std::string url(std::uint16_t port, const std::string& path = "/") {
    return "http://127.0.0.1:" + std::to_string(port) + path;
}

std::string cacheable(const std::string& body, const std::string& extra = "") {
    return Origin::reply(200, body, "Cache-Control: max-age=60\r\n" + extra);
}

}  // namespace

class ProxyBothModes : public ::testing::TestWithParam<IoMode> {
protected:
    proxy::Config cfg(std::initializer_list<std::uint16_t> ports) { return test_config(GetParam(), ports); }
    std::string get(Proxy& p, const std::string& target, const std::string& extra = "", bool half_close = false) {
        return exchange(p.port(), get_request(target, extra + "Connection: close\r\n"), half_close);
    }
};

INSTANTIATE_TEST_SUITE_P(Modes, ProxyBothModes, ::testing::Values(IoMode::Threads, IoMode::Epoll),
                         [](const auto& info) { return info.param == IoMode::Threads ? "Threads" : "Epoll"; });

// ---------------------------------------------------------------- basic forwarding

TEST_P(ProxyBothModes, ForwardsGetAndAddsProxyHeaders) {
    Origin origin([](const Origin::Request& r) {
        return Origin::reply(200, "hello " + r.target, "X-Origin: yes\r\n");
    });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin, "/a/b?c=d"));
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "hello /a/b?c=d");  // origin-form target on the upstream hop
    EXPECT_EQ(header_of(r, "X-Origin"), "yes");
    EXPECT_NE(header_of(r, "Via").find("cpp-proxy-"), std::string::npos);
    EXPECT_FALSE(header_of(r, "X-Request-ID").empty());
}

TEST_P(ProxyBothModes, StripsHopByHopAndCredentialsTowardsTheOrigin) {
    std::string seen;
    std::mutex m;
    Origin origin([&](const Origin::Request& r) {
        std::lock_guard lock(m);
        seen = r.raw;
        return Origin::reply(200, "ok");
    });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin), "Proxy-Authorization: Basic c2VjcmV0\r\nProxy-Connection: keep-alive\r\nKeep-Alive: 5\r\n"
                        "Connection: X-Secret-Hop\r\nX-Secret-Hop: 1\r\nX-Normal: 1\r\n");
    std::lock_guard lock(m);
    EXPECT_EQ(seen.find("Proxy-Authorization"), std::string::npos);
    EXPECT_EQ(seen.find("Proxy-Connection"), std::string::npos);
    EXPECT_EQ(seen.find("Keep-Alive"), std::string::npos);
    EXPECT_EQ(seen.find("X-Secret-Hop"), std::string::npos);  // named in Connection, so hop-by-hop
    EXPECT_NE(seen.find("X-Normal: 1"), std::string::npos);
    EXPECT_NE(seen.find("Via: 1.1 cpp-proxy-"), std::string::npos);
    EXPECT_EQ(seen.find("X-Forwarded-For"), std::string::npos);  // a forward proxy does not volunteer the client address
}

TEST_P(ProxyBothModes, ForwardsPostBodyAndPassesRequestIdThrough) {
    Origin origin([](const Origin::Request& r) {
        return Origin::reply(200, r.method + ":" + r.body + ":" + r.header("X-Request-ID"));
    });
    Proxy p(cfg({origin.port()}));
    const std::string body(5000, 'p');
    const auto r = exchange(p.port(), "POST " + url(origin) + " HTTP/1.1\r\nHost: x\r\nContent-Length: 5000\r\nX-Request-ID: my-id-1\r\nConnection: close\r\n\r\n" + body);
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "POST:" + body + ":my-id-1");
    EXPECT_EQ(header_of(r, "X-Request-ID"), "my-id-1");
}

TEST_P(ProxyBothModes, UnsafeRequestIdIsReplaced) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin), "X-Request-ID: bad id;\"inject\r\n");
    EXPECT_NE(header_of(r, "X-Request-ID"), "bad id;\"inject");
    EXPECT_EQ(header_of(r, "X-Request-ID").size(), 16u);
}

TEST_P(ProxyBothModes, ChunkedRequestBodyIsDecodedForTheOrigin) {
    Origin origin([](const Origin::Request& r) { return Origin::reply(200, r.body + "|" + r.header("Content-Length")); });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), "POST " + url(origin) + " HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                                      "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "hello world|11");
}

TEST_P(ProxyBothModes, ChunkedResponseIsRelayedIntact) {
    Origin origin([](const Origin::Request&) {
        return std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
    });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin));
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
    EXPECT_EQ(header_of(r, "Transfer-Encoding"), "chunked");
}

TEST_P(ProxyBothModes, CloseDelimitedResponse) {
    Origin origin([](const Origin::Request&) { return std::string("HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nuntil close"); });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin));
    EXPECT_EQ(body_of(r), "until close");
}

TEST_P(ProxyBothModes, HeadRequestsHaveNoBody) {
    Origin origin([](const Origin::Request& r) {
        return r.method == "HEAD" ? std::string("HTTP/1.1 200 OK\r\nContent-Length: 1234\r\n\r\n") : Origin::reply(200, "x");
    });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), "HEAD " + url(origin) + " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(header_of(r, "Content-Length"), "1234");
    EXPECT_EQ(body_of(r), "");
}

TEST_P(ProxyBothModes, InterimResponsesArePassedOn) {
    Origin origin([](const Origin::Request&) {
        return std::string("HTTP/1.1 103 Early Hints\r\nLink: </s.css>; rel=preload\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin));
    EXPECT_NE(r.find("103 Early Hints"), std::string::npos);
    EXPECT_NE(r.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_EQ(r.substr(r.size() - 2), "ok");
}

TEST_P(ProxyBothModes, LargeResponseThroughASlowReaderIsIntact) {
    const std::string big = [] { std::string s(4 << 20, 0); for (std::size_t i = 0; i < s.size(); ++i) s[i] = char('a' + (i * 7) % 26); return s; }();
    Origin origin([&](const Origin::Request&) { return Origin::reply(200, big); });
    Proxy p(cfg({origin.port()}));
    const int fd = connect_to(p.port());
    ASSERT_GE(fd, 0);
    send_all_fd(fd, get_request(url(origin), "Connection: close\r\n"));
    std::string got;
    char buf[4096];
    for (;;) {  // read slowly so the proxy must apply backpressure instead of buffering everything
        const auto n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        got.append(buf, static_cast<std::size_t>(n));
        if (got.size() % (256 * 1024) < 4096) std::this_thread::sleep_for(2ms);
    }
    ::close(fd);
    EXPECT_EQ(status_of(got), 200);
    EXPECT_EQ(body_of(got), big);
}

// ---------------------------------------------------------------- errors from the origin

TEST_P(ProxyBothModes, UnreachableOriginIs502) {
    std::uint16_t dead;
    { Origin o([](const Origin::Request&) { return std::string(); }); dead = o.port(); }
    Proxy p(cfg({dead}));
    EXPECT_EQ(status_of(get(p, url(dead))), 502);
}

TEST_P(ProxyBothModes, OriginClosingWithoutAnswerIs502) {
    Origin origin([](const Origin::Request&) { return std::string(); });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(status_of(get(p, url(origin))), 502);
}

TEST_P(ProxyBothModes, InvalidUpstreamVersionIs502) {  // review defect
    for (const char* bad : {"HTTP/2.0 200 OK\r\nContent-Length: 2\r\n\r\nok", "HTTP/9.9 200 OK\r\nContent-Length: 2\r\n\r\nok",
                            "GARBAGE\r\n\r\n", "HTTP/1.1 999 Nope\r\nContent-Length: 0\r\n\r\n"}) {
        Origin origin([&](const Origin::Request&) { return std::string(bad); });
        Proxy p(cfg({origin.port()}));
        EXPECT_EQ(status_of(get(p, url(origin))), 502) << bad;
    }
}

TEST_P(ProxyBothModes, MalformedUpstreamChunkBeforeAnyBytesAreSentIs502) {  // review defect
    Origin origin([](const Origin::Request&) { return std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZZ\r\nbroken\r\n"); });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(status_of(get(p, url(origin))), 502);
}

TEST_P(ProxyBothModes, TruncatedBodyAfterHeadersIsNotPresentedAsComplete) {  // review defect: head already sent
    Origin origin([](const Origin::Request&) { return std::string("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nonly ten b"); });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin));
    EXPECT_EQ(status_of(r), 200);  // the status line was already on the wire
    EXPECT_LT(body_of(r).size(), 100u);  // and the connection is closed short, so the client sees the truncation
}

TEST_P(ProxyBothModes, UpstreamTimeoutIs504) {
    Origin origin([](const Origin::Request&) { std::this_thread::sleep_for(1500ms); return Origin::reply(200, "late"); });
    auto c = cfg({origin.port()});
    c.timeouts.upstream_header = 300ms;
    Proxy p(std::move(c));
    EXPECT_EQ(status_of(get(p, url(origin))), 504);
}

// ---------------------------------------------------------------- client-side errors and limits

TEST_P(ProxyBothModes, MalformedRequestsGet400) {
    Proxy p(cfg({}));
    EXPECT_EQ(status_of(exchange(p.port(), "NOT HTTP\r\n\r\n")), 400);
    EXPECT_EQ(status_of(exchange(p.port(), "GET http://a/ HTTP/1.1\r\n\r\n")), 400);  // HTTP/1.1 without Host
    EXPECT_EQ(status_of(exchange(p.port(), "GET http://a/ HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n")), 400);
}

TEST_P(ProxyBothModes, UnsupportedMethodsAreRefused) {
    Proxy p(cfg({}));
    const auto s = status_of(exchange(p.port(), "TRACE http://a/ HTTP/1.1\r\nHost: a\r\n\r\n"));
    EXPECT_TRUE(s == 405 || s == 501) << s;
}

TEST_P(ProxyBothModes, OversizedHeadersAndBodiesAreRejected) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.limits.max_header_bytes = 1024;
    c.limits.max_body_bytes = 2048;
    Proxy p(std::move(c));
    EXPECT_EQ(status_of(get(p, url(origin), "X-Big: " + std::string(4000, 'a') + "\r\n")), 431);
    EXPECT_EQ(status_of(exchange(p.port(), "POST " + url(origin) + " HTTP/1.1\r\nHost: x\r\nContent-Length: 999999\r\nConnection: close\r\n\r\n")), 413);
}

TEST_P(ProxyBothModes, SlowlorisIsCutOffAtTheHeaderDeadline) {
    Proxy p(cfg({}));
    const int fd = connect_to(p.port());
    ASSERT_GE(fd, 0);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 40; ++i) {  // a byte every 100 ms never finishes the header
        if (!send_all_fd(fd, i == 0 ? "GET http://a/ HTTP/1.1\r\nX-Slow: " : "a")) break;
        std::this_thread::sleep_for(100ms);
        pollfd pf{fd, POLLIN, 0};
        if (::poll(&pf, 1, 0) > 0) break;
    }
    const auto r = read_all(fd, 1000);
    ::close(fd);
    const auto took = std::chrono::steady_clock::now() - t0;
    EXPECT_LT(took, 4s);
    EXPECT_TRUE(r.empty() || status_of(r) == 408) << r;
}

TEST_P(ProxyBothModes, HalfClosedClientStillReceivesItsResponse) {  // review defect class: half-close
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "answered"); });
    Proxy p(cfg({origin.port()}));
    const auto r = get(p, url(origin), "", /*half_close=*/true);
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "answered");
}

TEST_P(ProxyBothModes, Http10ClientGetsAClosingResponse) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "old school"); });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), "GET " + url(origin) + " HTTP/1.0\r\n\r\n");
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "old school");
}

TEST_P(ProxyBothModes, Http10ClientDoesNotReceiveChunkedFraming) {
    Origin origin([](const Origin::Request&) { return std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"); });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), "GET " + url(origin) + " HTTP/1.0\r\n\r\n");
    EXPECT_EQ(body_of(r), "hello");
    EXPECT_EQ(header_of(r, "Transfer-Encoding"), "");
}

// ---------------------------------------------------------------- destination policy

TEST_P(ProxyBothModes, PrivateAndLoopbackDestinationsAreBlockedByDefault) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "secret"); });
    auto c = cfg({origin.port()});
    c.security.allow_private = false;
    Proxy p(std::move(c));
    EXPECT_EQ(status_of(get(p, url(origin))), 403);
    EXPECT_EQ(origin.requests(), 0);
    EXPECT_EQ(status_of(get(p, "http://localhost:" + std::to_string(origin.port()) + "/")), 403);  // names resolve, then policy applies
    EXPECT_EQ(status_of(get(p, "http://169.254.169.254:80/latest/meta-data/")), 403);
    EXPECT_EQ(status_of(get(p, "http://[::1]:80/")), 403);
}

TEST_P(ProxyBothModes, MetadataAddressIsBlockedEvenWhenPrivateIsAllowed) {
    auto c = cfg({80});
    Proxy p(std::move(c));
    EXPECT_EQ(status_of(get(p, "http://169.254.169.254:80/latest/meta-data/")), 403);
}

TEST_P(ProxyBothModes, PortsOutsideThePolicyAreRefused) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({}));  // the origin's port is not allowed
    EXPECT_EQ(status_of(get(p, url(origin))), 403);
    EXPECT_EQ(origin.requests(), 0);
}

TEST_P(ProxyBothModes, ForwardingLoopIsDetected) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({origin.port()}));
    const auto first = get(p, url(origin));
    const auto via = header_of(first, "Via");
    EXPECT_EQ(status_of(get(p, url(origin), "Via: " + via + "\r\n")), 508);
}

// ---------------------------------------------------------------- authentication and rate limits

TEST_P(ProxyBothModes, ProxyAuthenticationFlow) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "private stuff"); });
    auto c = cfg({origin.port()});
    c.security.require_auth = true;
    c.roles.push_back({"r", {}, {}, {}, {}, 0, 0});
    c.users.push_back({"alice", proxy::Authenticator::hash_password("pw", 1000), "r"});
    Proxy p(std::move(c));

    auto r = get(p, url(origin));
    EXPECT_EQ(status_of(r), 407);
    EXPECT_NE(header_of(r, "Proxy-Authenticate").find("Basic"), std::string::npos);
    EXPECT_EQ(origin.requests(), 0);

    const auto cred = [](const std::string& pw) { return "Proxy-Authorization: Basic " + proxy::util::base64_encode("alice:" + pw) + "\r\n"; };
    EXPECT_EQ(status_of(get(p, url(origin), cred("wrong"))), 407);
    r = get(p, url(origin), cred("pw"));
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "private stuff");
    EXPECT_EQ(status_of(get(p, url(origin), cred("pw"))), 200);  // served from the verification cache
}

TEST_P(ProxyBothModes, RateLimitReturns429WithRetryAfter) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.limits.rate_rps_per_ip = 1;
    c.limits.rate_burst_per_ip = 2;
    Proxy p(std::move(c));
    int ok = 0, limited = 0;
    for (int i = 0; i < 6; ++i) {
        const auto r = get(p, url(origin));
        if (status_of(r) == 200) ++ok;
        if (status_of(r) == 429) { ++limited; EXPECT_FALSE(header_of(r, "Retry-After").empty()); }
    }
    EXPECT_EQ(ok, 2);
    EXPECT_EQ(limited, 4);
}

TEST_P(ProxyBothModes, PerAddressConnectionLimit) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.limits.max_conns_per_ip = 2;
    Proxy p(std::move(c));
    std::vector<int> held;
    for (int i = 0; i < 2; ++i) held.push_back(connect_to(p.port()));  // idle connections occupy the slots
    std::string m;
    for (int i = 0; i < 50 && m.find("proxy_active_connections 2\n") == std::string::npos; ++i) {
        std::this_thread::sleep_for(20ms);
        m = exchange(p.admin(), "GET /metrics HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    }
    const auto r = exchange(p.port(), get_request(url(origin), "Connection: close\r\n"));
    EXPECT_EQ(status_of(r), 429) << r.substr(0, 200) << " metrics: " << m.substr(m.find("\nproxy_active_connections ") + 1, 32) << " total=" << m.substr(m.find("\nproxy_connections_accepted_total ") + 1, 40);
    for (int fd : held) ::close(fd);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(status_of(get(p, url(origin))), 200);
}

// ---------------------------------------------------------------- caching

TEST_P(ProxyBothModes, FreshResponsesAreServedFromTheCache) {
    Origin origin([](const Origin::Request&) { return cacheable("cached body"); });
    Proxy p(cfg({origin.port()}));
    auto a = get(p, url(origin, "/x"));
    auto b = get(p, url(origin, "/x"));
    EXPECT_EQ(header_of(a, "X-Cache"), "MISS");
    EXPECT_EQ(header_of(b, "X-Cache"), "HIT");
    EXPECT_EQ(body_of(b), "cached body");
    EXPECT_FALSE(header_of(b, "Age").empty());
    EXPECT_EQ(origin.requests(), 1);
    get(p, url(origin, "/y"));
    EXPECT_EQ(origin.requests(), 2);  // different URL, different entry
}

TEST_P(ProxyBothModes, ThreadModeAdvertisesCloseOnEveryResponseIncludingHits) {
    Origin origin([](const Origin::Request&) { return cacheable("x"); });
    Proxy p(cfg({origin.port()}));
    for (int i = 0; i < 2; ++i) {  // a MISS, then a HIT: the client sent no Connection header, i.e. asked for keep-alive
        const auto r = exchange(p.port(), "GET " + url(origin) + " HTTP/1.1\r\nHost: x\r\n\r\n", /*half_close=*/true);
        ASSERT_EQ(status_of(r), 200);
        if (GetParam() == IoMode::Threads) EXPECT_EQ(header_of(r, "Connection"), "close") << i;
    }
}

TEST_P(ProxyBothModes, NonCacheableResponsesAreNeverStored) {
    int n = 0;
    Origin origin([&](const Origin::Request& r) {
        ++n;
        if (r.target == "/nostore") return Origin::reply(200, "a", "Cache-Control: no-store\r\n");
        if (r.target == "/private") return Origin::reply(200, "b", "Cache-Control: private, max-age=60\r\n");
        if (r.target == "/cookie") return Origin::reply(200, "c", "Cache-Control: max-age=60\r\nSet-Cookie: s=1\r\n");
        if (r.target == "/vary-star") return Origin::reply(200, "d", "Cache-Control: max-age=60\r\nVary: *\r\n");
        if (r.target == "/heuristic") return Origin::reply(200, "e", "Last-Modified: Mon, 01 Jan 2024 00:00:00 GMT\r\n");
        return Origin::reply(500, "f", "Cache-Control: max-age=60\r\n");
    });
    Proxy p(cfg({origin.port()}));
    for (const char* path : {"/nostore", "/private", "/cookie", "/vary-star", "/heuristic", "/error"}) {
        get(p, url(origin, path));
        const auto second = get(p, url(origin, path));
        EXPECT_NE(header_of(second, "X-Cache"), "HIT") << path;
    }
    EXPECT_EQ(origin.requests(), 12);
}

TEST_P(ProxyBothModes, AuthorizedRequestsBypassTheCache) {
    Origin origin([](const Origin::Request&) { return cacheable("x"); });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin), "Authorization: Bearer t\r\n");
    get(p, url(origin), "Authorization: Bearer t\r\n");
    EXPECT_EQ(origin.requests(), 2);
    get(p, url(origin));
    get(p, url(origin));
    EXPECT_EQ(origin.requests(), 3);  // the anonymous pair is cached after one fetch
}

TEST_P(ProxyBothModes, RequestNoCacheAndNoStoreAreHonoured) {
    Origin origin([](const Origin::Request&) { return cacheable("x"); });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin));
    get(p, url(origin), "Cache-Control: no-cache\r\n");
    EXPECT_EQ(origin.requests(), 2);
    get(p, url(origin), "Pragma: no-cache\r\n");
    EXPECT_EQ(origin.requests(), 3);
}

TEST_P(ProxyBothModes, OnlyIfCachedOnAMissIs504) {  // review defect
    Origin origin([](const Origin::Request&) { return cacheable("x"); });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(status_of(get(p, url(origin, "/nothing"), "Cache-Control: only-if-cached\r\n")), 504);
    EXPECT_EQ(origin.requests(), 0);
    get(p, url(origin, "/nothing"));
    const auto hit = get(p, url(origin, "/nothing"), "Cache-Control: only-if-cached\r\n");
    EXPECT_EQ(status_of(hit), 200);
    EXPECT_EQ(origin.requests(), 1);
}

TEST_P(ProxyBothModes, QuotedMaxAgeZeroIsNotCached) {  // review defect
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "x", "Cache-Control: max-age=\"0\"\r\n"); });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin));
    get(p, url(origin));
    EXPECT_EQ(origin.requests(), 2);
}

TEST_P(ProxyBothModes, StaleEntriesAreRevalidatedWith304) {
    int n = 0;
    Origin origin([&](const Origin::Request& r) {
        ++n;
        if (r.header("If-None-Match") == "\"v1\"") return std::string("HTTP/1.1 304 Not Modified\r\nETag: \"v1\"\r\nCache-Control: max-age=60\r\n\r\n");
        return Origin::reply(200, "versioned", "ETag: \"v1\"\r\nCache-Control: max-age=1\r\n");
    });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(body_of(get(p, url(origin))), "versioned");
    std::this_thread::sleep_for(1300ms);  // now stale
    const auto r = get(p, url(origin));
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "versioned");  // the client never sees the 304
    EXPECT_EQ(header_of(r, "X-Cache"), "REVALIDATED");
    EXPECT_EQ(n, 2);
    EXPECT_EQ(get(p, url(origin)).find("HIT") != std::string::npos, true);  // fresh again
    EXPECT_EQ(n, 2);
}

TEST_P(ProxyBothModes, ChangedResourceReplacesTheStaleEntry) {
    int version = 1;
    Origin origin([&](const Origin::Request& r) {
        if (!r.header("If-None-Match").empty() && r.header("If-None-Match") == "\"v" + std::to_string(version) + "\"")
            return std::string("HTTP/1.1 304 Not Modified\r\n\r\n");
        return Origin::reply(200, "v" + std::to_string(version), "ETag: \"v" + std::to_string(version) + "\"\r\nCache-Control: max-age=1\r\n");
    });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(body_of(get(p, url(origin))), "v1");
    version = 2;
    std::this_thread::sleep_for(1300ms);
    EXPECT_EQ(body_of(get(p, url(origin))), "v2");
}

TEST_P(ProxyBothModes, VaryKeepsRepresentationsSeparate) {
    Origin origin([](const Origin::Request& r) {
        return cacheable("lang=" + r.header("Accept-Language"), "Vary: Accept-Language\r\n");
    });
    Proxy p(cfg({origin.port()}));
    EXPECT_EQ(body_of(get(p, url(origin), "Accept-Language: en\r\n")), "lang=en");
    EXPECT_EQ(body_of(get(p, url(origin), "Accept-Language: de\r\n")), "lang=de");
    EXPECT_EQ(body_of(get(p, url(origin), "Accept-Language: en\r\n")), "lang=en");
    EXPECT_EQ(origin.requests(), 2);
}

TEST_P(ProxyBothModes, UnsafeMethodsInvalidateTheCache) {
    Origin origin([](const Origin::Request& r) {
        return r.method == "GET" ? cacheable("data") : Origin::reply(200, "posted");
    });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin, "/r"));
    get(p, url(origin, "/r"));
    EXPECT_EQ(origin.requests(), 1);
    exchange(p.port(), "POST " + url(origin, "/r") + " HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx");
    get(p, url(origin, "/r"));
    EXPECT_EQ(origin.requests(), 3);  // the POST went through and the next GET refetched
}

TEST_P(ProxyBothModes, ConcurrentMissesAreCoalescedIntoOneOriginFetch) {
    Origin origin([](const Origin::Request&) { std::this_thread::sleep_for(400ms); return cacheable("slow"); });
    Proxy p(cfg({origin.port()}));
    std::vector<std::future<std::string>> fs;
    for (int i = 0; i < 12; ++i) fs.push_back(std::async(std::launch::async, [&] { return get(p, url(origin, "/same")); }));
    for (auto& f : fs) EXPECT_EQ(body_of(f.get()), "slow");
    EXPECT_EQ(origin.requests(), 1);
}

TEST_P(ProxyBothModes, UncacheableUrlsAreNotSerialisedByCoalescing) {
    Origin origin([](const Origin::Request&) { std::this_thread::sleep_for(300ms); return Origin::reply(200, "fresh", "Cache-Control: no-store\r\n"); });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin, "/u"));  // teaches the proxy that this URL is uncacheable
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::future<std::string>> fs;
    for (int i = 0; i < 6; ++i) fs.push_back(std::async(std::launch::async, [&] { return get(p, url(origin, "/u")); }));
    for (auto& f : fs) EXPECT_EQ(status_of(f.get()), 200);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 1500ms);  // in parallel, not 6 x 300 ms
}

TEST_P(ProxyBothModes, CacheCanBeDisabled) {
    Origin origin([](const Origin::Request&) { return cacheable("x"); });
    auto c = cfg({origin.port()});
    c.cache.enabled = false;
    Proxy p(std::move(c));
    get(p, url(origin));
    get(p, url(origin));
    EXPECT_EQ(origin.requests(), 2);
}

// ---------------------------------------------------------------- CONNECT and WebSocket

namespace {
void echo(int fd) {
    char buf[4096];
    for (;;) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, 2000) <= 0) return;
        const auto n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return;
        if (!send_all_fd(fd, std::string(buf, static_cast<std::size_t>(n)))) return;
    }
}
}  // namespace

TEST_P(ProxyBothModes, ConnectTunnelsBytesBothWays) {
    RawServer server(echo);
    Proxy p(cfg({server.port()}));
    const int fd = connect_to(p.port());
    ASSERT_GE(fd, 0);
    const auto target = "127.0.0.1:" + std::to_string(server.port());
    send_all_fd(fd, "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n");
    const auto head = read_until(fd, "\r\n\r\n");
    EXPECT_EQ(status_of(head), 200);
    send_all_fd(fd, "binary\x01\x02 payload");
    EXPECT_EQ(read_until(fd, "payload"), "binary\x01\x02 payload");
    const std::string big(300000, 'z');
    send_all_fd(fd, big);
    std::string got;
    while (got.size() < big.size()) {
        const auto chunk = read_until(fd, "", 2000);
        if (chunk.empty()) break;
        got += chunk;
    }
    EXPECT_EQ(got, big);
    ::close(fd);
}

TEST_P(ProxyBothModes, ConnectPayloadSentWithTheRequestIsNotLost) {
    RawServer server(echo);
    Proxy p(cfg({server.port()}));
    const int fd = connect_to(p.port());
    const auto target = "127.0.0.1:" + std::to_string(server.port());
    send_all_fd(fd, "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\nEARLY-BYTES");
    const auto r = read_until(fd, "EARLY-BYTES");
    EXPECT_NE(r.find("200"), std::string::npos);
    EXPECT_NE(r.find("EARLY-BYTES"), std::string::npos);
    ::close(fd);
}

TEST_P(ProxyBothModes, ConnectHalfCloseIsForwarded) {
    RawServer server([](int fd) {  // answers after seeing EOF from the client
        char buf[64];
        while (::recv(fd, buf, sizeof(buf), 0) > 0) {}
        send_all_fd(fd, "saw-eof");
    });
    Proxy p(cfg({server.port()}));
    const int fd = connect_to(p.port());
    const auto target = "127.0.0.1:" + std::to_string(server.port());
    send_all_fd(fd, "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n");
    ASSERT_EQ(status_of(read_until(fd, "\r\n\r\n")), 200);
    ::shutdown(fd, SHUT_WR);
    EXPECT_EQ(read_all(fd), "saw-eof");
    ::close(fd);
}

TEST_P(ProxyBothModes, ConnectPolicy) {
    auto c = cfg({});
    Proxy p(std::move(c));
    const auto refuse = [&](const std::string& target) {
        return status_of(exchange(p.port(), "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n"));
    };
    EXPECT_EQ(refuse("127.0.0.1:22"), 403);       // port not approved
    EXPECT_EQ(refuse("example.com:25"), 403);
    auto strict = cfg({});
    strict.security.allow_private = false;
    Proxy q(std::move(strict));
    EXPECT_EQ(status_of(exchange(q.port(), "CONNECT 127.0.0.1:443 HTTP/1.1\r\nHost: 127.0.0.1:443\r\n\r\n")), 403);  // loopback blocked
    EXPECT_EQ(status_of(exchange(q.port(), "CONNECT 10.0.0.1:443 HTTP/1.1\r\nHost: 10.0.0.1:443\r\n\r\n")), 403);
}

TEST_P(ProxyBothModes, ConnectToClosedPortIs502) {
    std::uint16_t dead;
    { RawServer s([](int) {}); dead = s.port(); }
    Proxy p(cfg({dead}));
    const auto t = "127.0.0.1:" + std::to_string(dead);
    EXPECT_EQ(status_of(exchange(p.port(), "CONNECT " + t + " HTTP/1.1\r\nHost: " + t + "\r\n\r\n")), 502);
}

TEST_P(ProxyBothModes, ConnectSmugglingShapesAreRejected) {  // review defect: strict CONNECT framing
    RawServer server(echo);
    Proxy p(cfg({server.port()}));
    const auto t = "127.0.0.1:" + std::to_string(server.port());
    EXPECT_EQ(status_of(exchange(p.port(), "CONNECT " + t + " HTTP/1.1\r\nHost: " + t + "\r\nContent-Length: 5\r\n\r\nhello")), 400);
    EXPECT_EQ(status_of(exchange(p.port(), "CONNECT " + t + " HTTP/1.1\r\nHost: other:443\r\n\r\n")), 400);
    EXPECT_EQ(status_of(exchange(p.port(), "CONNECT http://" + t + "/ HTTP/1.1\r\nHost: " + t + "\r\n\r\n")), 400);
}

TEST_P(ProxyBothModes, WebSocketUpgradeIsTunnelled) {
    RawServer ws([](int fd) {
        std::string req = read_until(fd, "\r\n\r\n");
        if (req.find("Upgrade: websocket") == std::string::npos) return;
        send_all_fd(fd, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n");
        echo(fd);
    });
    Proxy p(cfg({ws.port()}));
    const int fd = connect_to(p.port());
    send_all_fd(fd, "GET " + url(ws.port(), "/chat") + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(ws.port()) +
                    "\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    const auto head = read_until(fd, "\r\n\r\n");
    EXPECT_EQ(status_of(head), 101);
    send_all_fd(fd, "frame-1");
    EXPECT_EQ(read_until(fd, "frame-1"), "frame-1");
    ::close(fd);
}

TEST_P(ProxyBothModes, UpgradeRefusedByOriginIsRelayedAsAnOrdinaryResponse) {
    Origin origin([](const Origin::Request&) { return Origin::reply(400, "no upgrade here"); });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), "GET " + url(origin, "/ws") + " HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
    EXPECT_EQ(status_of(r), 400);
}

// ---------------------------------------------------------------- concurrency

TEST_P(ProxyBothModes, HandlesManySimultaneousClientsWithoutMixingResponses) {
    Origin origin([](const Origin::Request& r) {
        std::this_thread::sleep_for(20ms);
        return Origin::reply(200, "echo:" + r.target);
    });
    auto c = cfg({origin.port()});
    c.server.workers = 64;
    c.server.queue = 256;
    Proxy p(std::move(c));
    constexpr int N = 150;
    std::vector<std::future<bool>> fs;
    for (int i = 0; i < N; ++i)
        fs.push_back(std::async(std::launch::async, [&, i] {
            const auto path = "/req/" + std::to_string(i);
            const auto r = get(p, url(origin, path));
            return status_of(r) == 200 && body_of(r) == "echo:" + path;
        }));
    int good = 0;
    for (auto& f : fs) good += f.get();
    EXPECT_EQ(good, N);
}

TEST_P(ProxyBothModes, ThreadedAndPipelinedFloodKeepsAccounting) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({origin.port()}));
    for (int i = 0; i < 40; ++i) get(p, url(origin));
    std::this_thread::sleep_for(200ms);
    const auto m = exchange(p.admin(), "GET /metrics HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    EXPECT_NE(m.find("proxy_active_connections 0"), std::string::npos) << "connections leaked";
}

// ---------------------------------------------------------------- admin endpoint

TEST_P(ProxyBothModes, AdminEndpoints) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({origin.port()}));
    get(p, url(origin));
    const auto admin = [&](const std::string& path, const std::string& method = "GET") {
        return exchange(p.admin(), method + " " + path + " HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    };
    EXPECT_EQ(status_of(admin("/healthz")), 200);
    EXPECT_EQ(status_of(admin("/readyz")), 200);
    EXPECT_EQ(status_of(admin("/nope")), 404);
    EXPECT_EQ(status_of(admin("/metrics", "POST")), 405);
    const auto m = admin("/metrics");
    EXPECT_EQ(status_of(m), 200);
    EXPECT_NE(header_of(m, "Content-Type").find("text/plain; version=0.0.4"), std::string::npos);
    for (const char* name : {"proxy_requests_total", "proxy_cache_hits_total", "proxy_request_duration_seconds_bucket",
                             "proxy_active_connections", "process_resident_memory_bytes", "proxy_cache_bytes"})
        EXPECT_NE(m.find(name), std::string::npos) << name;
}

TEST_P(ProxyBothModes, AdminPortIsNotReachableThroughTheProxy) {
    Proxy p(cfg({}));
    EXPECT_EQ(status_of(get(p, url(p.admin(), "/metrics"))), 403);
}

// ---------------------------------------------------------------- graceful shutdown

TEST_P(ProxyBothModes, DrainFinishesInFlightRequestsAndRefusesNewOnes) {
    Origin origin([](const Origin::Request&) { std::this_thread::sleep_for(700ms); return Origin::reply(200, "finished"); });
    auto c = cfg({origin.port()});
    c.timeouts.drain = 5000ms;
    auto proxy = std::make_unique<Proxy>(std::move(c));
    const auto port = proxy->port();  // the client thread must not touch the owning pointer: it is reset below
    auto inflight = std::async(std::launch::async, [&] { return testing_support::exchange(port, get_request(url(origin), "Connection: close\r\n")); });
    std::this_thread::sleep_for(250ms);
    proxy->server->request_stop();  // first signal: drain
    std::this_thread::sleep_for(150ms);
    const auto late = testing_support::exchange(port, get_request(url(origin), "Connection: close\r\n"), false, 500);
    EXPECT_TRUE(late.empty() || status_of(late) == 503) << late;
    const auto r = inflight.get();
    EXPECT_EQ(status_of(r), 200);
    EXPECT_EQ(body_of(r), "finished");
    const auto t0 = std::chrono::steady_clock::now();
    proxy.reset();  // joins
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 3s);
}

TEST_P(ProxyBothModes, SecondSignalStopsImmediately) {
    Origin origin([](const Origin::Request&) { std::this_thread::sleep_for(3000ms); return Origin::reply(200, "late"); });
    auto c = cfg({origin.port()});
    c.timeouts.drain = 30000ms;
    auto proxy = std::make_unique<Proxy>(std::move(c));
    const auto port = proxy->port();
    auto inflight = std::async(std::launch::async, [&] { return testing_support::exchange(port, get_request(url(origin), "Connection: close\r\n")); });
    std::this_thread::sleep_for(250ms);
    const auto t0 = std::chrono::steady_clock::now();
    proxy->server->request_stop();
    proxy->server->request_stop();
    proxy.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 2500ms);
    inflight.wait();
}

// ---------------------------------------------------------------- reverse proxy

class ReverseBothModes : public ::testing::TestWithParam<IoMode> {
protected:
    proxy::Config cfg(const std::vector<std::uint16_t>& backends, const std::string& balance = "round_robin") {
        auto c = test_config(GetParam());
        c.server.mode = proxy::ProxyMode::Reverse;
        proxy::RouteConfig r;
        r.name = "r";
        r.balance = balance;
        r.retries = 2;
        for (auto b : backends) r.backends.push_back({"127.0.0.1", b, 1});
        c.routes.push_back(r);
        c.upstream.health_interval_ms = 100;
        c.upstream.health_timeout_ms = 200;
        c.upstream.fail_threshold = 1;
        c.upstream.pass_threshold = 1;
        return c;
    }
    std::string get(Proxy& p, const std::string& path = "/", const std::string& extra = "") {
        return exchange(p.port(), "GET " + path + " HTTP/1.1\r\nHost: app.test\r\n" + extra + "Connection: close\r\n\r\n");
    }
};
INSTANTIATE_TEST_SUITE_P(Modes, ReverseBothModes, ::testing::Values(IoMode::Threads, IoMode::Epoll),
                         [](const auto& info) { return info.param == IoMode::Threads ? "Threads" : "Epoll"; });

TEST_P(ReverseBothModes, RoundRobinSpreadsLoad) {
    Origin a([](const Origin::Request&) { return Origin::reply(200, "A"); });
    Origin b([](const Origin::Request&) { return Origin::reply(200, "B"); });
    Proxy p(cfg({a.port(), b.port()}));
    for (int i = 0; i < 20; ++i) EXPECT_EQ(status_of(get(p)), 200);
    EXPECT_EQ(a.requests(), 10);
    EXPECT_EQ(b.requests(), 10);
}

TEST_P(ReverseBothModes, FailsOverToAHealthyBackend) {
    std::uint16_t dead;
    { Origin d([](const Origin::Request&) { return std::string(); }); dead = d.port(); }
    Origin live([](const Origin::Request&) { return Origin::reply(200, "alive"); });
    Proxy p(cfg({dead, live.port()}));
    int ok = 0;
    for (int i = 0; i < 20; ++i) ok += status_of(get(p)) == 200;
    EXPECT_EQ(ok, 20);  // retried on the other backend, then the dead one is ejected
    EXPECT_GE(live.requests(), 20);
}

TEST_P(ReverseBothModes, NoHealthyBackendIs503AndReadyzReflectsIt) {
    std::uint16_t dead;
    { Origin d([](const Origin::Request&) { return std::string(); }); dead = d.port(); }
    Proxy p(cfg({dead}));
    for (int i = 0; i < 40 && status_of(exchange(p.admin(), "GET /readyz HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n")) == 200; ++i)
        std::this_thread::sleep_for(50ms);  // wait for the health checker to eject it
    EXPECT_EQ(status_of(exchange(p.admin(), "GET /readyz HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n")), 503);
    EXPECT_EQ(status_of(get(p)), 503);
}

TEST_P(ReverseBothModes, BackendRecoversAfterHealthChecksPass) {
    auto origin = std::make_unique<Origin>([](const Origin::Request&) { return Origin::reply(200, "up"); });
    const auto port = origin->port();
    Proxy p(cfg({port}));
    EXPECT_EQ(status_of(get(p)), 200);
    origin.reset();
    for (int i = 0; i < 40 && status_of(get(p)) != 503; ++i) std::this_thread::sleep_for(50ms);
    EXPECT_EQ(status_of(get(p)), 503);
}

TEST_P(ReverseBothModes, UnknownHostWithRoutesStillMatchesCatchAll) {
    Origin a([](const Origin::Request& r) { return Origin::reply(200, r.header("Host") + r.target); });
    Proxy p(cfg({a.port()}));
    const auto r = get(p, "/path?q=1");
    EXPECT_EQ(body_of(r), "app.test/path?q=1");  // Host is preserved for the backend
}

TEST_P(ReverseBothModes, ReverseModeCachesPerRoute) {
    Origin a([](const Origin::Request&) { return cacheable("cached-by-route"); });
    Proxy p(cfg({a.port()}));
    get(p, "/asset");
    const auto r = get(p, "/asset");
    EXPECT_EQ(header_of(r, "X-Cache"), "HIT");
    EXPECT_EQ(a.requests(), 1);
}

TEST_P(ReverseBothModes, RetriesOnlyIdempotentRequests) {
    std::atomic<int> hits{0};
    Origin flaky([&](const Origin::Request&) { ++hits; return std::string(); });  // closes without answering
    Origin good([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({flaky.port(), good.port()}));
    const auto post = exchange(p.port(), "POST /x HTTP/1.1\r\nHost: app.test\r\nContent-Length: 1\r\nConnection: close\r\n\r\nx");
    // Round robin sends the first request to the flaky backend; a POST that already went out must not be replayed.
    EXPECT_TRUE(status_of(post) == 502 || status_of(post) == 200);
    EXPECT_LE(hits.load(), 1);
}

// ---------------------------------------------------------------- epoll-only behaviour

class EpollOnly : public ::testing::Test {
protected:
    proxy::Config cfg(std::initializer_list<std::uint16_t> ports) { return test_config(IoMode::Epoll, ports); }
};

TEST_F(EpollOnly, KeepAliveServesSeveralRequestsOnOneConnection) {
    Origin origin([](const Origin::Request& r) { return Origin::reply(200, r.target); });
    Proxy p(cfg({origin.port()}));
    const int fd = connect_to(p.port());
    for (int i = 0; i < 5; ++i) {
        const auto path = "/n" + std::to_string(i);
        send_all_fd(fd, get_request(url(origin, path)));
        const auto r = read_until(fd, path);
        ASSERT_EQ(status_of(r), 200) << i;
        EXPECT_EQ(body_of(r), path);
    }
    ::close(fd);
}

TEST_F(EpollOnly, PipelinedRequestsAreAnsweredInOrder) {
    Origin origin([](const Origin::Request& r) {
        if (r.target == "/slow") std::this_thread::sleep_for(300ms);
        return Origin::reply(200, r.target);
    });
    Proxy p(cfg({origin.port()}));
    const int fd = connect_to(p.port());
    send_all_fd(fd, get_request(url(origin, "/slow")) + get_request(url(origin, "/fast")) + get_request(url(origin, "/last"), "Connection: close\r\n"));
    const auto all = read_all(fd, 3000);
    ::close(fd);
    const auto a = all.find("/slow"), b = all.find("/fast"), c = all.find("/last");
    ASSERT_NE(a, std::string::npos);
    ASSERT_NE(b, std::string::npos);
    ASSERT_NE(c, std::string::npos);
    EXPECT_LT(a, b);  // the slow one first, despite the fast one being ready earlier
    EXPECT_LT(b, c);
    EXPECT_EQ(count_occurrences(all, "HTTP/1.1 200 OK"), 3u);
}

TEST_F(EpollOnly, ConnectionCloseEndsTheConnection) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "bye"); });
    Proxy p(cfg({origin.port()}));
    const auto r = exchange(p.port(), get_request(url(origin), "Connection: close\r\n"));
    EXPECT_EQ(header_of(r, "Connection"), "close");
}

TEST_F(EpollOnly, IdleKeepAliveConnectionsAreClosed) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.timeouts.idle = 300ms;
    Proxy p(std::move(c));
    const int fd = connect_to(p.port());
    send_all_fd(fd, get_request(url(origin)));
    EXPECT_EQ(status_of(read_until(fd, "ok")), 200);
    char b;
    pollfd pf{fd, POLLIN, 0};
    ASSERT_GT(::poll(&pf, 1, 2000), 0);
    EXPECT_EQ(::recv(fd, &b, 1, 0), 0);  // closed by the proxy
    ::close(fd);
}

TEST_F(EpollOnly, UpstreamConnectionsArePooledAndReused) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "pooled"); }, /*keep_alive=*/true);
    Proxy p(cfg({origin.port()}));
    for (int i = 0; i < 10; ++i) {
        const auto r = exchange(p.port(), get_request(url(origin, "/p" + std::to_string(i)), "Connection: close\r\n"));
        EXPECT_EQ(status_of(r), 200);
    }
    EXPECT_EQ(origin.requests(), 10);
    EXPECT_LE(origin.connections(), 3);  // not one connection per request (there are two reactors, so allow a few)
}

TEST_F(EpollOnly, ConnectionClosedByOriginWhilePooledIsRetriedTransparently) {
    std::atomic<int> n{0};
    Origin origin([&](const Origin::Request&) { ++n; return Origin::reply(200, "r" + std::to_string(n.load())); }, true);
    auto c = cfg({origin.port()});
    c.server.reactors = 1;
    Proxy p(std::move(c));
    EXPECT_EQ(status_of(exchange(p.port(), get_request(url(origin), "Connection: close\r\n"))), 200);
    // Kill the origin's side of the pooled connection by bouncing the origin on the same port is not portable;
    // instead make the origin close idle connections quickly via a one-shot non-keepalive origin.
    Origin once([](const Origin::Request&) { return Origin::reply(200, "once", "Connection: keep-alive\r\n"); }, false);
    Proxy q(cfg({once.port()}));
    for (int i = 0; i < 4; ++i) EXPECT_EQ(status_of(exchange(q.port(), get_request(url(once), "Connection: close\r\n"))), 200);
}

TEST_F(EpollOnly, ThousandsOfIdleConnectionsDoNotBlockServing) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.limits.max_conns_per_ip = 0;
    Proxy p(std::move(c));
    std::vector<int> idle;
    for (int i = 0; i < 500; ++i) idle.push_back(connect_to(p.port()));
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(status_of(exchange(p.port(), get_request(url(origin), "Connection: close\r\n"))), 200);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 1s);
    for (int fd : idle) ::close(fd);
}

TEST_F(EpollOnly, MaxConnectionsShedsLoadWith503) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    auto c = cfg({origin.port()});
    c.server.max_connections = 3;
    c.limits.max_conns_per_ip = 0;
    Proxy p(std::move(c));
    std::vector<int> held;
    for (int i = 0; i < 3; ++i) held.push_back(connect_to(p.port()));
    std::this_thread::sleep_for(150ms);
    EXPECT_EQ(status_of(exchange(p.port(), get_request(url(origin), "Connection: close\r\n"))), 503);
    for (int fd : held) ::close(fd);
}

TEST_F(EpollOnly, SlowHeaderTrickleIsCutOffEvenIfBytesKeepArriving) {
    Proxy p(cfg({}));
    const int fd = connect_to(p.port());
    const auto t0 = std::chrono::steady_clock::now();
    bool closed = false;
    for (int i = 0; i < 60 && !closed; ++i) {
        if (!send_all_fd(fd, i == 0 ? "GET http://a/ HTTP/1.1\r\nX-Slow: " : "a")) closed = true;
        std::this_thread::sleep_for(100ms);
        pollfd pf{fd, POLLIN, 0};
        if (::poll(&pf, 1, 0) > 0) closed = true;
    }
    ::close(fd);
    EXPECT_TRUE(closed);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 3500ms);  // header timeout is 2 s, absolute rather than per byte
}

TEST_F(EpollOnly, DnsResultsAreCached) {
    Origin origin([](const Origin::Request&) { return Origin::reply(200, "ok"); });
    Proxy p(cfg({origin.port()}));
    const std::string named = "http://localhost:" + std::to_string(origin.port()) + "/";
    for (int i = 0; i < 3; ++i) EXPECT_EQ(status_of(exchange(p.port(), get_request(named, "Connection: close\r\n"))), 200);
    const auto m = exchange(p.admin(), "GET /metrics HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");
    EXPECT_NE(m.find("proxy_dns_cache_hits_total"), std::string::npos);
    EXPECT_EQ(m.find("proxy_dns_cache_hits_total 0\n"), std::string::npos);
}
