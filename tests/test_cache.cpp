#include <gtest/gtest.h>

#include <thread>

#include "cache_manager.hpp"
#include "http_common.hpp"

using namespace proxy;
using namespace std::chrono_literals;
using Clock = CacheManager::Clock;

namespace {
http::Headers hdrs(const std::string& block) {
    http::Headers h;
    EXPECT_TRUE(http::parse_headers(block, h));
    return h;
}

Timing timing_now() {
    const auto now = std::chrono::system_clock::now();
    return {now, now};
}

std::optional<StoredResponse> build(const std::string& resp_headers, std::string body = "body",
                                    const std::string& req_headers = "", int status = 200) {
    return build_stored(status, "HTTP/1.1 " + std::to_string(status) + " X", hdrs(resp_headers), std::move(body),
                        hdrs(req_headers), timing_now());
}

StoredResponse simple(std::size_t body_bytes, std::chrono::seconds life = 60s) {
    auto r = build("Cache-Control: max-age=" + std::to_string(life.count()) + "\r\n", std::string(body_bytes, 'x'));
    return std::move(*r);
}
}  // namespace

// ---------------------------------------------------------------- Cache-Control parsing

TEST(CacheControl, ParsesCommonDirectives) {
    const auto cc = CacheControl::parse(hdrs("Cache-Control: public, max-age=60, s-maxage=30, must-revalidate\r\n"));
    EXPECT_TRUE(cc.is_public);
    EXPECT_TRUE(cc.must_revalidate);
    EXPECT_EQ(cc.max_age, 60u);
    EXPECT_EQ(cc.s_maxage, 30u);
}

TEST(CacheControl, QuotedMaxAgeZeroIsHonoured) {  // review defect
    const auto cc = CacheControl::parse(hdrs("Cache-Control: max-age=\"0\"\r\n"));
    ASSERT_TRUE(cc.max_age.has_value());
    EXPECT_EQ(*cc.max_age, 0u);
    EXPECT_FALSE(build("Cache-Control: max-age=\"0\"\r\n"));  // zero lifetime and no validator: not stored
}

TEST(CacheControl, InvalidMaxAgeMeansStale) {
    const auto cc = CacheControl::parse(hdrs("Cache-Control: max-age=abc\r\n"));
    EXPECT_TRUE(cc.max_age_invalid);
    EXPECT_FALSE(build("Cache-Control: max-age=abc\r\n"));
}

TEST(CacheControl, MultipleHeaderLinesAreCombined) {
    const auto cc = CacheControl::parse(hdrs("Cache-Control: public\r\nCache-Control: max-age=5\r\n"));
    EXPECT_TRUE(cc.is_public);
    EXPECT_EQ(cc.max_age, 5u);
}

TEST(CacheControl, OnlyIfCachedAndMinFresh) {
    const auto cc = CacheControl::parse(hdrs("Cache-Control: only-if-cached, min-fresh=10\r\n"));
    EXPECT_TRUE(cc.only_if_cached);
    EXPECT_EQ(cc.min_fresh, 10u);
}

// ---------------------------------------------------------------- storability

TEST(Storable, RefusesWhatASharedCacheMustNotStore) {
    EXPECT_FALSE(build("Cache-Control: no-store, max-age=60\r\n"));
    EXPECT_FALSE(build("Cache-Control: private, max-age=60\r\n"));
    EXPECT_FALSE(build("Cache-Control: max-age=60\r\nSet-Cookie: a=b\r\n"));
    EXPECT_FALSE(build("Cache-Control: max-age=60\r\nVary: *\r\n"));
    EXPECT_FALSE(build("Content-Type: text/plain\r\n"));  // no explicit lifetime: no heuristics
    EXPECT_FALSE(build("Cache-Control: max-age=60\r\n", "x", "", 500));
    EXPECT_FALSE(build("Cache-Control: max-age=60\r\n", "x", "", 206));
}

TEST(Storable, AuthorizedRequestsNeedExplicitPermission) {
    EXPECT_FALSE(build("Cache-Control: max-age=60\r\n", "x", "Authorization: Bearer t\r\n"));
    EXPECT_TRUE(build("Cache-Control: public, max-age=60\r\n", "x", "Authorization: Bearer t\r\n"));
}

TEST(Storable, LifetimePrecedence) {
    auto a = build("Cache-Control: s-maxage=10, max-age=100\r\n");
    ASSERT_TRUE(a);
    EXPECT_EQ(a->lifetime, 10s);
    auto b = build("Cache-Control: max-age=100\r\nExpires: Thu, 01 Jan 1970 00:00:00 GMT\r\n");
    ASSERT_TRUE(b);
    EXPECT_EQ(b->lifetime, 100s);
}

