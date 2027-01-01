#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace proxy::http {

// Incremental decoder for Transfer-Encoding: chunked. Works for requests (payload only)
// and responses (raw framing is also passed through).
class ChunkedDecoder {
public:
    enum class Result { More, Done, Error };

    explicit ChunkedDecoder(std::size_t max_payload = static_cast<std::size_t>(-1),
                            std::size_t max_trailer = 8192)
        : max_payload_(max_payload), max_trailer_(max_trailer) {}

    // Consumes a prefix of `data` (reported in `consumed`). Bytes are appended to `raw` with
    // their framing and to `payload` decoded; either pointer may be null.
    Result feed(std::string_view data, std::string* raw, std::string* payload,
                std::size_t& consumed);
    std::size_t payload_size() const { return total_; }

private:
    enum class State { Size, Data, DataEnd, Trailer, Finished };

    State state_ = State::Size;
    std::size_t max_payload_;
    std::size_t max_trailer_;
    std::size_t total_ = 0;
    std::size_t trailer_bytes_ = 0;
    unsigned long long remaining_ = 0;
    std::string line_;
};

}  // namespace proxy::http
