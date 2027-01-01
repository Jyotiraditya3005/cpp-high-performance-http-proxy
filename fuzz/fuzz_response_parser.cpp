#include <cstddef>
#include <cstdint>
#include <string_view>

#include "response_parser.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 1) return 0;
    proxy::ResponseParser::Options o;
    o.head_request = data[0] & 1;
    o.upgrade_request = data[0] & 2;
    o.max_head_bytes = 4096;
    proxy::ResponseParser parser(o);
    proxy::ResponseParser::Out out;
    out.want_payload = data[0] & 4;
    const std::string_view all(reinterpret_cast<const char*>(data) + 1, size - 1);
    const std::size_t step = 1 + (data[0] >> 3) % 64;
    for (std::size_t i = 0; i < all.size(); i += step)
        if (!parser.feed(all.substr(i, step), out) || parser.complete()) break;
    parser.finish();
    return 0;
}
