#include "http_common.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace proxy::http {

bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
               return std::tolower(x) == std::tolower(y);
           });
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool is_token(std::string_view s) {
    constexpr std::string_view extra = "!#$%&'*+-.^_`|~";
    return !s.empty() && std::all_of(s.begin(), s.end(), [&](unsigned char c) {
        return std::isalnum(c) || extra.find(static_cast<char>(c)) != std::string_view::npos;
    });
}

bool valid_field_value(std::string_view s) {
    return std::all_of(s.begin(), s.end(),
                       [](unsigned char c) { return (c >= 32 && c != 127) || c == '\t'; });
}

std::vector<std::string> split_list(std::string_view value) {
    std::vector<std::string> out;
    while (!value.empty()) {
        const auto comma = value.find(',');
        const auto item = trim(value.substr(0, comma));
        if (!item.empty()) out.push_back(lower(item));
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1);
    }
    return out;
}

std::vector<Directive> parse_directives(std::string_view value) {
    std::vector<Directive> out;
    std::size_t i = 0;
    while (i < value.size()) {
        // Find the end of this element: a comma that is not inside a quoted string.
        std::size_t j = i;
        bool quoted = false;
        for (; j < value.size(); ++j) {
            if (quoted && value[j] == '\\' && j + 1 < value.size()) ++j;
            else if (value[j] == '"') quoted = !quoted;
            else if (value[j] == ',' && !quoted) break;
        }
        const auto piece = trim(value.substr(i, j - i));
        i = j + 1;
        if (piece.empty()) continue;

        Directive d;
        const auto eq = piece.find('=');
        d.name = lower(trim(piece.substr(0, eq)));
        if (!is_token(d.name)) continue;
        if (eq != std::string_view::npos) {
            auto v = trim(piece.substr(eq + 1));
            if (!v.empty() && v.front() == '"') {
                std::string unq;
                bool closed = false;
                for (std::size_t k = 1; k < v.size(); ++k) {
                    if (v[k] == '\\' && k + 1 < v.size()) unq += v[++k];
                    else if (v[k] == '"') { closed = true; break; }
                    else unq += v[k];
                }
                if (!closed) continue;  // malformed quoted string: ignore the directive
                d.value = std::move(unq);
            } else {
                d.value = std::string(v);
            }
        }
        out.push_back(std::move(d));
    }
    return out;
}

bool parse_headers(std::string_view block, Headers& out) {
    while (!block.empty()) {
        const auto end = block.find("\r\n");
        if (end == std::string_view::npos) return false;
        const auto line = block.substr(0, end);
        block.remove_prefix(end + 2);

        const auto colon = line.find(':');
        if (colon == std::string_view::npos) return false;
        const auto name = line.substr(0, colon);
        const auto value = trim(line.substr(colon + 1));
        // is_token also rejects "Name :" and obsolete line folding.
        if (!is_token(name) || !valid_field_value(value)) return false;
        out.push_back({std::string(name), std::string(value)});
        if (out.size() > 100) return false;
    }
    return true;
}

std::optional<std::string> find(const Headers& headers, std::string_view name) {
    std::optional<std::string> result;
    for (const auto& h : headers) {
        if (!iequals(h.name, name)) continue;
        if (result) *result += "," + h.value;
        else result = h.value;
    }
    return result;
}

std::size_t count(const Headers& headers, std::string_view name) {
    return static_cast<std::size_t>(std::count_if(
        headers.begin(), headers.end(), [&](const Header& h) { return iequals(h.name, name); }));
}

bool has_token(const Headers& headers, std::string_view name, std::string_view token) {
    const auto v = find(headers, name);
    if (!v) return false;
    const auto list = split_list(*v);
    return std::find(list.begin(), list.end(), lower(token)) != list.end();
}

std::optional<unsigned long long> parse_number(std::string_view s, int base) {
    unsigned long long value = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value, base);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return value;
}

bool parse_authority(std::string_view text, std::string& host, std::uint16_t& port,
                     bool port_required) {
    if (text.empty()) return false;
    std::string_view port_text;
    if (text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos) return false;
        host = text.substr(1, close - 1);
        const auto rest = text.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return false;
            port_text = rest.substr(1);
            if (port_text.empty()) return false;
        }
        if (host.find(':') == std::string::npos) return false;
        if (!std::all_of(host.begin(), host.end(), [](unsigned char c) {
                return std::isxdigit(c) || c == ':' || c == '.';
            }))
            return false;
    } else {
        const auto colon = text.find(':');
        host = text.substr(0, colon);
        if (colon != std::string_view::npos) {
            port_text = text.substr(colon + 1);
            if (port_text.empty()) return false;
        }
        if (!std::all_of(host.begin(), host.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '-' || c == '.' || c == '_';
            }))
            return false;
    }
    if (host.empty() || host.size() > 253) return false;
    host = lower(host);
    if (port_text.empty()) return !port_required;
    const auto value = parse_number(port_text);
    if (!value || *value == 0 || *value > 65535) return false;
    port = static_cast<std::uint16_t>(*value);
    return true;
}

bool is_hop_by_hop(std::string_view name, const std::vector<std::string>& connection_tokens) {
    for (std::string_view h : {"connection", "proxy-connection", "keep-alive", "proxy-authorization",
                               "proxy-authenticate", "te", "trailer", "upgrade"})
        if (iequals(name, h)) return true;
    return std::any_of(connection_tokens.begin(), connection_tokens.end(), [&](const auto& token) {
        // Never let "Connection:" strip the headers that frame the message.
        return iequals(name, token) && token != "content-length" && token != "transfer-encoding" &&
               token != "host";
    });
}

std::optional<std::time_t> parse_date(std::string_view text) {
    const std::string s(text);
    std::tm tm{};
    const char* end = strptime(s.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    if (!end || *end != '\0') return std::nullopt;
    const auto t = timegm(&tm);
    return t == static_cast<std::time_t>(-1) ? std::nullopt : std::optional<std::time_t>(t);
}

std::string format_date(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[64];
    const auto n = strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return std::string(buf, n);
}

std::string_view reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 407: return "Proxy Authentication Required";
        case 408: return "Request Timeout";
        case 413: return "Content Too Large";
        case 417: return "Expectation Failed";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        case 505: return "HTTP Version Not Supported";
        case 508: return "Loop Detected";
        default: return "Error";
    }
}

std::string error_response(int status, std::string_view reason, std::string_view extra, bool close) {
    const std::string body = std::to_string(status) + " " + std::string(reason) + "\n";
    std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) +
                      "\r\nContent-Type: text/plain\r\nContent-Length: " +
                      std::to_string(body.size()) + "\r\n";
    out += extra;
    if (close) out += "Connection: close\r\n";
    return out + "\r\n" + body;
}

}  // namespace proxy::http
