#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <thread>

#include "auth.hpp"
#include "limiter.hpp"
#include "socket_manager.hpp"
#include "util.hpp"

using namespace proxy;
using namespace std::chrono_literals;

namespace {
sockaddr_storage v4(const char* text) {
    sockaddr_storage s{};
    auto* a = reinterpret_cast<sockaddr_in*>(&s);
    a->sin_family = AF_INET;
    inet_pton(AF_INET, text, &a->sin_addr);
    return s;
}
sockaddr_storage v6(const char* text) {
    sockaddr_storage s{};
    auto* a = reinterpret_cast<sockaddr_in6*>(&s);
    a->sin6_family = AF_INET6;
    inet_pton(AF_INET6, text, &a->sin6_addr);
    return s;
}
bool blocked(const sockaddr_storage& s) { return net::is_blocked_address(reinterpret_cast<const sockaddr*>(&s)); }
bool metadata(const sockaddr_storage& s) { return net::is_metadata_address(reinterpret_cast<const sockaddr*>(&s)); }
}  // namespace

TEST(AddressPolicy, BlocksPrivateLoopbackLinkLocalAndReserved) {
    for (const char* ip : {"127.0.0.1", "127.8.8.8", "10.1.2.3", "172.16.0.1", "172.31.255.255", "192.168.1.1",
                           "169.254.1.1", "0.0.0.0", "100.64.0.1", "224.0.0.1", "240.0.0.1", "255.255.255.255",
                           "192.0.2.1", "198.51.100.1", "203.0.113.1", "198.18.0.1"})
        EXPECT_TRUE(blocked(v4(ip))) << ip;
    for (const char* ip : {"8.8.8.8", "1.1.1.1", "172.32.0.1", "93.184.216.34"}) EXPECT_FALSE(blocked(v4(ip))) << ip;
}

TEST(AddressPolicy, Ipv6AndMappedAddresses) {
    for (const char* ip : {"::1", "::", "fe80::1", "fc00::1", "fd12::1", "ff02::1", "::ffff:127.0.0.1",
                           "::ffff:10.0.0.1", "::ffff:169.254.169.254", "64:ff9b::7f00:1"})
        EXPECT_TRUE(blocked(v6(ip))) << ip;
    EXPECT_FALSE(blocked(v6("2606:4700:4700::1111")));
    EXPECT_FALSE(blocked(v6("::ffff:8.8.8.8")));
}

TEST(AddressPolicy, MetadataEndpointsAreRecognised) {
    for (const char* ip : {"169.254.169.254", "169.254.169.124", "100.100.100.200"}) EXPECT_TRUE(metadata(v4(ip))) << ip;
    EXPECT_TRUE(metadata(v6("fd00:ec2::254")));
    EXPECT_TRUE(metadata(v6("::ffff:169.254.169.254")));
    EXPECT_FALSE(metadata(v4("8.8.8.8")));
}

TEST(AddressPolicy, FilterAppliesToTheResolvedAddresses) {
    net::Endpoint pub, priv, meta;
    pub.addr = v4("8.8.8.8"); pub.len = sizeof(sockaddr_in);
    priv.addr = v4("10.0.0.5"); priv.len = sizeof(sockaddr_in);
    meta.addr = v4("169.254.169.254"); meta.len = sizeof(sockaddr_in);

    net::AddressPolicy strict;
    auto r = net::filter({pub, priv}, &strict);
    EXPECT_EQ(r.endpoints.size(), 1u);  // the private answer is dropped, so rebinding to it fails
    r = net::filter({priv}, &strict);
    EXPECT_TRUE(r.endpoints.empty());
    EXPECT_TRUE(r.blocked);

    net::AddressPolicy open;
    open.allow_private = true;
    EXPECT_EQ(net::filter({priv}, &open).endpoints.size(), 1u);
    EXPECT_TRUE(net::filter({meta}, &open).endpoints.empty());  // metadata is blocked even so

    EXPECT_EQ(net::filter({meta, priv}, nullptr).endpoints.size(), 2u);  // trusted backend: no filtering
}

TEST(AddressPolicy, CidrAllowAndDeny) {
    net::AddressPolicy p;
    p.allow.push_back(*net::Cidr::parse("10.20.0.0/16"));
    p.deny.push_back(*net::Cidr::parse("8.8.8.0/24"));
    net::Endpoint inside, outside, denied;
    inside.addr = v4("10.20.1.1"); inside.len = sizeof(sockaddr_in);
    outside.addr = v4("10.30.1.1"); outside.len = sizeof(sockaddr_in);
    denied.addr = v4("8.8.8.8"); denied.len = sizeof(sockaddr_in);
    EXPECT_EQ(net::filter({inside}, &p).endpoints.size(), 1u);
    EXPECT_TRUE(net::filter({outside}, &p).endpoints.empty());
    EXPECT_TRUE(net::filter({denied}, &p).endpoints.empty());
}

TEST(Cidr, ParsesAndMatches) {
    const auto c = net::Cidr::parse("192.168.4.0/22");
    ASSERT_TRUE(c);
    const auto in = v4("192.168.7.255"), out = v4("192.168.8.0");
    EXPECT_TRUE(c->contains(reinterpret_cast<const sockaddr*>(&in)));
    EXPECT_FALSE(c->contains(reinterpret_cast<const sockaddr*>(&out)));
    const auto c6 = net::Cidr::parse("2001:db8::/32");
    ASSERT_TRUE(c6);
    const auto a6 = v6("2001:db8:1::1");
    EXPECT_TRUE(c6->contains(reinterpret_cast<const sockaddr*>(&a6)));
    EXPECT_FALSE(c6->contains(reinterpret_cast<const sockaddr*>(&in)));  // family mismatch
    for (const char* bad : {"", "10.0.0.0/33", "10.0.0.0/-1", "nope/8", "10.0.0.0/x", "::/129"})
        EXPECT_FALSE(net::Cidr::parse(bad)) << bad;
}