TEST(Storable, NoCacheIsStoredOnlyWithValidator) {
    EXPECT_FALSE(build("Cache-Control: no-cache, max-age=60\r\n"));
    auto r = build("Cache-Control: no-cache, max-age=60\r\nETag: \"v1\"\r\n");
    ASSERT_TRUE(r);
    EXPECT_EQ(r->lifetime, 0s);  // must revalidate every time
    EXPECT_EQ(r->etag, "\"v1\"");
}

TEST(Storable, AgeHeaderCountsTowardsFreshness) {
    auto r = build("Cache-Control: max-age=60\r\nAge: 50\r\n");
    ASSERT_TRUE(r);
    EXPECT_GE(r->initial_age, 50s);
    CacheManager cache({});
    cache.put("k", std::move(*r));
    const auto now = Clock::now();
    EXPECT_TRUE(cache.get("k", {}, now)->fresh);
    EXPECT_FALSE(cache.get("k", {}, now + 15s));  // 50 + 15 > 60, no validator: dropped
}

TEST(Storable, SerializeAddsAgeAndDropsNothingEssential) {
    auto r = build("Cache-Control: max-age=60\r\nContent-Type: text/plain\r\n", "hello");
    ASSERT_TRUE(r);
    const auto wire = r->serialize(7s, "X-Cache: HIT\r\n");
    EXPECT_NE(wire.find("Age: 7\r\n"), std::string::npos);
    EXPECT_NE(wire.find("X-Cache: HIT\r\n"), std::string::npos);
    EXPECT_NE(wire.find("Content-Length: 5\r\n"), std::string::npos);
    EXPECT_EQ(wire.substr(wire.size() - 5), "hello");
}

// ---------------------------------------------------------------- manager

TEST(CacheManager, HitMissAndExpiry) {
    CacheManager cache({});
    const auto t0 = Clock::now();
    EXPECT_FALSE(cache.get("a", {}, t0));
    cache.put("a", simple(10, 5s), t0);
    auto hit = cache.get("a", {}, t0 + 1s);
    ASSERT_TRUE(hit);
    EXPECT_TRUE(hit->fresh);
    EXPECT_GE(hit->age, 1s);
    EXPECT_FALSE(cache.get("a", {}, t0 + 10s));  // expired and no validator: gone
}

TEST(CacheManager, StaleEntriesWithValidatorsAreRetainedForRevalidation) {
    CacheManager cache({});
    const auto t0 = Clock::now();
    auto r = build("Cache-Control: max-age=5\r\nETag: \"x\"\r\n");
    ASSERT_TRUE(r);
    cache.put("a", std::move(*r), t0);
    const auto stale = cache.get("a", {}, t0 + 10s);
    ASSERT_TRUE(stale);
    EXPECT_FALSE(stale->fresh);
    EXPECT_EQ(stale->entry->etag, "\"x\"");
    EXPECT_FALSE(cache.get("a", {}, t0 + 200s));  // beyond stale retention
}

TEST(CacheManager, LruEvictsLeastRecentlyUsed) {
    std::atomic<std::uint64_t> evictions{0};
    CacheManager::Options o;
    o.shards = 1;
    o.max_object_bytes = 2000;
    {
        CacheManager probe(o);
        probe.put("a", simple(900));
        o.max_bytes = probe.size_bytes() * 7 / 2;  // room for three entries, not four
    }
    CacheManager cache(o, &evictions);
    cache.put("a", simple(900));
    cache.put("b", simple(900));
    cache.put("c", simple(900));
    ASSERT_TRUE(cache.get("a", {}));  // a becomes most recently used
    cache.put("d", simple(900));
    EXPECT_TRUE(cache.get("a", {}));
    EXPECT_FALSE(cache.get("b", {}));  // the least recently used went
    EXPECT_GT(evictions.load(), 0u);
    EXPECT_LE(cache.size_bytes(), o.max_bytes);
}

TEST(CacheManager, OversizedObjectsAreNotStored) {
    CacheManager::Options o;
    o.max_object_bytes = 100;
    CacheManager cache(o);
    cache.put("big", simple(500));
    EXPECT_FALSE(cache.get("big", {}));
    EXPECT_EQ(cache.entries(), 0u);
}

TEST(CacheManager, ReplacingAnEntryKeepsAccountingExact) {
    CacheManager cache({});
    cache.put("a", simple(100));
    const auto one = cache.size_bytes();
    cache.put("a", simple(100));
    EXPECT_EQ(cache.size_bytes(), one);
    EXPECT_EQ(cache.entries(), 1u);
}

