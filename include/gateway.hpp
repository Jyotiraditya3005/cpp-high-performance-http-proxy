#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "auth.hpp"
#include "config.hpp"
#include "limiter.hpp"
#include "metrics.hpp"
#include "request_parser.hpp"
#include "socket_manager.hpp"
#include "upstream.hpp"

namespace proxy {

// Per-request facts the connection layer supplies to the policy engine.
struct RequestCtx {
    std::string client_ip;
    std::string request_id;
    std::optional<AuthResult> auth;  // set once an authentication job has finished
    bool no_coalesce = false;        // do not wait on another fetch of the same URL
};

// What to connect to.
struct Target {
    std::string host;
    std::uint16_t port = 80;
    bool trusted = false;  // configured backend: the destination policy does not apply
};

// The outcome of the policy checks for one request.
struct Decision {
    enum class Kind { Allow, Deny, NeedAuth } kind = Kind::Allow;
    int status = 0;             // Deny
    std::string reason;         // Deny
    std::string extra_headers;  // Deny: e.g. Proxy-Authenticate
    std::function<AuthResult()> auth_job;  // NeedAuth: run off the event loop, then decide() again
    std::string user, role;
    Target target;
    std::shared_ptr<Route> route;  // reverse proxy
    BackendLease lease;            // reverse proxy: claimed backend
    std::string hash_input;        // reverse proxy: key for consistent hashing
    std::string cache_namespace;
};

// Shared limiters that outlive configuration reloads.
struct Limiters {
    RateLimiter rate;
    ConnLimiter connections;
};

// Immutable policy built from one configuration snapshot: destination rules, users and
// roles, routes and their backends. Reloading builds a new Gateway; backends that are
// unchanged are carried over so their health and breaker state survive.
class Gateway : public std::enable_shared_from_this<Gateway> {
public:
    Gateway(std::shared_ptr<const Config> config, Limiters& limiters, Metrics& metrics,
            std::string via_token, const Gateway* previous = nullptr);

    Decision decide(const HttpRequest& request, RequestCtx& ctx);
    // Reverse proxy: choose another backend for a retry.
    BackendLease repick(Route& route, const std::string& hash_input,
                        const std::vector<const Backend*>& tried);

    const Config& config() const { return *config_; }
    std::shared_ptr<const Config> config_ptr() const { return config_; }
    const net::AddressPolicy& address_policy() const { return policy_; }
    const std::string& via_token() const { return via_; }
    std::vector<std::shared_ptr<Backend>> backends() const;
    const std::vector<std::shared_ptr<Route>>& routes() const { return routes_; }
    bool ready() const;  // forward mode, or at least one route with a usable backend

private:
    Decision deny(int status, std::string reason, std::string extra = {});
    bool role_allows(const RoleConfig& role, const HttpRequest& r, std::string& why) const;

    std::shared_ptr<const Config> config_;
    Limiters& limiters_;
    Metrics& metrics_;
    std::string via_;
    net::AddressPolicy policy_;
    Authenticator auth_;
    std::vector<std::shared_ptr<Route>> routes_;
};

}  // namespace proxy
