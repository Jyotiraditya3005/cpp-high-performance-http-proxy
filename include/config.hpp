#pragma once
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace proxy {

struct ConfigError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class ProxyMode { Forward, Reverse };
enum class IoMode { Epoll, Threads };
using Ms = std::chrono::milliseconds;

struct ServerConfig {
    ProxyMode mode = ProxyMode::Forward;
    IoMode io = IoMode::Epoll;
    std::string bind = "127.0.0.1";
    std::uint16_t port = 8080;
    std::size_t reactors = 0;  // epoll event loops; 0 = one per hardware thread
    bool cpu_affinity = false;
    std::size_t workers = 32;  // thread-pool mode
    std::size_t queue = 128;   // thread-pool mode: accepted connections waiting for a worker
    std::size_t max_connections = 10240;
};

struct LimitsConfig {
    std::size_t max_header_bytes = 16 * 1024;
    std::size_t max_body_bytes = 1024 * 1024;
    std::size_t max_pipeline_bytes = 64 * 1024;  // unread pipelined input kept per connection
    std::size_t max_conns_per_ip = 256;          // 0 = unlimited
    double rate_rps_per_ip = 0;                  // 0 = unlimited
    double rate_burst_per_ip = 0;
    double global_rps = 0;
    std::size_t memory_mb = 512;  // budget for buffered bytes
};

struct TimeoutsConfig {
    Ms dns{5000}, connect{5000}, header{10000}, body{30000}, upstream_header{30000},
        total{300000}, idle{60000}, tunnel_idle{300000}, upstream_idle{30000}, drain{10000},
        coalesce{5000};
};

struct DnsConfig {
    int ttl_s = 30;
    int negative_ttl_s = 5;
    std::size_t threads = 4;
};

struct CacheConfig {
    bool enabled = true;
    std::size_t size_mb = 64;
    std::size_t max_object_kb = 2048;
    std::size_t shards = 16;
    int stale_retention_s = 60;
    bool coalesce = true;
};

struct SecurityConfig {
    bool allow_private = false;  // allow loopback/private destinations (testing only)
    std::set<std::uint16_t> connect_ports{443};
    std::set<std::uint16_t> http_ports{80};
    std::vector<std::string> allow_domains, deny_domains;
    std::vector<std::string> allow_cidrs, deny_cidrs;
    bool require_auth = false;
    std::string realm = "proxy";
    int auth_cache_s = 60;
    int auth_failures_per_min = 10;  // per client address
    bool allow_unauthenticated_bind = false;  // explicit opt-in for an open forward proxy
};

struct RoleConfig {
    std::string name;
    std::vector<std::string> allow_hosts, deny_hosts;
    std::set<std::uint16_t> allow_ports;      // empty = any allowed by the global policy
    std::set<std::string> allow_methods;      // empty = any
    double rate_rps = 0, rate_burst = 0;      // per user; 0 = unlimited
};

struct UserConfig {
    std::string name, password_hash, role;
};

struct BackendConfig {
    std::string host;
    std::uint16_t port = 80;
    int weight = 1;
};

struct RouteConfig {
    std::string name, host, path_prefix = "/";
    std::string balance = "round_robin";  // round_robin weighted_round_robin least_connections
                                          // consistent_hash least_response_time
    std::string hash_key = "client_ip";   // consistent_hash: client_ip | uri
    std::string host_header = "preserve"; // preserve | backend
    std::string cache_namespace;          // defaults to the route name
    int retries = 1;
    std::vector<BackendConfig> backends;
};

struct UpstreamConfig {
    int health_interval_ms = 2000;
    int health_timeout_ms = 1000;
    std::string health_path;  // empty = TCP connect check only
    int fail_threshold = 3, pass_threshold = 2;
    int cb_failures = 5, cb_cooldown_ms = 10000;
    double retry_ratio = 0.2;  // retries allowed per request, on average
    int retry_min = 10;        // retries always allowed at start-up
    int backoff_base_ms = 25, backoff_max_ms = 1000;
    std::size_t pool_idle_per_host = 32;
};

struct LoggingConfig {
    bool json = false;
    bool access = false;
    std::string level = "info";
};

struct AdminConfig {
    bool enabled = true;
    std::string bind = "127.0.0.1";
    std::uint16_t port = 9090;
};

struct Config {
    int version = 1;
    ServerConfig server;
    LimitsConfig limits;
    TimeoutsConfig timeouts;
    DnsConfig dns;
    CacheConfig cache;
    SecurityConfig security;
    UpstreamConfig upstream;
    LoggingConfig logging;
    AdminConfig admin;
    std::vector<RoleConfig> roles;
    std::vector<UserConfig> users;
    std::vector<RouteConfig> routes;
};

// Parses TOML, applies PROXY_<SECTION>_<KEY> environment overrides, and validates.
// Unknown keys are rejected so typos do not silently change behaviour.
Config parse_config(const std::string& toml_text, char** environment = nullptr);
Config load_config_file(const std::string& path, char** environment = nullptr);
void validate(const Config& config);  // throws ConfigError

}  // namespace proxy
