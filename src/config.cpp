#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

#include "http_common.hpp"
#include "socket_manager.hpp"
#include "toml.hpp"

namespace proxy {
namespace {

using toml::Value;

class Reader {
public:
    Reader(Value* v, std::string path) : v_(v), path_(std::move(path)) {}

    Reader section(const std::string& key) {
        used_.insert(key);
        Value* child = v_ ? v_->get(key) : nullptr;
        if (child && child->kind != Value::Kind::Table) throw ConfigError("[" + path_ + key + "] must be a table");
        return Reader(child, path_ + key + ".");
    }

    std::vector<Reader> tables(const std::string& key) {
        used_.insert(key);
        std::vector<Reader> out;
        Value* child = v_ ? v_->get(key) : nullptr;
        if (!child) return out;
        if (child->kind != Value::Kind::Array) throw ConfigError("'" + path_ + key + "' must be [[" + key + "]] tables");
        std::size_t n = 0;
        for (auto& e : child->array)
            out.emplace_back(&e, path_ + key + "[" + std::to_string(n++) + "].");
        return out;
    }

    std::string str(const std::string& key, std::string def) {  // cppcheck-suppress passedByValue
        const Value* v = take(key);
        if (!v) return def;
        if (v->kind != Value::Kind::String) bad(key, "a string");
        return v->str;
    }

    std::int64_t integer(const std::string& key, std::int64_t def, std::int64_t lo, std::int64_t hi) {
        const Value* v = take(key);
        if (!v) return def;
        std::int64_t n = 0;
        if (v->kind == Value::Kind::Int) n = v->integer;
        else if (v->kind == Value::Kind::String && v->line < 0 && http::parse_number(v->str))  // only env values may be strings
            n = static_cast<std::int64_t>(*http::parse_number(v->str));
        else bad(key, "an integer");
        if (n < lo || n > hi)
            throw ConfigError("'" + path_ + key + "' must be between " + std::to_string(lo) + " and " + std::to_string(hi));
        return n;
    }

    double real(const std::string& key, double def, double lo, double hi) {
        const Value* v = take(key);
        if (!v) return def;
        double d = 0;
        if (v->kind == Value::Kind::Float) d = v->real;
        else if (v->kind == Value::Kind::Int) d = static_cast<double>(v->integer);
        else if (v->kind == Value::Kind::String && v->line < 0) {
            try { d = std::stod(v->str); } catch (...) { bad(key, "a number"); }
        } else bad(key, "a number");
        if (d < lo || d > hi) throw ConfigError("'" + path_ + key + "' is out of range");
        return d;
    }

    bool boolean(const std::string& key, bool def) {
        const Value* v = take(key);
        if (!v) return def;
        if (v->kind == Value::Kind::Bool) return v->boolean;
        if (v->kind == Value::Kind::String && v->line < 0 && (v->str == "true" || v->str == "false")) return v->str == "true";
        bad(key, "true or false");
        return def;
    }

    std::vector<std::string> strings(const std::string& key) {
        const Value* v = take(key);
        std::vector<std::string> out;
        if (!v) return out;
        if (v->kind == Value::Kind::String) {  // environment form: comma separated
            std::stringstream ss(v->str);
            for (std::string item; std::getline(ss, item, ',');)
            {
                item = std::string(http::trim(item));
                if (!item.empty()) out.push_back(item);
            }
            return out;
        }
        if (v->kind != Value::Kind::Array) bad(key, "a list of strings");
        for (const auto& e : v->array) {
            if (e.kind != Value::Kind::String) bad(key, "a list of strings");
            out.push_back(e.str);
        }
        return out;
    }

    std::set<std::uint16_t> ports(const std::string& key, std::set<std::uint16_t> def) {  // cppcheck-suppress passedByValue
        const Value* v = v_ ? v_->get(key) : nullptr;
        if (!v) { used_.insert(key); return def; }
        std::set<std::uint16_t> out;
        const auto add = [&](std::int64_t n) {
            if (n < 1 || n > 65535) throw ConfigError("'" + path_ + key + "' has an invalid port");
            out.insert(static_cast<std::uint16_t>(n));
        };
        used_.insert(key);
        if (v->kind == Value::Kind::Array) {
            for (const auto& e : v->array) {
                if (e.kind != Value::Kind::Int) bad(key, "a list of ports");
                add(e.integer);
            }
        } else if (v->kind == Value::Kind::String) {
            for (const auto& item : http::split_list(v->str)) {
                const auto n = http::parse_number(item);
                if (!n) bad(key, "a list of ports");
                add(static_cast<std::int64_t>(*n));
            }
        } else {
            bad(key, "a list of ports");
        }
        return out;
    }

