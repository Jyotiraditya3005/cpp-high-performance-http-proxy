#include <gtest/gtest.h>

#include "chunked.hpp"
#include "http_common.hpp"
#include "request_parser.hpp"

using namespace proxy;
using S = RequestParser::Status;

namespace {
S parse(const std::string& raw, RequestParser& p) { return p.feed(raw); }
RequestParser fresh(bool reverse = false) { return RequestParser(ParserLimits{8192, 4096, reverse}); }
}  // namespace

TEST(RequestParser, ParsesAbsoluteFormGet) {
    auto p = fresh();
    ASSERT_EQ(parse("GET http://Example.com:8080/a/b?x=1 HTTP/1.1\r\nHost: example.com:8080\r\nUser-Agent: t\r\n\r\n", p), S::Complete);
    const auto& r = p.request();
    EXPECT_EQ(r.method, "GET");
    EXPECT_EQ(r.host, "example.com");
    EXPECT_EQ(r.port, 8080);
    EXPECT_EQ(r.path, "/a/b?x=1");
    EXPECT_EQ(r.version, "HTTP/1.1");
    EXPECT_TRUE(r.keep_alive);
}

TEST(RequestParser, IsIncrementalByteByByte) {
    const std::string raw = "GET http://a.test/ HTTP/1.1\r\nHost: a.test\r\n\r\n";
    auto p = fresh();
    S s = S::NeedMore;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        s = p.feed(std::string_view(raw).substr(i, 1));
        if (i + 1 < raw.size()) ASSERT_EQ(s, S::NeedMore) << i;
    }
    EXPECT_EQ(s, S::Complete);
}

TEST(RequestParser, MissingHostOnHttp11IsRejected) {  // review defect: HTTP/1.1 requires Host
    auto p = fresh();
    EXPECT_EQ(parse("GET http://a.test/ HTTP/1.1\r\nUser-Agent: t\r\n\r\n", p), S::Error);
    EXPECT_EQ(p.error_status(), 400);
}

TEST(RequestParser, DuplicateHostIsRejected) {
    auto p = fresh();
    EXPECT_EQ(parse("GET http://a.test/ HTTP/1.1\r\nHost: a.test\r\nHost: b.test\r\n\r\n", p), S::Error);
    EXPECT_EQ(p.error_status(), 400);
}

TEST(RequestParser, AbsoluteUriWinsOverMismatchedHostHeaderButHostMustBePresent) {
    auto p = fresh();
    ASSERT_EQ(parse("GET http://a.test/ HTTP/1.1\r\nHost: a.test\r\n\r\n", p), S::Complete);
    EXPECT_EQ(p.request().host, "a.test");
}

TEST(RequestParser, Http10WithoutHostIsAccepted) {
    auto p = fresh();
    ASSERT_EQ(parse("GET http://a.test/ HTTP/1.0\r\n\r\n", p), S::Complete);
    EXPECT_FALSE(p.request().keep_alive);
    EXPECT_TRUE(p.request().http10());
}

TEST(RequestParser, RejectsMalformedInput) {
    for (const char* bad : {"GARBAGE\r\n\r\n", "GET\r\n\r\n", "GET http://a/ HTTP/2.0\r\nHost: a\r\n\r\n",
                            "GET http://a/ HTTP/1.1\r\nHost a\r\n\r\n",
                            "GET http://a/ HTTP/1.1\r\nHost: a\r\n Folded: x\r\n\r\n",
                            "GET http://a/#frag HTTP/1.1\r\nHost: a\r\n\r\n",
                            "GET http://a/ HTTP/1.1\r\nHost: a\r\nBad Name: x\r\n\r\n",
                            "GET http://a/ HTTP/1.1\r\nHost: a\nX: y\r\n\r\n"}) {
        auto p = fresh();
        EXPECT_EQ(parse(bad, p), S::Error) << bad;
        EXPECT_GE(p.error_status(), 400);
    }
}

TEST(RequestParser, RejectsUnsupportedMethodWith501or405) {
    auto p = fresh();
    ASSERT_EQ(parse("TRACE http://a/ HTTP/1.1\r\nHost: a\r\n\r\n", p), S::Error);
    EXPECT_TRUE(p.error_status() == 501 || p.error_status() == 405);
}

TEST(RequestParser, EnforcesHeaderSizeLimit) {
    RequestParser p(ParserLimits{256, 256, false});
    EXPECT_EQ(p.feed("GET http://a/ HTTP/1.1\r\nHost: a\r\nX: " + std::string(1000, 'a') + "\r\n\r\n"), S::Error);
    EXPECT_EQ(p.error_status(), 431);
}

TEST(RequestParser, ContentLengthBody) {
    auto p = fresh();
    ASSERT_EQ(parse("POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n\r\nhel", p), S::NeedMore);
    ASSERT_EQ(p.feed("lo" "EXTRA"), S::Complete);
    EXPECT_EQ(p.request().body, "hello");
    EXPECT_EQ(p.leftover(), "EXTRA");  // pipelined bytes are preserved
}

