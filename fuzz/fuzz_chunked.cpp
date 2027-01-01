#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "chunked.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    proxy::http::ChunkedDecoder decoder(1 << 20, 4096);
    std::string raw, payload;
    const std::string_view all(reinterpret_cast<const char*>(data), size);
    for (std::size_t i = 0; i < all.size();) {
        std::size_t used = 0;
        const auto result = decoder.feed(all.substr(i, 7), &raw, &payload, used);
        i += used ? used : 1;
        if (result != proxy::http::ChunkedDecoder::Result::More) break;
    }
    return 0;
}
