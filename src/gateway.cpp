#include "gateway.hpp"

#include <algorithm>

#include "http_common.hpp"
#include "logger.hpp"

namespace proxy {

Gateway::Gateway(std::shared_ptr<const Config> config, Limiters& limiters, Metrics& metrics,
                 std::string via_token, const Gateway* previous)
    : config_(std::move(config)), limiters_(limiters), metrics_(metrics), via_(std::move(via_token)) {
    const auto& sec = config_->security;
    policy_.allow_private = sec.allow_private;
    for (const auto& c : sec.allow_cidrs) policy_.allow.push_back(*net::Cidr::parse(c));
    for (const auto& c : sec.deny_cidrs) policy_.deny.push_back(*net::Cidr::parse(c));
    auth_.configure(config_->users, sec.auth_cache_s);

    for (const auto& rc : config_->routes) {
        auto route = std::make_shared<Route>();
        route->name = rc.name;
        route->host_pattern = rc.host;
        route->path_prefix = rc.path_prefix;
        route->balance = rc.balance;
        route->hash_key = rc.hash_key;
        route->host_header = rc.host_header;
        route->cache_namespace = rc.cache_namespace.empty() ? rc.name : rc.cache_namespace;
        route->retries = rc.retries;
        route->budget.configure(config_->upstream.retry_ratio, config_->upstream.retry_min);
        for (const auto& bc : rc.backends) {
            std::shared_ptr<Backend> backend;
            if (previous)
                for (const auto& b : previous->backends())
                    if (b->host == bc.host && b->port == bc.port && b->weight == bc.weight) {
                        backend = b;  // same server: keep its health and breaker state
                        backend->configure(config_->upstream);
                    }
            if (!backend) backend = std::make_shared<Backend>(bc.host, bc.port, bc.weight, config_->upstream);
            route->backends.push_back(std::move(backend));
        }
        route->build();
        routes_.push_back(std::move(route));
    }
}

std::vector<std::shared_ptr<Backend>> Gateway::backends() const {
    std::vector<std::shared_ptr<Backend>> out;
    for (const auto& r : routes_)
        for (const auto& b : r->backends)
            if (std::find(out.begin(), out.end(), b) == out.end()) out.push_back(b);
    return out;
}

bool Gateway::ready() const {
    if (config_->server.mode == ProxyMode::Forward) return true;
    return std::any_of(routes_.begin(), routes_.end(), [](const auto& r) {
        return std::any_of(r->backends.begin(), r->backends.end(), [](const auto& b) { return b->usable(); });
    });
}

Decision Gateway::deny(int status, std::string reason, std::string extra) {
    Decision d;
    d.kind = Decision::Kind::Deny;
    d.status = status;
    d.reason = std::move(reason);
    d.extra_headers = std::move(extra);
    return d;
}

bool Gateway::role_allows(const RoleConfig& role, const HttpRequest& r, std::string& why) const {
    const auto any = [&](const std::vector<std::string>& list) {
        return std::any_of(list.begin(), list.end(), [&](const auto& p) { return host_matches(p, r.host); });
    };
    if (any(role.deny_hosts)) { why = "host denied for role"; return false; }
    if (!role.allow_hosts.empty() && !any(role.allow_hosts)) { why = "host not allowed for role"; return false; }
    if (!role.allow_ports.empty() && !role.allow_ports.count(r.port)) { why = "port not allowed for role"; return false; }
    if (!role.allow_methods.empty() && !role.allow_methods.count(r.method)) { why = "method not allowed for role"; return false; }
    return true;
}

BackendLease Gateway::repick(Route& route, const std::string& hash_input,
                             const std::vector<const Backend*>& tried) {
    return route.pick(hash_input, tried);
}

Decision Gateway::decide(const HttpRequest& r, RequestCtx& ctx) {
    const auto& limits = config_->limits;
    const auto& sec = config_->security;

    // Proxy loops: a request that already carries our own Via token came back to us.
    if (const auto via = http::find(r.headers, "Via"))
        if (via->find(via_) != std::string::npos) {
            log::audit("loop_detected", {{"client", ctx.client_ip}, {"request_id", ctx.request_id}});
            return deny(508, "Loop Detected");
        }

    // Abuse limits.
    if (!limiters_.rate.allow("ip:" + ctx.client_ip, limits.rate_rps_per_ip, limits.rate_burst_per_ip) ||
        !limiters_.rate.allow("global", limits.global_rps, limits.global_rps)) {
        metrics_.rate_limited.fetch_add(1, std::memory_order_relaxed);
        log::audit("rate_limited", {{"client", ctx.client_ip}, {"request_id", ctx.request_id}});
        return deny(429, "Too Many Requests", "Retry-After: 1\r\n");
    }

    Decision d;

    if (config_->server.mode == ProxyMode::Reverse) {
        if (r.is_connect()) return deny(405, "CONNECT Not Supported");
        std::shared_ptr<Route> best;
        for (const auto& route : routes_)  // longest matching prefix wins; a host match beats a wildcard
            if (route->matches(r.host, r.path) &&
                (!best || route->path_prefix.size() > best->path_prefix.size() ||
                 (route->path_prefix.size() == best->path_prefix.size() && !route->host_pattern.empty() &&
                  best->host_pattern.empty())))
                best = route;
        if (!best) return deny(404, "No Route");
        d.route = best;
        d.hash_input = best->hash_key == "uri" ? r.host + r.path : ctx.client_ip;
        best->budget.on_request();
        d.lease = best->pick(d.hash_input, {});
        if (!d.lease) return deny(503, "No Healthy Backend", "Retry-After: 1\r\n");
        d.target = {d.lease.get()->host, d.lease.get()->port, true};
        d.cache_namespace = best->cache_namespace;
        return d;
    }

    // Forward proxy.
    const auto& ports = r.is_connect() ? sec.connect_ports : sec.http_ports;
    if (!ports.count(r.port)) {
        metrics_.acl_denied.fetch_add(1, std::memory_order_relaxed);
        log::audit("port_denied", {{"client", ctx.client_ip}, {"host", r.host}, {"port", std::to_string(r.port)}});
        return deny(403, r.is_connect() ? "CONNECT Port Not Allowed" : "Port Not Allowed");
    }
    const auto matches_any = [&](const std::vector<std::string>& list) {
        return std::any_of(list.begin(), list.end(), [&](const auto& p) { return host_matches(p, r.host); });
    };
    if (matches_any(sec.deny_domains) || (!sec.allow_domains.empty() && !matches_any(sec.allow_domains))) {
        metrics_.acl_denied.fetch_add(1, std::memory_order_relaxed);
        log::audit("domain_denied", {{"client", ctx.client_ip}, {"host", r.host}});
        return deny(403, "Destination Not Allowed");
    }

    if (sec.require_auth) {
        const auto header = http::find(r.headers, "Proxy-Authorization");
        const std::string challenge = "Proxy-Authenticate: Basic realm=\"" + sec.realm + "\"\r\n";
        const auto rate = sec.auth_failures_per_min / 60.0;
        const auto fail_key = "authfail:" + ctx.client_ip;
        const auto failed = [&] {
            metrics_.auth_failures.fetch_add(1, std::memory_order_relaxed);
            log::audit("auth_failure", {{"client", ctx.client_ip}, {"request_id", ctx.request_id}});
            // Only failures count against the limit; the attacker pays, legitimate users do not.
            if (!limiters_.rate.allow(fail_key, rate, sec.auth_failures_per_min))
                return deny(429, "Too Many Authentication Failures", "Retry-After: 30\r\n");
            return deny(407, "Proxy Authentication Required", challenge);
        };
        if (!header) return deny(407, "Proxy Authentication Required", challenge);  // the normal first round trip

        AuthResult result;
        if (ctx.auth) result = *ctx.auth;
        else if (!auth_.cached(*header, result)) {
            if (!limiters_.rate.has_token(fail_key, rate, sec.auth_failures_per_min))
                return deny(429, "Too Many Authentication Failures", "Retry-After: 30\r\n");
            d.kind = Decision::Kind::NeedAuth;
            // The job runs on a worker thread and may outlive a reload, so it keeps the gateway alive.
            d.auth_job = [self = weak_from_this().lock(), this, value = *header] { return auth_.verify(value); };
            return d;
        }
        if (!result.ok) return failed();
        d.user = result.user;
        d.role = result.role;

        if (const auto role = std::find_if(config_->roles.begin(), config_->roles.end(),
                                           [&](const RoleConfig& rc) { return rc.name == result.role; });
            role != config_->roles.end()) {
            std::string why;
            if (!role_allows(*role, r, why)) {
                metrics_.acl_denied.fetch_add(1, std::memory_order_relaxed);
                log::audit("acl_denied", {{"user", d.user}, {"host", r.host}, {"reason", why}});
                return deny(403, "Not Permitted For Your Role");
            }
            if (!limiters_.rate.allow("user:" + d.user, role->rate_rps, role->rate_burst)) {
                metrics_.rate_limited.fetch_add(1, std::memory_order_relaxed);
                log::audit("rate_limited", {{"user", d.user}});
                return deny(429, "Too Many Requests", "Retry-After: 1\r\n");
            }
        }
    }
    d.target = {r.host, r.port, false};
    return d;
}

}  // namespace proxy