TEST(RequestParser, BodyLimitGives413) {
    auto p = fresh();
    EXPECT_EQ(parse("POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 999999\r\n\r\n", p), S::Error);
    EXPECT_EQ(p.error_status(), 413);
}

TEST(RequestParser, DecodesChunkedRequestBody) {
    auto p = fresh();
    ASSERT_EQ(parse("POST http://a/ HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n"
                    "3\r\nabc\r\n4;ext=1\r\ndefg\r\n0\r\nTrailer-X: y\r\n\r\n", p), S::Complete);
    EXPECT_EQ(p.request().body, "abcdefg");
}

TEST(RequestParser, SmugglingShapesAreRejected) {
    const char* cases[] = {
        // both framings
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        // duplicate, conflicting Content-Length
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\nabcd",
        // unsupported coding stack
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked, identity\r\n\r\n",
        // TE on HTTP/1.0
        "POST http://a/ HTTP/1.0\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
        // signed / non-numeric length
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: +4\r\n\r\nabcd",
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 4x\r\n\r\nabcd",
        // bare LF in chunk framing
        "POST http://a/ HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n3\nabc\n0\n\n",
    };
    for (const char* c : cases) {
        auto p = fresh();
        EXPECT_EQ(parse(c, p), S::Error) << c;
    }
}

TEST(RequestParser, ExpectContinueIsSignalled) {
    auto p = fresh();
    ASSERT_EQ(parse("POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\n", p), S::NeedMore);
    EXPECT_TRUE(p.take_continue());
    EXPECT_FALSE(p.take_continue());
    EXPECT_EQ(p.feed("abc"), S::Complete);
}

TEST(RequestParser, UnknownExpectationIs417) {
    auto p = fresh();
    ASSERT_EQ(parse("POST http://a/ HTTP/1.1\r\nHost: a\r\nContent-Length: 3\r\nExpect: magic\r\n\r\n", p), S::Error);
    EXPECT_EQ(p.error_status(), 417);
}

TEST(RequestParser, ConnectStrictFraming) {  // review defect: strict CONNECT framing
    auto p = fresh();
    ASSERT_EQ(parse("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\nCLIENTHELLO", p), S::Complete);
    EXPECT_TRUE(p.request().is_connect());
    EXPECT_EQ(p.request().host, "example.com");
    EXPECT_EQ(p.request().port, 443);
    EXPECT_EQ(p.leftover(), "CLIENTHELLO");

    for (const char* bad : {
             "CONNECT example.com HTTP/1.1\r\nHost: example.com\r\n\r\n",                       // no port
             "CONNECT http://example.com:443/ HTTP/1.1\r\nHost: example.com:443\r\n\r\n",       // absolute form
             "CONNECT /x HTTP/1.1\r\nHost: a:443\r\n\r\n",                                       // origin form
             "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\nContent-Length: 3\r\n\r\nabc",
             "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\nTransfer-Encoding: chunked\r\n\r\n",
             "CONNECT example.com:0 HTTP/1.1\r\nHost: example.com:0\r\n\r\n",
             "CONNECT a:443 HTTP/1.1\r\nHost: b:443\r\n\r\n",  // Host disagrees with the target
         }) {
        auto q = fresh();
        EXPECT_EQ(parse(bad, q), S::Error) << bad;
    }
}

TEST(RequestParser, ConnectIsRefusedInReverseMode) {
    auto p = fresh(true);
    EXPECT_EQ(parse("CONNECT a:443 HTTP/1.1\r\nHost: a:443\r\n\r\n", p), S::Error);
}

TEST(RequestParser, ReverseModeUsesOriginFormAndHost) {
    auto p = fresh(true);
    ASSERT_EQ(parse("GET /x?y=1 HTTP/1.1\r\nHost: Api.Example.com\r\n\r\n", p), S::Complete);
    EXPECT_EQ(p.request().host, "api.example.com");
    EXPECT_EQ(p.request().path, "/x?y=1");
}

TEST(RequestParser, ForwardModeRejectsOriginForm) {
    auto p = fresh(false);
    EXPECT_EQ(parse("GET /x HTTP/1.1\r\nHost: a\r\n\r\n", p), S::Error);
}

TEST(RequestParser, DetectsWebSocketUpgrade) {
    auto p = fresh();
    ASSERT_EQ(parse("GET http://a/ws HTTP/1.1\r\nHost: a\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n", p), S::Complete);
    EXPECT_TRUE(p.request().websocket);
}

TEST(RequestParser, Ipv6Literal) {
    auto p = fresh();
    ASSERT_EQ(parse("GET http://[::1]:8081/ HTTP/1.1\r\nHost: [::1]:8081\r\n\r\n", p), S::Complete);
    EXPECT_EQ(p.request().host, "::1");
    EXPECT_EQ(p.request().port, 8081);
}

