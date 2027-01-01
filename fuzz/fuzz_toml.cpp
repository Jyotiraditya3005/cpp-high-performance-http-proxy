// The configuration parser takes operator-supplied text; it must reject, never crash.
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>

#include "config.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    try {
        proxy::parse_config(std::string(reinterpret_cast<const char*>(data), size));
    } catch (const std::exception&) {
    }
    return 0;
}