// ---------------------------------------------------------------- rate limiting

TEST(RateLimiter, TokenBucketAllowsBurstThenRefills) {
    RateLimiter rl;
    const auto t0 = RateLimiter::Clock::now();
    for (int i = 0; i < 5; ++i) EXPECT_TRUE(rl.allow("ip", 10, 5, t0)) << i;
    EXPECT_FALSE(rl.allow("ip", 10, 5, t0));
    EXPECT_TRUE(rl.allow("ip", 10, 5, t0 + 150ms));   // 1.5 tokens refilled
    EXPECT_FALSE(rl.allow("ip", 10, 5, t0 + 150ms));
    EXPECT_TRUE(rl.allow("other", 10, 5, t0));         // keys are independent
}

TEST(RateLimiter, ZeroMeansUnlimitedAndHasTokenDoesNotConsume) {
    RateLimiter rl;
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(rl.allow("k", 0, 0));
    const auto t0 = RateLimiter::Clock::now();
    EXPECT_TRUE(rl.has_token("x", 1, 1, t0));
    EXPECT_TRUE(rl.has_token("x", 1, 1, t0));
    EXPECT_TRUE(rl.allow("x", 1, 1, t0));
    EXPECT_FALSE(rl.has_token("x", 1, 1, t0));
}

TEST(RateLimiter, ThreadSafe) {
    RateLimiter rl;
    std::atomic<int> allowed{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&] { for (int i = 0; i < 1000; ++i) if (rl.allow("shared", 0.001, 100)) ++allowed; });
    for (auto& t : ts) t.join();
    EXPECT_LE(allowed.load(), 101);
}

TEST(ConnLimiter, EnforcesPerAddressLimitAndReleasesOnDestruction) {
    ConnLimiter cl;
    auto a = cl.acquire("1.2.3.4", 2);
    auto b = cl.acquire("1.2.3.4", 2);
    ASSERT_TRUE(a && b);
    EXPECT_FALSE(cl.acquire("1.2.3.4", 2));
    EXPECT_TRUE(cl.acquire("5.6.7.8", 2));
    a.reset();
    EXPECT_TRUE(cl.acquire("1.2.3.4", 2));
    EXPECT_TRUE(cl.acquire("9.9.9.9", 0));  // 0 = unlimited
}

// ---------------------------------------------------------------- authentication

namespace {
std::string basic(const std::string& user, const std::string& pass) {
    return "Basic " + util::base64_encode(user + ":" + pass);
}
struct AuthFixture : Authenticator {
    AuthFixture() { configure({{"alice", hash_password("s3cret", 1000), "dev"}}, 60); }
};

}  // namespace

TEST(Auth, HashFormatAndVerification) {
    const auto h = Authenticator::hash_password("pw", 1000);
    EXPECT_EQ(h.rfind("pbkdf2-sha256$1000$", 0), 0u);
    EXPECT_NE(h, Authenticator::hash_password("pw", 1000));  // salted
    AuthFixture a;
    const auto ok = a.verify(basic("alice", "s3cret"));
    EXPECT_TRUE(ok.ok);
    EXPECT_EQ(ok.user, "alice");
    EXPECT_EQ(ok.role, "dev");
}

TEST(Auth, RejectsBadCredentialsAndMalformedHeaders) {
    AuthFixture a;
    EXPECT_FALSE(a.verify(basic("alice", "wrong")).ok);
    EXPECT_FALSE(a.verify(basic("mallory", "s3cret")).ok);
    EXPECT_FALSE(a.verify(basic("alice", "")).ok);
    for (const char* bad : {"", "Basic", "Basic !!!", "Bearer abc", "basic", "Basic YWxpY2U="})  // last: no colon
        EXPECT_FALSE(a.verify(bad).ok) << bad;
}

TEST(Auth, SuccessIsCachedSoTheSlowHashIsPaidOnce) {
    AuthFixture a;
    AuthResult r;
    EXPECT_FALSE(a.cached(basic("alice", "s3cret"), r));
    ASSERT_TRUE(a.verify(basic("alice", "s3cret")).ok);
    EXPECT_TRUE(a.cached(basic("alice", "s3cret"), r));
    EXPECT_EQ(r.user, "alice");
    EXPECT_FALSE(a.cached(basic("alice", "wrong"), r));
    a.verify(basic("alice", "wrong"));
    EXPECT_FALSE(a.cached(basic("alice", "wrong"), r));  // failures are never cached
}

TEST(Util, Base64AndConstantTimeCompare) {
    for (const std::string s : std::vector<std::string>{"", "a", "ab", "abc", "abcd", std::string("\0\xff\x01", 3)})
        EXPECT_EQ(util::base64_decode(util::base64_encode(s)), s);
    EXPECT_FALSE(util::base64_decode("a"));
    EXPECT_FALSE(util::base64_decode("@@@@"));
    EXPECT_TRUE(util::constant_time_equal("abc", "abc"));
    EXPECT_FALSE(util::constant_time_equal("abc", "abd"));
    EXPECT_FALSE(util::constant_time_equal("abc", "abcd"));
    EXPECT_EQ(util::random_hex(8).size(), 16u);
    EXPECT_NE(util::random_hex(8), util::random_hex(8));
    EXPECT_EQ(util::sha256("abc").size(), 32u);
}
