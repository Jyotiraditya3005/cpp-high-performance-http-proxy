#include "response_parser.hpp"

#include <algorithm>

namespace proxy {

bool ResponseParser::feed(std::string_view data, Out& out) {
    if (complete_) {
        surplus_ = surplus_ || !data.empty();
        return true;
    }
    if (head_done_) return feed_body(data, out);

    buffer_.append(data);
    while (!head_done_) {
        const auto end = buffer_.find("\r\n\r\n");
        if (end == std::string::npos) return buffer_.size() <= options_.max_head_bytes;
        if (end > options_.max_head_bytes) return false;
        const std::string head = buffer_.substr(0, end + 2);
        const bool interim = parse_head(head) && !head_done_ && status_ < 200;
        if (!interim && !head_done_) return false;
        if (interim && status_ != 101) out.interim.append(buffer_, 0, end + 4);
        buffer_.erase(0, end + 4);
    }
    std::string rest;
    rest.swap(buffer_);
    return complete_ ? (surplus_ = !rest.empty(), true) : feed_body(rest, out);
}

bool ResponseParser::parse_head(std::string_view head) {
    const auto line_end = head.find("\r\n");
    const auto line = head.substr(0, line_end);
    // HTTP/1.0 or HTTP/1.1, a space, a three digit code, then an optional reason phrase.
    if (line.size() < 12 || line.substr(0, 7) != "HTTP/1." || (line[7] != '0' && line[7] != '1') ||
        line[8] != ' ')
        return false;
    if (line.size() > 12 && line[12] != ' ') return false;
    const auto code = http::parse_number(line.substr(9, 3));
    if (!code || *code < 100 || *code > 599) return false;
    const auto reason = line.size() > 13 ? line.substr(13) : std::string_view();
    if (!std::all_of(reason.begin(), reason.end(), [](unsigned char c) {
            return c == '\t' || (c >= 32 && c != 127);
        }))
        return false;

    http::Headers headers;
    if (!http::parse_headers(head.substr(line_end + 2), headers)) return false;
    status_ = static_cast<int>(*code);

    if (status_ < 200) {
        if (status_ == 101) {
            if (!options_.upgrade_request) return false;
        } else if (++interim_count_ > 8) {
            return false;
        }
        if (status_ != 101) return true;  // interim: the caller keeps reading
    }

    http10_ = line[7] == '0';
    headers_ = std::move(headers);
    reason_ = std::string(reason);

    const auto te = http::find(headers_, "Transfer-Encoding");
    const auto cl = http::find(headers_, "Content-Length");
    if (status_ == 101) {
        framing_ = Framing::Upgrade;
    } else if (options_.head_request || status_ == 204 || status_ == 304) {
        framing_ = Framing::None;
    } else if (te) {
        const auto codings = http::split_list(*te);
        // Only a final "chunked" coding lets us find the end of the body.
        framing_ = !codings.empty() && codings.back() == "chunked" && !http10_ ? Framing::Chunked
                                                                              : Framing::Close;
    } else if (cl) {
        const auto values = http::split_list(*cl);
        if (values.empty() || !std::all_of(values.begin(), values.end(),
                                           [&](const auto& v) { return v == values.front(); }))
            return false;
        const auto length = http::parse_number(values.front());
        if (!length) return false;
        framing_ = Framing::Length;
        remaining_ = *length;
    }

    const auto connection = http::split_list(http::find(headers_, "Connection").value_or(""));
    const auto has = [&](const char* t) {
        return std::find(connection.begin(), connection.end(), t) != connection.end();
    };
    origin_keepalive_ = !http10_ && !has("close");

    head_done_ = true;
    complete_ = framing_ == Framing::None || (framing_ == Framing::Length && remaining_ == 0);
    return true;
}

bool ResponseParser::feed_body(std::string_view data, Out& out) {
    switch (framing_) {
        case Framing::Close:
        case Framing::Upgrade:
            out.wire.append(data);
            if (out.want_payload) out.payload.append(data);
            return true;
        case Framing::Length: {
            const auto n =
                static_cast<std::size_t>(std::min<unsigned long long>(remaining_, data.size()));
            out.wire.append(data.substr(0, n));
            if (out.want_payload) out.payload.append(data.substr(0, n));
            remaining_ -= n;
            complete_ = remaining_ == 0;
            surplus_ = n < data.size();
            return true;
        }
        case Framing::Chunked: {
            std::size_t used = 0;
            const auto r = chunk_.feed(data, &out.wire, out.want_payload ? &out.payload : nullptr, used);
            if (r == http::ChunkedDecoder::Result::Error) return false;
            complete_ = r == http::ChunkedDecoder::Result::Done;
            surplus_ = used < data.size();
            return true;
        }
        case Framing::None:
            surplus_ = surplus_ || !data.empty();
            return true;
    }
    return false;
}

bool ResponseParser::finish() {
    if (head_done_ && framing_ == Framing::Close) complete_ = true;
    return complete_;
}

}  // namespace proxy
