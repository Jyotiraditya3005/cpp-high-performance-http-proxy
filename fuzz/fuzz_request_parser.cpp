// libFuzzer: the request parser must never crash, hang or read out of bounds, whatever the
// bytes and however they are split across recv() calls.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "request_parser.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 1) return 0;
    const std::string_view all(reinterpret_cast<const char*>(data) + 1, size - 1);
    const bool reverse = data[0] & 1;
    const std::size_t step = 1 + (data[0] >> 1) % 64;  // feed in irregular pieces
    proxy::RequestParser parser(proxy::ParserLimits{4096, 8192, reverse});
    for (std::size_t i = 0; i < all.size(); i += step) {
        const auto status = parser.feed(all.substr(i, step));
        if (status != proxy::RequestParser::Status::NeedMore) break;
    }
    return 0;
}
