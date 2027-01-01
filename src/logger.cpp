#include "logger.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>

#include "util.hpp"

namespace proxy::log {
namespace {
std::mutex g_mutex;
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_access{false};
std::atomic<Format> g_format{Format::Text};
std::atomic<Level> g_level{Level::Info};

const char* name_of(Level l) {
    switch (l) {
        case Level::Debug: return "debug";
        case Level::Info: return "info";
        case Level::Warn: return "warn";
        case Level::Error: return "error";
    }
    return "info";
}

// Strip control characters so a client cannot forge log lines.
std::string clean(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out += (c < 32 || c == 127) ? '?' : static_cast<char>(c);
    return out;
}

std::string timestamp(bool iso) {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t = system_clock::to_time_t(now);
    std::tm tm{};
    if (iso) gmtime_r(&t, &tm);
    else localtime_r(&t, &tm);
    std::ostringstream os;
    if (iso) {
        const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
        os << std::put_time(&tm, "%FT%T") << '.' << std::setw(3) << std::setfill('0') << ms << 'Z';
    } else {
        os << std::put_time(&tm, "%F %T");
    }
    return os.str();
}

void emit(const char* level, std::string_view message, const Fields& fields, bool audit) {
    std::string line;
    if (g_format == Format::Json) {
        line = "{\"ts\":\"" + timestamp(true) + "\",\"level\":\"" + level + "\"";
        if (audit) line += ",\"audit\":true";
        line += ",\"msg\":\"" + util::json_escape(message) + "\"";
        for (const auto& [k, v] : fields) line += ",\"" + util::json_escape(k) + "\":\"" + util::json_escape(v) + "\"";
        line += "}\n";
    } else {
        std::string up = level;
        for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        line = timestamp(false) + " [" + up + "] " + (audit ? "audit " : "") + clean(message);
        for (const auto& [k, v] : fields) {
            const auto value = clean(v);
            const bool quote = value.empty() || value.find_first_of(" \"=") != std::string::npos;
            line += " " + clean(k) + "=" + (quote ? "\"" + value + "\"" : value);
        }
        line += '\n';
    }
    std::lock_guard lock(g_mutex);
    std::clog << line;
}

}  // namespace

void configure(Format format, Level min_level, bool access_enabled) {
    g_format = format;
    g_level = min_level;
    g_access = access_enabled;
}

Level parse_level(std::string_view n) {
    if (n == "debug") return Level::Debug;
    if (n == "warn") return Level::Warn;
    if (n == "error") return Level::Error;
    return Level::Info;
}

void set_enabled(bool enabled) { g_enabled = enabled; }
bool access_enabled() { return g_enabled && g_access; }

void write(Level level, std::string_view message, const Fields& fields) {
    if (!g_enabled || level < g_level) return;
    emit(name_of(level), message, fields, false);
}

void access(const Fields& fields) {
    if (!access_enabled()) return;
    emit("info", "request", fields, false);
}

void audit(std::string_view event, const Fields& fields) {
    if (!g_enabled) return;
    Fields all{{"event", std::string(event)}};
    all.insert(all.end(), fields.begin(), fields.end());
    emit("warn", "security", all, true);
}

}  // namespace proxy::log
