#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace proxy::log {

enum class Level { Debug, Info, Warn, Error };
enum class Format { Text, Json };
using Fields = std::vector<std::pair<std::string, std::string>>;

void configure(Format format, Level min_level, bool access_enabled);
Level parse_level(std::string_view name);
void set_enabled(bool enabled);  // master switch, used by tests and --quiet
bool access_enabled();

void write(Level level, std::string_view message, const Fields& fields = {});
inline void debug(std::string_view m, const Fields& f = {}) { write(Level::Debug, m, f); }
inline void info(std::string_view m, const Fields& f = {}) { write(Level::Info, m, f); }
inline void warn(std::string_view m, const Fields& f = {}) { write(Level::Warn, m, f); }
inline void error(std::string_view m, const Fields& f = {}) { write(Level::Error, m, f); }

// One line per finished request. Never include credentials, cookies or query strings.
void access(const Fields& fields);
// Security-relevant decisions (auth failures, denied destinations, rate limits).
void audit(std::string_view event, const Fields& fields);

}  // namespace proxy::log
