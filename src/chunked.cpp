#include "chunked.hpp"

#include <algorithm>

#include "http_common.hpp"

namespace proxy::http {

ChunkedDecoder::Result ChunkedDecoder::feed(std::string_view data, std::string* raw,
                                            std::string* payload, std::size_t& consumed) {
    constexpr std::size_t kMaxLine = 8192;
    std::size_t i = 0;
    const auto error = [&] {
        consumed = i;
        return Result::Error;
    };
    while (i < data.size() && state_ != State::Finished) {
        if (state_ == State::Data) {
            const auto n = static_cast<std::size_t>(
                std::min<unsigned long long>(remaining_, data.size() - i));
            if (payload) payload->append(data.substr(i, n));
            if (raw) raw->append(data.substr(i, n));
            total_ += n;
            if (total_ > max_payload_) return error();
            i += n;
            remaining_ -= n;
            if (remaining_ == 0) state_ = State::DataEnd;
            continue;
        }
        const char c = data[i++];
        if (raw) raw->push_back(c);
        line_.push_back(c);
        if (line_.size() > kMaxLine) return error();
        if (state_ == State::DataEnd) {  // exactly CRLF must follow chunk data: fail on the first wrong byte
            if ((line_.size() == 1 && c != '\r') || (line_.size() == 2 && c != '\n')) return error();
        }
        if (c != '\n') continue;
        if (line_.size() < 2 || line_[line_.size() - 2] != '\r') return error();
        const std::string_view text(line_.data(), line_.size() - 2);

        switch (state_) {
            case State::Size: {
                const auto size = parse_number(trim(text.substr(0, text.find(';'))), 16);
                if (!size || *size > (1ull << 40)) return error();
                remaining_ = *size;
                state_ = *size == 0 ? State::Trailer : State::Data;
                break;
            }
            case State::DataEnd:
                if (!text.empty()) return error();
                state_ = State::Size;
                break;
            case State::Trailer:
                if (text.empty()) {
                    state_ = State::Finished;
                } else {
                    trailer_bytes_ += line_.size();
                    const auto colon = text.find(':');
                    if (trailer_bytes_ > max_trailer_ || colon == std::string_view::npos ||
                        !is_token(text.substr(0, colon)) || !valid_field_value(text.substr(colon + 1)))
                        return error();
                }
                break;
            default:
                break;
        }
        line_.clear();
    }
    consumed = i;
    return state_ == State::Finished ? Result::Done : Result::More;
}

}  // namespace proxy::http
