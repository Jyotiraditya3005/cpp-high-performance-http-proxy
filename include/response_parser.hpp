#pragma once
#include <string>
#include <string_view>

#include "chunked.hpp"
#include "http_common.hpp"

namespace proxy {

// Incrementally reads an origin response so the proxy knows where it ends and whether it
// arrived completely. It validates framing; header rewriting is the relay's job.
class ResponseParser {
public:
    struct Options {
        bool head_request = false;
        bool upgrade_request = false;
        std::size_t max_head_bytes = 64 * 1024;
    };
    struct Out {
        std::string interim;  // raw 1xx responses (except 101) to pass on
        std::string wire;     // body bytes as received, chunk framing included
        std::string payload;  // decoded body bytes; only filled when want_payload is set
        bool want_payload = false;
    };

    explicit ResponseParser(Options options) : options_(options) {}

    // Returns false on a malformed response.
    bool feed(std::string_view data, Out& out);
    // The origin closed the connection. Returns true if the response is complete.
    bool finish();

    bool head_done() const { return head_done_; }
    bool complete() const { return complete_; }
    bool upgraded() const { return framing_ == Framing::Upgrade; }
    bool close_delimited() const { return framing_ == Framing::Close; }
    bool chunked() const { return framing_ == Framing::Chunked; }
    bool has_body() const { return framing_ != Framing::None; }
    bool surplus() const { return surplus_; }  // origin sent more than the framing allows
    bool origin_keepalive() const { return origin_keepalive_; }
    int status() const { return status_; }
    bool http10() const { return http10_; }
    const std::string& reason() const { return reason_; }
    const http::Headers& headers() const { return headers_; }

private:
    enum class Framing { None, Length, Chunked, Close, Upgrade };

    bool parse_head(std::string_view head);
    bool feed_body(std::string_view data, Out& out);

    Options options_;
    bool head_done_ = false;
    bool complete_ = false;
    bool surplus_ = false;
    bool http10_ = false;
    bool origin_keepalive_ = false;
    int status_ = 0;
    int interim_count_ = 0;
    Framing framing_ = Framing::Close;
    unsigned long long remaining_ = 0;
    http::ChunkedDecoder chunk_;
    std::string buffer_;
    std::string reason_;
    http::Headers headers_;
};

}  // namespace proxy
