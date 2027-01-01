#include "request_parser.hpp"

#include <algorithm>

namespace proxy {

std::string HttpRequest::authority() const {
    std::string h = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    if (port != 80) h += ":" + std::to_string(port);
    return h;
}

RequestParser::Status RequestParser::fail(int status, std::string reason) {
    error_status_ = status;
    error_reason_ = std::move(reason);
    return status_ = Status::Error;
}

RequestParser::Status RequestParser::feed(std::string_view data) {
    if (status_ != Status::NeedMore) return status_;
    buffer_.append(data);

    if (!head_done_) {
        const auto end = buffer_.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (buffer_.size() > limits_.max_header_bytes)
                return fail(431, "Request Header Fields Too Large");
            return Status::NeedMore;
        }
        if (end + 4 > limits_.max_header_bytes) return fail(431, "Request Header Fields Too Large");
        if (parse_head(std::string_view(buffer_).substr(0, end + 2)) == Status::Error)
            return status_;
        buffer_.erase(0, end + 4);
        head_done_ = true;
        if (request_.is_connect()) return status_ = Status::Complete;
    }

    switch (body_mode_) {
        case Body::None:
            return status_ = Status::Complete;
        case Body::Length:
            if (buffer_.size() < body_length_) return Status::NeedMore;
            request_.body = buffer_.substr(0, body_length_);
            buffer_.erase(0, body_length_);
            return status_ = Status::Complete;
        case Body::Chunked: {
            std::size_t used = 0;
            const auto result = chunk_.feed(buffer_, nullptr, &request_.body, used);
            buffer_.erase(0, used);
            if (result == http::ChunkedDecoder::Result::Error)
                return chunk_.payload_size() > limits_.max_body_bytes ? fail(413, "Content Too Large")
                                                                      : fail(400, "Bad Request");
            return result == http::ChunkedDecoder::Result::Done ? (status_ = Status::Complete)
                                                                : Status::NeedMore;
        }
    }
    return status_;
}

RequestParser::Status RequestParser::parse_head(std::string_view head) {
    const auto line_end = head.find("\r\n");
    const auto line = head.substr(0, line_end);
    const auto first = line.find(' ');
    const auto last = line.rfind(' ');
    if (first == std::string_view::npos || first == last) return fail(400, "Bad Request");

    request_.method = line.substr(0, first);
    const auto target = line.substr(first + 1, last - first - 1);
    request_.version = line.substr(last + 1);

    if (!http::is_token(request_.method)) return fail(400, "Bad Request");
    if (request_.version != "HTTP/1.1" && request_.version != "HTTP/1.0")
        return fail(505, "HTTP Version Not Supported");
    // No controls, spaces or non-ASCII; '#' never belongs in a request target.
    if (target.empty() || std::any_of(target.begin(), target.end(), [](unsigned char c) {
            return c <= 32 || c >= 127 || c == '#';
        }))
        return fail(400, "Bad Request");

    constexpr std::string_view methods[] = {"GET",   "HEAD",    "POST",   "PUT",
                                            "PATCH", "OPTIONS", "DELETE", "CONNECT"};
    if (std::find(std::begin(methods), std::end(methods), request_.method) == std::end(methods))
        return fail(501, "Not Implemented");

    if (!http::parse_headers(head.substr(line_end + 2), request_.headers))
        return fail(400, "Bad Request");

    // Host: exactly one, and well formed. HTTP/1.1 requires it.
    const auto hosts = http::count(request_.headers, "Host");
    if (hosts > 1) return fail(400, "Duplicate Host Header");
    if (hosts == 1) {
        request_.host_header = *http::find(request_.headers, "Host");
        std::string h;
        std::uint16_t p = 0;
        if (!http::parse_authority(request_.host_header, h, p, false))
            return fail(400, "Invalid Host Header");
    } else if (request_.version == "HTTP/1.1") {
        return fail(400, "Missing Host Header");
    }

    if (request_.is_connect()) {
        request_.port = 0;
        if (limits_.reverse || !http::parse_authority(target, request_.host, request_.port, true))
            return fail(400, "Bad Request");
        if (hosts == 1) {  // the Host header must name the same authority as the request target
            std::string hh;
            std::uint16_t hp = 443;
            if (!http::parse_authority(request_.host_header, hh, hp, false) || hh != request_.host ||
                hp != request_.port)
                return fail(400, "Host Does Not Match CONNECT Target");
        }
    } else if (limits_.reverse) {
        if (target.front() != '/') return fail(400, "Bad Request");
        request_.path = std::string(target);
        if (hosts == 1) {
            std::uint16_t p = 80;
            http::parse_authority(request_.host_header, request_.host, p, false);
            request_.port = p;
        }
    } else {
        constexpr std::string_view scheme = "http://";
        if (target.size() <= scheme.size() ||
            !http::iequals(target.substr(0, scheme.size()), scheme))
            return fail(400, "Bad Request");  // a forward proxy needs an absolute http:// URL
        const auto rest = target.substr(scheme.size());
        const auto slash = rest.find_first_of("/?");
        if (!http::parse_authority(rest.substr(0, slash), request_.host, request_.port, false))
            return fail(400, "Bad Request");
        if (slash != std::string_view::npos) {
            const auto path = rest.substr(slash);
            request_.path = path.front() == '/' ? std::string(path) : "/" + std::string(path);
        }
    }

    // Message framing. Ambiguity here is how request smuggling works, so be strict.
    const auto te = http::find(request_.headers, "Transfer-Encoding");
    const auto cl_count = http::count(request_.headers, "Content-Length");
    if (te) {
        if (cl_count || request_.http10()) return fail(400, "Bad Request");
        const auto codings = http::split_list(*te);
        if (codings.size() != 1 || codings[0] != "chunked")
            return fail(501, "Unsupported Transfer-Encoding");
        if (request_.is_connect()) return fail(400, "Bad Request");
        body_mode_ = Body::Chunked;
    } else if (cl_count) {
        if (cl_count > 1) return fail(400, "Bad Request");
        const auto value = http::parse_number(*http::find(request_.headers, "Content-Length"));
        if (!value) return fail(400, "Bad Request");
        if (*value > limits_.max_body_bytes) return fail(413, "Content Too Large");
        if (request_.is_connect() && *value != 0) return fail(400, "Bad Request");
        body_length_ = static_cast<std::size_t>(*value);
        if (body_length_) body_mode_ = Body::Length;
    }

    if (const auto expect = http::find(request_.headers, "Expect")) {
        if (!http::iequals(*expect, "100-continue")) return fail(417, "Expectation Failed");
        expect_continue_ = body_mode_ != Body::None && !request_.http10();
    }

    const auto connection = http::split_list(http::find(request_.headers, "Connection").value_or(""));
    const auto has = [&](const char* t) {
        return std::find(connection.begin(), connection.end(), t) != connection.end();
    };
    request_.keep_alive = request_.http10() ? has("keep-alive") : !has("close");
    request_.websocket = !request_.http10() && request_.method == "GET" && has("upgrade") &&
                         http::has_token(request_.headers, "Upgrade", "websocket");
    return Status::NeedMore;
}

}  // namespace proxy