    void finish() {
        if (!v_) return;
        for (const auto& [k, val] : v_->table)
            if (!used_.count(k)) throw ConfigError("unknown setting '" + path_ + k + "'");
    }

private:
    const Value* take(const std::string& key) {
        used_.insert(key);
        return v_ ? v_->get(key) : nullptr;
    }
    [[noreturn]] void bad(const std::string& key, const std::string& want) const {
        throw ConfigError("'" + path_ + key + "' must be " + want);
    }

    Value* v_;
    std::string path_;
    std::set<std::string> used_;
};

void apply_environment(Value& root, char** env) {
    static const std::set<std::string> sections = {"server", "limits", "timeouts", "dns", "cache",
                                                   "security", "upstream", "logging", "admin"};
    for (; env && *env; ++env) {
        const std::string entry = *env;
        if (entry.rfind("PROXY_", 0) != 0) continue;
        const auto eq = entry.find('=');
        if (eq == std::string::npos) continue;
        const auto name = http::lower(entry.substr(6, eq - 6));
        const auto us = name.find('_');
        if (us == std::string::npos || us + 1 >= name.size())
            throw ConfigError("environment variable " + entry.substr(0, eq) + " is not PROXY_<SECTION>_<KEY>");
        const auto section = name.substr(0, us);
        if (!sections.count(section))
            throw ConfigError("environment variable " + entry.substr(0, eq) + ": unknown section '" + section + "'");
        Value* table = root.get(section);
        if (!table) {
            root.table.emplace_back(section, Value{});
            table = &root.table.back().second;
        }
        Value v;
        v.kind = Value::Kind::String;
        v.line = -1;  // marks an environment value, which is allowed to be coerced to a number or bool
        v.str = entry.substr(eq + 1);
        const auto key = name.substr(us + 1);
        if (Value* existing = table->get(key)) *existing = std::move(v);
        else table->table.emplace_back(key, std::move(v));
    }
}

std::chrono::milliseconds ms(Reader& r, const char* key, Ms def) {
    return Ms(r.integer(key, def.count(), 1, 86400000));
}

}  // namespace

Config parse_config(const std::string& text, char** environment) {
    Value root;
    try {
        root = toml::parse(text);
    } catch (const toml::ParseError& e) {
        throw ConfigError(std::string("config syntax error: ") + e.what());
    }
    apply_environment(root, environment);

    Config c;
    Reader top(&root, "");
    c.version = static_cast<int>(top.integer("version", 1, 1, 1000));
    if (c.version != 1) throw ConfigError("unsupported config version " + std::to_string(c.version));

    {
        auto r = top.section("server");
        const auto mode = r.str("mode", "forward");
        if (mode == "forward") c.server.mode = ProxyMode::Forward;
        else if (mode == "reverse") c.server.mode = ProxyMode::Reverse;
        else throw ConfigError("server.mode must be 'forward' or 'reverse'");
        const auto io = r.str("io", "epoll");
        if (io == "epoll") c.server.io = IoMode::Epoll;
        else if (io == "threads") c.server.io = IoMode::Threads;
        else throw ConfigError("server.io must be 'epoll' or 'threads'");
        c.server.bind = r.str("bind", c.server.bind);
        c.server.port = static_cast<std::uint16_t>(r.integer("port", c.server.port, 0, 65535));
        c.server.reactors = static_cast<std::size_t>(r.integer("reactors", 0, 0, 256));
        c.server.cpu_affinity = r.boolean("cpu_affinity", false);
        c.server.workers = static_cast<std::size_t>(r.integer("workers", 32, 1, 4096));
        c.server.queue = static_cast<std::size_t>(r.integer("queue", 128, 1, 1000000));
        c.server.max_connections = static_cast<std::size_t>(r.integer("max_connections", 10240, 1, 1000000));
        r.finish();
    }
    {
        auto r = top.section("limits");
        auto& l = c.limits;
        l.max_header_bytes = static_cast<std::size_t>(r.integer("max_header_bytes", 16384, 256, 1 << 20));
        l.max_body_bytes = static_cast<std::size_t>(r.integer("max_body_bytes", 1 << 20, 0, 1 << 30));
        l.max_pipeline_bytes = static_cast<std::size_t>(r.integer("max_pipeline_bytes", 65536, 1024, 1 << 24));
        l.max_conns_per_ip = static_cast<std::size_t>(r.integer("max_conns_per_ip", 256, 0, 1000000));
        l.rate_rps_per_ip = r.real("rate_rps_per_ip", 0, 0, 1e9);
        l.rate_burst_per_ip = r.real("rate_burst_per_ip", 0, 0, 1e9);
        l.global_rps = r.real("global_rps", 0, 0, 1e9);
        l.memory_mb = static_cast<std::size_t>(r.integer("memory_mb", 512, 1, 1 << 20));
        r.finish();
    }
    {
        auto r = top.section("timeouts");
        auto& t = c.timeouts;
        t.dns = ms(r, "dns_ms", t.dns);
        t.connect = ms(r, "connect_ms", t.connect);
        t.header = ms(r, "header_ms", t.header);
        t.body = ms(r, "body_ms", t.body);
        t.upstream_header = ms(r, "upstream_header_ms", t.upstream_header);
        t.total = ms(r, "total_ms", t.total);
        t.idle = ms(r, "idle_ms", t.idle);
        t.tunnel_idle = ms(r, "tunnel_idle_ms", t.tunnel_idle);
        t.upstream_idle = ms(r, "upstream_idle_ms", t.upstream_idle);
        t.drain = ms(r, "drain_ms", t.drain);
        t.coalesce = ms(r, "coalesce_ms", t.coalesce);
        r.finish();
    }
    {
        auto r = top.section("dns");
        c.dns.ttl_s = static_cast<int>(r.integer("ttl_s", 30, 0, 86400));
        c.dns.negative_ttl_s = static_cast<int>(r.integer("negative_ttl_s", 5, 0, 3600));
        c.dns.threads = static_cast<std::size_t>(r.integer("threads", 4, 1, 64));
        r.finish();
    }
    {
        auto r = top.section("cache");
        c.cache.enabled = r.boolean("enabled", true);
        c.cache.size_mb = static_cast<std::size_t>(r.integer("size_mb", 64, 1, 1 << 20));
        c.cache.max_object_kb = static_cast<std::size_t>(r.integer("max_object_kb", 2048, 1, 1 << 20));
        c.cache.shards = static_cast<std::size_t>(r.integer("shards", 16, 1, 1024));
        c.cache.stale_retention_s = static_cast<int>(r.integer("stale_retention_s", 60, 0, 86400));
        c.cache.coalesce = r.boolean("coalesce", true);
        r.finish();
    }
    {
        auto r = top.section("security");
        auto& s = c.security;
        s.allow_private = r.boolean("allow_private", false);
        s.connect_ports = r.ports("connect_ports", {443});
        s.http_ports = r.ports("http_ports", {80});
        s.allow_domains = r.strings("allow_domains");
        s.deny_domains = r.strings("deny_domains");
        s.allow_cidrs = r.strings("allow_cidrs");
        s.deny_cidrs = r.strings("deny_cidrs");
        s.require_auth = r.boolean("require_auth", false);
        s.realm = r.str("realm", "proxy");
        s.auth_cache_s = static_cast<int>(r.integer("auth_cache_s", 60, 0, 3600));
        s.auth_failures_per_min = static_cast<int>(r.integer("auth_failures_per_min", 10, 1, 100000));
        s.allow_unauthenticated_bind = r.boolean("allow_unauthenticated_bind", false);
        r.finish();
    }
    {
        auto r = top.section("upstream");
        auto& u = c.upstream;
        u.health_interval_ms = static_cast<int>(r.integer("health_interval_ms", 2000, 50, 3600000));
        u.health_timeout_ms = static_cast<int>(r.integer("health_timeout_ms", 1000, 10, 60000));
        u.health_path = r.str("health_path", "");
        u.fail_threshold = static_cast<int>(r.integer("fail_threshold", 3, 1, 1000));
        u.pass_threshold = static_cast<int>(r.integer("pass_threshold", 2, 1, 1000));
        u.cb_failures = static_cast<int>(r.integer("cb_failures", 5, 1, 100000));
        u.cb_cooldown_ms = static_cast<int>(r.integer("cb_cooldown_ms", 10000, 10, 3600000));
        u.retry_ratio = r.real("retry_ratio", 0.2, 0, 10);
        u.retry_min = static_cast<int>(r.integer("retry_min", 10, 0, 100000));
        u.backoff_base_ms = static_cast<int>(r.integer("backoff_base_ms", 25, 1, 60000));
        u.backoff_max_ms = static_cast<int>(r.integer("backoff_max_ms", 1000, 1, 600000));
        u.pool_idle_per_host = static_cast<std::size_t>(r.integer("pool_idle_per_host", 32, 0, 100000));
        r.finish();
    }
    {
        auto r = top.section("logging");
        const auto format = r.str("format", "text");
        if (format != "text" && format != "json") throw ConfigError("logging.format must be 'text' or 'json'");
        c.logging.json = format == "json";
        c.logging.access = r.boolean("access", false);
        c.logging.level = r.str("level", "info");
        r.finish();
    }
    {
        auto r = top.section("admin");
        c.admin.enabled = r.boolean("enabled", true);
        c.admin.bind = r.str("bind", c.admin.bind);
        c.admin.port = static_cast<std::uint16_t>(r.integer("port", 9090, 0, 65535));
        r.finish();
    }
    for (auto& r : top.tables("role")) {
        RoleConfig role;
        role.name = r.str("name", "");
        role.allow_hosts = r.strings("allow_hosts");
        role.deny_hosts = r.strings("deny_hosts");
        role.allow_ports = r.ports("allow_ports", {});
        for (auto m : r.strings("allow_methods")) {
            std::transform(m.begin(), m.end(), m.begin(), [](unsigned char ch) { return std::toupper(ch); });
            role.allow_methods.insert(m);
        }
        role.rate_rps = r.real("rate_rps", 0, 0, 1e9);
        role.rate_burst = r.real("rate_burst", 0, 0, 1e9);
        r.finish();
        c.roles.push_back(std::move(role));
    }
    for (auto& r : top.tables("user")) {
        UserConfig u;
        u.name = r.str("name", "");
        u.password_hash = r.str("password_hash", "");
        u.role = r.str("role", "");
        r.finish();
        c.users.push_back(std::move(u));
    }
    for (auto& r : top.tables("route")) {
        RouteConfig route;
        route.name = r.str("name", "");
        route.host = http::lower(r.str("host", ""));
        route.path_prefix = r.str("path_prefix", "/");
        route.balance = r.str("balance", "round_robin");
        route.hash_key = r.str("hash_key", "client_ip");
        route.host_header = r.str("host_header", "preserve");
        route.cache_namespace = r.str("cache_namespace", "");
        route.retries = static_cast<int>(r.integer("retries", 1, 0, 10));
        for (const auto& text : r.strings("backends")) {
            BackendConfig b;
            std::string authority = text;
            if (const auto at = text.rfind('@'); at != std::string::npos) {
                authority = text.substr(0, at);
                const auto w = http::parse_number(text.substr(at + 1));
                if (!w || *w < 1 || *w > 1000) throw ConfigError("invalid backend weight in '" + text + "'");
                b.weight = static_cast<int>(*w);
            }
            if (!http::parse_authority(authority, b.host, b.port, true))
                throw ConfigError("invalid backend '" + text + "' (expected host:port[@weight])");
            route.backends.push_back(std::move(b));
        }
        r.finish();
        c.routes.push_back(std::move(route));
    }
    top.finish();
    validate(c);
    return c;
}

Config load_config_file(const std::string& path, char** environment) {
    std::ifstream in(path);
    if (!in) throw ConfigError("cannot read config file " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_config(ss.str(), environment);
}

namespace {
bool valid_pattern(const std::string& p) {
    const std::string_view body = p.rfind("*.", 0) == 0 ? std::string_view(p).substr(2) : std::string_view(p);
    return !body.empty() && std::all_of(body.begin(), body.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == ':' || c == '[' || c == ']';
    });
}
}  // namespace

void validate(const Config& c) {
    for (const auto* list : {&c.security.allow_domains, &c.security.deny_domains})
        for (const auto& d : *list)
            if (!valid_pattern(d)) throw ConfigError("invalid domain pattern '" + d + "'");
    for (const auto* list : {&c.security.allow_cidrs, &c.security.deny_cidrs})
        for (const auto& cidr : *list)
            if (!net::Cidr::parse(cidr)) throw ConfigError("invalid CIDR '" + cidr + "'");

    std::set<std::string> role_names;
    for (const auto& r : c.roles) {
        if (r.name.empty() || !role_names.insert(r.name).second)
            throw ConfigError("roles need unique, non-empty names");
        for (const auto* list : {&r.allow_hosts, &r.deny_hosts})
            for (const auto& d : *list)
                if (!valid_pattern(d)) throw ConfigError("role " + r.name + ": invalid host pattern '" + d + "'");
    }
    std::set<std::string> user_names;
    for (const auto& u : c.users) {
        if (u.name.empty() || u.name.find(':') != std::string::npos || !user_names.insert(u.name).second)
            throw ConfigError("users need unique names without ':'");
        if (u.password_hash.rfind("pbkdf2-sha256$", 0) != 0)
            throw ConfigError("user " + u.name + ": password_hash must come from 'http_proxy --hash-password'");
        if (!u.role.empty() && !role_names.count(u.role))
            throw ConfigError("user " + u.name + " references unknown role '" + u.role + "'");
    }
    if (c.security.require_auth && c.users.empty())
        throw ConfigError("security.require_auth needs at least one [[user]]");

    static const std::set<std::string> balances = {"round_robin", "weighted_round_robin", "least_connections",
                                                   "consistent_hash", "least_response_time"};
    std::set<std::string> route_names;
    for (const auto& r : c.routes) {
        if (r.name.empty() || !route_names.insert(r.name).second)
            throw ConfigError("routes need unique, non-empty names");
        if (!balances.count(r.balance)) throw ConfigError("route " + r.name + ": unknown balance '" + r.balance + "'");
        if (r.hash_key != "client_ip" && r.hash_key != "uri")
            throw ConfigError("route " + r.name + ": hash_key must be 'client_ip' or 'uri'");
        if (r.host_header != "preserve" && r.host_header != "backend")
            throw ConfigError("route " + r.name + ": host_header must be 'preserve' or 'backend'");
        if (r.path_prefix.empty() || r.path_prefix.front() != '/')
            throw ConfigError("route " + r.name + ": path_prefix must start with '/'");
        if (!r.host.empty() && !valid_pattern(r.host))
            throw ConfigError("route " + r.name + ": invalid host pattern");
        if (r.backends.empty()) throw ConfigError("route " + r.name + " needs at least one backend");
    }
    if (c.server.mode == ProxyMode::Reverse && c.routes.empty())
        throw ConfigError("reverse mode needs at least one [[route]]");
    if (c.server.mode == ProxyMode::Forward && !c.routes.empty())
        throw ConfigError("[[route]] is only used with server.mode = \"reverse\"");
    if (c.upstream.backoff_max_ms < c.upstream.backoff_base_ms)
        throw ConfigError("upstream.backoff_max_ms must not be below backoff_base_ms");
    const bool loopback = c.server.bind.rfind("127.", 0) == 0;
    if (!loopback && !c.security.require_auth && !c.security.allow_unauthenticated_bind &&
        c.server.mode == ProxyMode::Forward)
        throw ConfigError("refusing to run an unauthenticated forward proxy on '" + c.server.bind +
                          "': set security.require_auth, bind to 127.0.0.1, or (only if the port is "
                          "otherwise restricted) security.allow_unauthenticated_bind = true");
}

}  // namespace proxy
