#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace proxy::util {

std::uint64_t random_u64();
std::string random_hex(std::size_t bytes);
std::string random_bytes(std::size_t n);  // cryptographically secure
std::string base64_encode(std::string_view data);
std::optional<std::string> base64_decode(std::string_view text);
std::string sha256(std::string_view data);  // 32 raw bytes
bool constant_time_equal(std::string_view a, std::string_view b);
std::uint64_t fnv1a(std::string_view data);
std::string json_escape(std::string_view text);

}  // namespace proxy::util
