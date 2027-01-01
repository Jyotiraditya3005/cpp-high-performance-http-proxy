#pragma once
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace proxy::http {

struct Header {
    std::string name;
    std::string value;
};
using Headers = std::vector<Header>;

bool iequals(std::string_view a, std::string_view b);
std::string lower(std::string_view s);
std::string_view trim(std::string_view s);
bool is_token(std::string_view s);
bool valid_field_value(std::string_view s);
// Comma-separated list, lower-cased and trimmed.
std::vector<std::string> split_list(std::string_view value);

// One element of a header such as Cache-Control: name or name=token or name="quoted string".
struct Directive {
    std::string name;  // lower-case
    std::optional<std::string> value;
};
std::vector<Directive> parse_directives(std::string_view value);

// Strict parser for the header lines after the start line (each ends in CRLF).
bool parse_headers(std::string_view block, Headers& out);
// All values of a header joined with commas, or nullopt if absent.
std::optional<std::string> find(const Headers& headers, std::string_view name);
std::size_t count(const Headers& headers, std::string_view name);
// True if any value of `name` lists `token` (case-insensitive).
bool has_token(const Headers& headers, std::string_view name, std::string_view token);
std::optional<unsigned long long> parse_number(std::string_view s, int base = 10);

// host[:port] or [v6][:port]. Fills host (without brackets) and port when present.
bool parse_authority(std::string_view text, std::string& host, std::uint16_t& port,
                     bool port_required);

// Connection-specific headers that a proxy must not forward.
bool is_hop_by_hop(std::string_view name, const std::vector<std::string>& connection_tokens);

std::optional<std::time_t> parse_date(std::string_view text);  // IMF-fixdate only
std::string format_date(std::time_t t);

std::string_view reason_phrase(int status);
// Complete response with a short text body. `extra` is zero or more "Name: value\r\n" lines.
std::string error_response(int status, std::string_view reason, std::string_view extra = {},
                           bool close = true);

}  // namespace proxy::http
