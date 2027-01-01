#include <gtest/gtest.h>

#include "response_parser.hpp"

using namespace proxy;

namespace {
struct R {
    ResponseParser p;
    ResponseParser::Out out;
    bool ok = true;
    explicit R(ResponseParser::Options o = {}) : p(o) {}
    bool feed(std::string_view s) { return ok = ok && p.feed(s, out); }
};
}  // namespace

TEST(ResponseParser, ContentLengthResponse) {
    R r;
    ASSERT_TRUE(r.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhel"));
    EXPECT_FALSE(r.p.complete());
    ASSERT_TRUE(r.feed("lo"));
    EXPECT_TRUE(r.p.complete());
    EXPECT_EQ(r.out.wire, "hello");
    EXPECT_TRUE(r.p.origin_keepalive());
}

TEST(ResponseParser, RejectsInvalidVersions) {  // review defect: invalid upstream HTTP version
    for (const char* bad : {"HTTP/2.0 200 OK\r\n\r\n", "HTTP/0.9 200 OK\r\n\r\n", "HTTP/1.2 200 OK\r\n\r\n",
                            "HTTPS/1.1 200 OK\r\n\r\n", "http/1.1 200 OK\r\n\r\n", "HTTP/1.1 20 OK\r\n\r\n",
                            "HTTP/1.1 2000 OK\r\n\r\n", "HTTP/1.1 abc OK\r\n\r\n", "ICY 200 OK\r\n\r\n",
                            "HTTP/1.1 099 Low\r\n\r\n", "HTTP/1.1 600 High\r\n\r\n"}) {
        R r;
        EXPECT_FALSE(r.feed(bad)) << bad;
    }
}

TEST(ResponseParser, AcceptsHttp10AndMissingReason) {
    R a;
    ASSERT_TRUE(a.feed("HTTP/1.0 200 OK\r\n\r\nbody"));
    EXPECT_TRUE(a.p.http10());
    EXPECT_TRUE(a.p.close_delimited());
    EXPECT_FALSE(a.p.origin_keepalive());
    R b;
    ASSERT_TRUE(b.feed("HTTP/1.1 204\r\n\r\n"));
    EXPECT_TRUE(b.p.complete());
}

TEST(ResponseParser, MalformedChunkedBodyIsAnError) {
    R r;
    ASSERT_TRUE(r.feed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n"));
    EXPECT_FALSE(r.feed("zz\r\n"));
    R t;
    t.feed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabcXX");
    EXPECT_FALSE(t.ok);
}

TEST(ResponseParser, TruncatedResponsesAreNotComplete) {
    R len;
    ASSERT_TRUE(len.feed("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc"));
    EXPECT_FALSE(len.p.finish());
    R chunked;
    ASSERT_TRUE(chunked.feed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n"));
    EXPECT_FALSE(chunked.p.finish());
    R close;
    ASSERT_TRUE(close.feed("HTTP/1.0 200 OK\r\n\r\nabc"));
    EXPECT_TRUE(close.p.finish());  // close-delimited: EOF is the end
}

TEST(ResponseParser, ConflictingContentLengthIsRejected) {
    R r;
    EXPECT_FALSE(r.feed("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabc"));
    R ok;
    EXPECT_TRUE(ok.feed("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc"));
}

TEST(ResponseParser, InterimResponsesAreCollected) {
    R r;
    ASSERT_TRUE(r.feed("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n"
                       "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi"));
    EXPECT_TRUE(r.p.complete());
    EXPECT_NE(r.out.interim.find("100 Continue"), std::string::npos);
    EXPECT_NE(r.out.interim.find("103 Early Hints"), std::string::npos);
    EXPECT_EQ(r.p.status(), 200);
}

TEST(ResponseParser, UnsolicitedSwitchingProtocolsIsRejected) {
    R r;
    EXPECT_FALSE(r.feed("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n"));
    ResponseParser::Options o;
    o.upgrade_request = true;
    R u(o);
    ASSERT_TRUE(u.feed("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\nFRAME"));
    EXPECT_TRUE(u.p.upgraded());
}

TEST(ResponseParser, HeadAndNoBodyStatuses) {
    ResponseParser::Options o;
    o.head_request = true;
    R h(o);
    ASSERT_TRUE(h.feed("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n"));
    EXPECT_TRUE(h.p.complete());
    R nm;
    ASSERT_TRUE(nm.feed("HTTP/1.1 304 Not Modified\r\nETag: \"x\"\r\n\r\n"));
    EXPECT_TRUE(nm.p.complete());
}

TEST(ResponseParser, DetectsSurplusBytes) {
    R r;
    ASSERT_TRUE(r.feed("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhiEXTRA"));
    EXPECT_TRUE(r.p.surplus());
}

TEST(ResponseParser, HeaderBlockLimit) {
    ResponseParser::Options o;
    o.max_head_bytes = 128;
    R r(o);
    EXPECT_FALSE(r.feed("HTTP/1.1 200 OK\r\nX: " + std::string(500, 'a') + "\r\n\r\n"));
}
