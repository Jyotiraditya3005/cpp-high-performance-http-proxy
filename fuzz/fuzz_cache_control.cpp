#include <cstddef>
#include <cstdint>
#include <string>

#include "cache_manager.hpp"
#include "http_common.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string text(reinterpret_cast<const char*>(data), size);
    proxy::http::Headers headers;
    if (!proxy::http::parse_headers(text, headers)) return 0;
    (void)proxy::CacheControl::parse(headers);
    const auto now = std::chrono::system_clock::now();
    (void)proxy::build_stored(200, "HTTP/1.1 200 OK", headers, "body", {}, {now, now});
    (void)proxy::http::parse_date(text);
    return 0;
}