TEST(CacheManager, VaryKeepsVariantsApart) {
    CacheManager cache({});
    auto en = build("Cache-Control: max-age=60\r\nVary: Accept-Language\r\n", "hello", "Accept-Language: en\r\n");
    auto de = build("Cache-Control: max-age=60\r\nVary: Accept-Language\r\n", "hallo", "Accept-Language: de\r\n");
    ASSERT_TRUE(en);
    ASSERT_TRUE(de);
    cache.put("u", std::move(*en));
    cache.put("u", std::move(*de));
    EXPECT_EQ(cache.get("u", hdrs("Accept-Language: en\r\n"))->entry->body, "hello");
    EXPECT_EQ(cache.get("u", hdrs("Accept-Language: de\r\n"))->entry->body, "hallo");
    EXPECT_FALSE(cache.get("u", hdrs("Accept-Language: fr\r\n")));
    EXPECT_FALSE(cache.get("u", {}));
}

TEST(CacheManager, InvalidateRemovesEveryVariant) {
    CacheManager cache({});
    for (const char* lang : {"en", "de"}) {
        auto r = build("Cache-Control: max-age=60\r\nVary: Accept-Language\r\n", lang, std::string("Accept-Language: ") + lang + "\r\n");
        cache.put("u", std::move(*r));
    }
    cache.put("other", simple(10));
    cache.invalidate("u");
    EXPECT_FALSE(cache.get("u", hdrs("Accept-Language: en\r\n")));
    EXPECT_FALSE(cache.get("u", hdrs("Accept-Language: de\r\n")));
    EXPECT_TRUE(cache.get("other", {}));
    EXPECT_EQ(cache.entries(), 1u);
}

TEST(CacheManager, SweepRemovesExpiredEntriesProactively) {
    CacheManager cache({});
    const auto t0 = Clock::now();
    for (int i = 0; i < 20; ++i) cache.put("k" + std::to_string(i), simple(10, 2s), t0);
    cache.put("keep", simple(10, 1000s), t0);
    EXPECT_EQ(cache.sweep(t0 + 30s), 20u);
    EXPECT_EQ(cache.entries(), 1u);
}

TEST(CacheManager, ConcurrentAccessIsSafe) {
    CacheManager::Options o;
    o.max_bytes = 20000;
    CacheManager cache(o);
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < 2000; ++i) {
                const auto key = "k" + std::to_string((i * 7 + t) % 50);
                if (i % 3 == 0) cache.put(key, simple(200));
                else if (i % 17 == 0) cache.invalidate(key);
                else cache.get(key, {});
            }
        });
    for (auto& t : threads) t.join();
    EXPECT_LE(cache.size_bytes(), o.max_bytes);
}

TEST(CacheManager, ShardsShareTheByteBudget) {
    CacheManager::Options o;
    o.shards = 8;
    o.max_bytes = 16000;
    CacheManager cache(o);
    for (int i = 0; i < 200; ++i) cache.put("k" + std::to_string(i), simple(500));
    EXPECT_LE(cache.size_bytes(), o.max_bytes);
    EXPECT_GT(cache.entries(), 5u);
}

// ---------------------------------------------------------------- request coalescing

TEST(Flights, FirstJoinerLeadsTheRestWait) {
    FlightTable table;
    auto a = table.join("k");
    EXPECT_TRUE(a.leader);
    auto b = table.join("k");
    EXPECT_FALSE(b.leader);
    std::atomic<int> woken{0};
    EXPECT_TRUE(b.flight->add_waiter([&] { ++woken; }));
    table.finish("k", a.flight, false);  // leader finishes
    EXPECT_EQ(woken, 1);
    EXPECT_TRUE(table.join("k").leader);  // a new flight can start
}

TEST(Flights, UncacheableResultIsRemembered) {
    FlightTable table;
    auto a = table.join("k");
    table.finish("k", a.flight, true);
    EXPECT_TRUE(table.known_uncacheable("k"));
    EXPECT_FALSE(table.known_uncacheable("other"));
}

TEST(Flights, WaitersAddedAfterCompletionAreNotLost) {
    FlightTable table;
    auto a = table.join("k");
    auto b = table.join("k");
    table.finish("k", a.flight, false);
    EXPECT_FALSE(b.flight->add_waiter([] {}));  // already finished: caller proceeds immediately
}

TEST(Flights, BlockingWaitTimesOutAndWakes) {
    FlightTable table;
    auto a = table.join("k");
    auto b = table.join("k");
    EXPECT_FALSE(b.flight->wait_for(20ms));
    std::thread t([&] { std::this_thread::sleep_for(20ms); table.finish("k", a.flight, false); });
    EXPECT_TRUE(b.flight->wait_for(2s));
    t.join();
}