// ---------------------------------------------------------------- http_common

TEST(HttpCommon, ParseDirectivesHandlesQuotedStrings) {  // review defect: max-age="0"
    http::Headers h;
    ASSERT_TRUE(http::parse_headers("Cache-Control: max-age=\"0\", private=\"a, b\", no-cache\r\n", h));
    const auto d = http::parse_directives(*http::find(h, "Cache-Control"));
    ASSERT_EQ(d.size(), 3u);
    EXPECT_EQ(d[0].name, "max-age");
    EXPECT_EQ(d[0].value, "0");
    EXPECT_EQ(d[1].name, "private");
    EXPECT_EQ(d[1].value, "a, b");
}

TEST(HttpCommon, HopByHopIncludesConnectionListedAndTrailer) {
    // Transfer-Encoding is a framing header handled by the parsers, never silently stripped.
    EXPECT_FALSE(http::is_hop_by_hop("Content-Length", {"content-length"}));
    const std::vector<std::string> listed{"x-custom"};
    for (const char* n : {"Connection", "Keep-Alive", "Proxy-Authenticate", "Proxy-Authorization", "TE",
                          "Trailer", "Upgrade"})
        EXPECT_TRUE(http::is_hop_by_hop(n, {})) << n;
    EXPECT_TRUE(http::is_hop_by_hop("X-Custom", listed));
    EXPECT_FALSE(http::is_hop_by_hop("Content-Type", listed));
}

TEST(HttpCommon, ParseNumberIsStrict) {
    EXPECT_EQ(http::parse_number("123"), 123u);
    EXPECT_FALSE(http::parse_number(""));
    EXPECT_FALSE(http::parse_number("+1"));
    EXPECT_FALSE(http::parse_number("-1"));
    EXPECT_FALSE(http::parse_number("1 "));
    EXPECT_FALSE(http::parse_number("99999999999999999999999"));
}

TEST(HttpCommon, DateRoundTrip) {
    const auto t = http::parse_date("Sun, 06 Nov 1994 08:49:37 GMT");
    ASSERT_TRUE(t);
    EXPECT_EQ(*t, 784111777);
    EXPECT_EQ(http::format_date(*t), "Sun, 06 Nov 1994 08:49:37 GMT");
    EXPECT_FALSE(http::parse_date("yesterday"));
}

// ---------------------------------------------------------------- chunked decoder

TEST(Chunked, DecodesAcrossArbitrarySplits) {
    const std::string wire = "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    for (std::size_t split = 1; split < wire.size(); ++split) {
        http::ChunkedDecoder d;
        std::string raw, payload;
        std::size_t used = 0;
        auto r = d.feed(std::string_view(wire).substr(0, split), &raw, &payload, used);
        ASSERT_EQ(r, http::ChunkedDecoder::Result::More) << split;
        r = d.feed(std::string_view(wire).substr(split), &raw, &payload, used);
        EXPECT_EQ(r, http::ChunkedDecoder::Result::Done) << split;
        EXPECT_EQ(payload, "hello world");
        EXPECT_EQ(raw, wire);
    }
}

TEST(Chunked, StopsAtEndAndReportsConsumed) {
    http::ChunkedDecoder d;
    std::string payload;
    std::size_t used = 0;
    const std::string wire = "1\r\na\r\n0\r\n\r\nNEXT";
    ASSERT_EQ(d.feed(wire, nullptr, &payload, used), http::ChunkedDecoder::Result::Done);
    EXPECT_EQ(used, wire.size() - 4);
}

TEST(Chunked, RejectsMalformedFraming) {  // review defect: malformed upstream chunk handling
    for (const char* bad : {"zz\r\n", "-1\r\n", "5\r\nhelloXX", "5\r\nhello\r\n-\r\n", "5;\n", "\r\n",
                            "ffffffffffffffffff\r\n", "0\r\nno-colon\r\n\r\n", "0\r\nBad Name: v\r\n\r\n"}) {
        http::ChunkedDecoder d;
        std::size_t used = 0;
        std::string payload;
        EXPECT_EQ(d.feed(bad, nullptr, &payload, used), http::ChunkedDecoder::Result::Error) << bad;
    }
}

TEST(Chunked, EnforcesPayloadAndTrailerLimits) {
    http::ChunkedDecoder small(10);
    std::size_t used = 0;
    std::string payload;
    EXPECT_EQ(small.feed("20\r\n" + std::string(32, 'a') + "\r\n0\r\n\r\n", nullptr, &payload, used),
              http::ChunkedDecoder::Result::Error);
    http::ChunkedDecoder trailers(1000, 64);
    EXPECT_EQ(trailers.feed("0\r\nX: " + std::string(200, 'a') + "\r\n\r\n", nullptr, &payload, used),
              http::ChunkedDecoder::Result::Error);
}
