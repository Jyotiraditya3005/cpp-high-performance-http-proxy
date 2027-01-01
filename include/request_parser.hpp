#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "chunked.hpp"
#include "http_common.hpp"

namespace proxy {

struct HttpRequest {
    std::string method;
    std::string host;  // lower-case, without brackets for IPv6 literals
    std::uint16_t port = 80;
    std::string path = "/";  // includes the query string
    std::string version;     // "HTTP/1.0" or "HTTP/1.1"
    http::Headers headers;
    std::string body;        // already de-chunked
    std::string host_header; // Host exactly as the client sent it (may be empty)
    bool keep_alive = false; // client wants the connection kept open
    bool websocket = false;  // valid WebSocket upgrade request

    bool is_connect() const { return method == "CONNECT"; }
    bool http10() const { return version == "HTTP/1.0"; }
    std::string authority() const;  // host[:port] as used in a Host header
};

struct ParserLimits {
    std::size_t max_header_bytes = 16 * 1024;
    std::size_t max_body_bytes = 1024 * 1024;
    bool reverse = false;  // reverse proxy: origin-form targets; forward proxy: absolute-form
};

// Incremental parser: TCP delivers a byte stream, so feed() may be called many times.
class RequestParser {
public:
    enum class Status { NeedMore, Complete, Error };

    explicit RequestParser(ParserLimits limits) : limits_(limits), chunk_(limits.max_body_bytes) {}
    RequestParser(std::size_t max_header_bytes, std::size_t max_body_bytes)
        : RequestParser(ParserLimits{max_header_bytes, max_body_bytes, false}) {}

    Status feed(std::string_view data);

    const HttpRequest& request() const { return request_; }
    bool head_done() const { return head_done_; }
    int error_status() const { return error_status_; }
    const std::string& error_reason() const { return error_reason_; }
    // Bytes that arrived after the request: a pipelined request, or the start of a tunnel.
    const std::string& leftover() const { return buffer_; }
    // True once, if the client is waiting for "100 Continue" before sending its body.
    bool take_continue() {
        const bool value = expect_continue_;
        expect_continue_ = false;
        return value;
    }

private:
    enum class Body { None, Length, Chunked };

    Status fail(int status, std::string reason);
    Status parse_head(std::string_view head);

    ParserLimits limits_;
    http::ChunkedDecoder chunk_;
    Body body_mode_ = Body::None;
    std::size_t body_length_ = 0;
    bool head_done_ = false;
    bool expect_continue_ = false;
    Status status_ = Status::NeedMore;
    std::string buffer_;
    HttpRequest request_;
    int error_status_ = 0;
    std::string error_reason_;
};

}  // namespace proxy
