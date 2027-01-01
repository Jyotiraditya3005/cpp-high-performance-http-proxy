#include "http_forwarder.hpp"

#include <algorithm>

namespace proxy {

std::string connection_line(bool keep_alive, bool http10) {
    if (!keep_alive) return "Connection: close\r\n";
    return http10 ? "Connection: keep-alive\r\n" : "";
}

std::string cache_key_for(const std::string& ns, const std::string& host, std::uint16_t port,
                          const std::string& path) {
    return ns + "|" + host + ":" + std::to_string(port) + path;
}

std::string build_upstream_request(const HttpRequest& r, const UpstreamRequestInfo& info) {
    std::string out = r.method + " " + r.path + " HTTP/1.1\r\n";
    out += "Host: " + (info.reverse ? (info.host_header.empty() ? r.host_header : info.host_header)
                                    : r.authority()) + "\r\n";
    const auto connection = http::split_list(http::find(r.headers, "Connection").value_or(""));
    for (const auto& h : r.headers) {
        if (http::iequals(h.name, "Host") || http::iequals(h.name, "Expect") ||
            http::iequals(h.name, "Content-Length") || http::iequals(h.name, "Transfer-Encoding") ||
            http::iequals(h.name, "X-Request-ID") || http::is_hop_by_hop(h.name, connection))
            continue;
        if (info.reverse && http::iequals(h.name, "X-Forwarded-For")) continue;  // rebuilt below
        out += h.name + ": " + h.value + "\r\n";
    }
    if (r.websocket) out += "Connection: Upgrade\r\nUpgrade: websocket\r\n";
    else if (!info.keep_alive) out += "Connection: close\r\n";
    if (info.reverse) {
        const auto prior = http::find(r.headers, "X-Forwarded-For");
        out += "X-Forwarded-For: " + (prior ? *prior + ", " : std::string()) + info.client_ip + "\r\n";
        out += "X-Forwarded-Proto: http\r\n";
    }
    out += "Via: 1.1 " + info.via + "\r\nX-Request-ID: " + info.request_id + "\r\n";
    if (info.revalidate) {
        if (!info.revalidate->etag.empty()) out += "If-None-Match: " + info.revalidate->etag + "\r\n";
        if (!info.revalidate->last_modified.empty())
            out += "If-Modified-Since: " + info.revalidate->last_modified + "\r\n";
    }
    if (!r.body.empty() || r.method == "POST" || r.method == "PUT" || r.method == "PATCH")
        out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    return out + "\r\n" + r.body;
}

// ---------------------------------------------------------------- planning

Plan make_plan(Shared& sh, Gateway& gw, const HttpRequest& r, RequestCtx& ctx) {
    Plan plan;
    const bool keep = r.keep_alive && !sh.draining.load();
    const std::string rid = "X-Request-ID: " + ctx.request_id + "\r\n";
    const auto reply = [&](int status, std::string_view reason, const std::string& extra) {
        plan.kind = Plan::Kind::Reply;
        plan.status = status;
        plan.keep_alive = keep;
        plan.reply = http::error_response(status, reason, extra + rid + connection_line(keep, r.http10()), false);
    };

    auto d = gw.decide(r, ctx);
    if (d.kind == Decision::Kind::Deny) {
        reply(d.status, d.reason, d.extra_headers);
        return plan;
    }
    if (d.kind == Decision::Kind::NeedAuth) {
        plan.kind = Plan::Kind::NeedAuth;
        plan.auth_job = std::move(d.auth_job);
        return plan;
    }
    plan.decision = std::move(d);
    if (r.is_connect()) {
        plan.kind = Plan::Kind::Tunnel;
        return plan;
    }
    plan.kind = Plan::Kind::Forward;

    const auto& cfg = gw.config();
    if (!cfg.cache.enabled) return plan;
    const std::string key = cache_key_for(plan.decision.cache_namespace, r.host, r.port, r.path);

    if (r.method != "GET") {
        // An unsafe method that succeeds invalidates the stored copy; that happens when the
        // response arrives, not now.
        if (r.method != "HEAD" && r.method != "OPTIONS") plan.invalidate_key = key;
        sh.metrics.cache_bypass.fetch_add(1, std::memory_order_relaxed);
        plan.cache_state = "BYPASS";
        return plan;
    }

    bool bypass = r.websocket || !r.body.empty();
    for (const char* name : {"Authorization", "Cookie", "Range", "If-Match", "If-None-Match",
                             "If-Modified-Since", "If-Unmodified-Since", "If-Range"})
        if (http::find(r.headers, name)) bypass = true;
    auto cc = CacheControl::parse(r.headers);
    if (http::has_token(r.headers, "Pragma", "no-cache")) cc.no_cache = true;
    if (cc.no_store) bypass = true;
    if (bypass) {
        sh.metrics.cache_bypass.fetch_add(1, std::memory_order_relaxed);
        plan.cache_state = "BYPASS";
        return plan;
    }

    const std::string tail = "Via: 1.1 " + sh.via_token + "\r\n" + rid;
    if (auto hit = sh.cache.get(key, r.headers)) {
        const auto left = hit->entry->lifetime - hit->age;
        const bool acceptable = hit->fresh && !cc.no_cache &&
                                (!cc.max_age || static_cast<unsigned long long>(hit->age.count()) <= *cc.max_age) &&
                                (!cc.min_fresh || left.count() >= static_cast<long long>(*cc.min_fresh));
        if (acceptable) {
            sh.metrics.cache_hits.fetch_add(1, std::memory_order_relaxed);
            plan.kind = Plan::Kind::Reply;
            plan.status = hit->entry->status;
            plan.keep_alive = keep;
            plan.cache_state = "HIT";
            plan.reply = hit->entry->serialize(hit->age, tail + "X-Cache: HIT\r\n" + connection_line(keep, r.http10()));
            plan.decision = Decision{};  // nothing is sent upstream: give the backend claim back
            return plan;
        }
        if (hit->entry->has_validator()) plan.stale = hit->entry;
    }
    if (cc.only_if_cached) {  // RFC 9111 section 5.2.1.7
        reply(504, "Gateway Timeout", "");
        plan.decision = Decision{};
        return plan;
    }

    // One fetch per URL: the first request leads, later ones wait for its result.
    if (cfg.cache.coalesce && !ctx.no_coalesce && !cc.no_cache && !sh.flights.known_uncacheable(key)) {
        auto join = sh.flights.join(key);
        if (!join.leader) {
            sh.metrics.cache_coalesced.fetch_add(1, std::memory_order_relaxed);
            plan.kind = Plan::Kind::Coalesce;
            plan.wait_on = std::move(join.flight);
            plan.decision = Decision{};
            plan.stale.reset();
            return plan;
        }
        plan.flight = std::make_unique<FlightHandle>(sh.flights, key, std::move(join.flight));
    }
    sh.metrics.cache_misses.fetch_add(1, std::memory_order_relaxed);
    plan.cache_key = key;
    plan.cache_state = "MISS";
    return plan;
}

// ---------------------------------------------------------------- relay

ResponseRelay::ResponseRelay(RelayInit init)
    : init_(std::move(init)),
      parser_({init_.head_request, init_.upgrade_request, 64 * 1024}),
      x_cache_(init_.x_cache) {
    candidate_ = !init_.cache_key.empty();  // provisional until the headers are known
}

ResponseRelay::~ResponseRelay() { drop_candidate(); }

bool ResponseRelay::origin_reusable() const {
    return parser_.complete() && !parser_.surplus() && parser_.origin_keepalive() &&
           !parser_.close_delimited() && !parser_.upgraded();
}

void ResponseRelay::drop_candidate() {
    candidate_ = false;
    payload_.clear();
    payload_.shrink_to_fit();
    if (reserved_ && init_.shared) init_.shared->budget.sub(reserved_);
    reserved_ = 0;
}

void ResponseRelay::begin_candidate() {
    candidate_ = candidate_ && init_.request_headers && status_ != 304 && parser_.has_body() &&
                 !parser_.close_delimited() && !parser_.upgraded() && worth_storing(status_, parser_.headers());
    if (!candidate_) drop_candidate();
}

void ResponseRelay::finish_candidate() {
    if (!candidate_) return;
    Timing timing{init_.request_time, response_time_};
    auto stored = build_stored(status_, status_line_, parser_.headers(), std::move(payload_),
                               *init_.request_headers, timing);
    if (stored) init_.shared->cache.put(init_.cache_key, std::move(*stored));
    drop_candidate();
}

void ResponseRelay::invalidate_related() {
    auto& cache = init_.shared->cache;
    cache.invalidate(init_.invalidate_key);
    for (const char* name : {"Location", "Content-Location"}) {
        const auto v = http::find(parser_.headers(), name);
        if (!v) continue;
        std::string path;
        if (!v->empty() && v->front() == '/') {
            path = *v;
        } else if (v->size() > 7 && http::iequals(std::string_view(*v).substr(0, 7), "http://")) {
            const auto rest = std::string_view(*v).substr(7);
            const auto slash = rest.find('/');
            std::string h;
            std::uint16_t p = 80;
            if (!http::parse_authority(rest.substr(0, slash), h, p, false) || h != init_.host || p != init_.port)
                continue;  // only same-origin URLs may be invalidated
            path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
        } else {
            continue;
        }
        cache.invalidate(cache_key_for(init_.cache_ns, init_.host, init_.port, path));
    }
}

std::string ResponseRelay::build_head() {
    const auto& headers = parser_.headers();
    const auto reason = parser_.reason().empty() ? std::string(http::reason_phrase(status_)) : parser_.reason();
    status_line_ = "HTTP/1.1 " + std::to_string(status_) + " " + reason;
    std::string out = status_line_ + "\r\n";

    const auto connection = http::split_list(http::find(headers, "Connection").value_or(""));
    bool has_date = false;
    for (const auto& h : headers) {
        if (http::is_hop_by_hop(h.name, connection) || http::iequals(h.name, "Transfer-Encoding") ||
            http::iequals(h.name, "X-Cache") || http::iequals(h.name, "X-Request-ID"))
            continue;
        if (http::iequals(h.name, "Content-Length") && parser_.chunked())
            continue;
        if (http::iequals(h.name, "Date")) has_date = true;
        out += h.name + ": " + h.value + "\r\n";
    }
    if (!has_date) out += "Date: " + http::format_date(std::time(nullptr)) + "\r\n";
    if (parser_.upgraded()) out += "Connection: Upgrade\r\nUpgrade: websocket\r\n";
    else if (parser_.chunked() && !decode_for_client_) out += "Transfer-Encoding: chunked\r\n";
    out += "Via: 1.1 " + init_.via + "\r\nX-Request-ID: " + init_.request_id + "\r\n";
    if (!x_cache_.empty()) out += "X-Cache: " + x_cache_ + "\r\n";
    if (!parser_.upgraded()) out += connection_line(client_keep_alive_, init_.client_http10);
    return out + "\r\n";
}

bool ResponseRelay::serve_revalidated(std::string& out) {
    const auto& old = *init_.stale;
    const auto connection = http::split_list(http::find(parser_.headers(), "Connection").value_or(""));
    http::Headers merged = old.headers;
    std::vector<std::string> replaced;
    for (const auto& h : parser_.headers()) {
        if (http::is_hop_by_hop(h.name, connection) || http::iequals(h.name, "Content-Length") ||
            http::iequals(h.name, "Transfer-Encoding") || http::iequals(h.name, "Age") ||
            http::iequals(h.name, "Via") || http::iequals(h.name, "X-Cache") ||
            http::iequals(h.name, "X-Request-ID") || http::iequals(h.name, "Content-Encoding"))
            continue;
        const auto lname = http::lower(h.name);
        if (std::find(replaced.begin(), replaced.end(), lname) == replaced.end()) {
            merged.erase(std::remove_if(merged.begin(), merged.end(),
                                        [&](const http::Header& m) { return http::iequals(m.name, h.name); }),
                         merged.end());
            replaced.push_back(lname);
        }
        merged.push_back(h);
    }
    init_.shared->metrics.cache_revalidated.fetch_add(1, std::memory_order_relaxed);
    client_keep_alive_ = init_.allow_keep_alive && init_.client_keep_alive && !init_.shared->draining.load();
    const std::string extra = "Via: 1.1 " + init_.via + "\r\nX-Request-ID: " + init_.request_id +
                              "\r\nX-Cache: REVALIDATED\r\n" + connection_line(client_keep_alive_, init_.client_http10);

    Timing timing{init_.request_time, response_time_};
    auto stored = build_stored(old.status, old.status_line, merged, old.body, *init_.request_headers, timing);
    if (stored) {
        out += stored->serialize(stored->initial_age, extra);
        init_.shared->cache.put(init_.cache_key, std::move(*stored));
    } else {  // no longer storable: still answer with the validated copy
        StoredResponse copy = old;
        copy.headers = std::move(merged);
        out += copy.serialize(std::chrono::seconds(0), extra);
        init_.shared->cache.invalidate(init_.cache_key);
    }
    return true;
}

bool ResponseRelay::feed(std::string_view data, std::string& out) {
    ResponseParser::Out po;
    po.want_payload = candidate_ || (init_.client_http10 && !head_sent_) || decode_for_client_;
    if (!parser_.feed(data, po)) return false;

    if (!init_.client_http10) out += po.interim;  // 1xx responses, forwarded as they arrive
    if (!parser_.head_done()) return true;

    if (!head_sent_) {
        status_ = parser_.status();
        response_time_ = std::chrono::system_clock::now();
        if (init_.stale && status_ == 304 && init_.request_headers) {
            head_sent_ = complete_ = revalidated_ = true;
            x_cache_ = "REVALIDATED";
            drop_candidate();
            return serve_revalidated(out);
        }
        decode_for_client_ = init_.client_http10 && parser_.chunked();
        client_keep_alive_ = init_.allow_keep_alive && init_.client_keep_alive && !parser_.close_delimited() &&
                             !parser_.upgraded() && !decode_for_client_ && !init_.shared->draining.load();
        begin_candidate();
        if (!init_.invalidate_key.empty() && status_ >= 200 && status_ < 400) invalidate_related();
        out += build_head();
        head_sent_ = true;
    }

    out += decode_for_client_ ? po.payload : po.wire;
    if (candidate_) {
        auto& sh = *init_.shared;
        if (payload_.size() + po.payload.size() > sh.cache.max_object_bytes() ||
            !sh.budget.try_add(po.payload.size())) {
            drop_candidate();
        } else {
            reserved_ += po.payload.size();
            payload_ += po.payload;
        }
    }
    if (parser_.complete() && !complete_) {
        complete_ = true;
        finish_candidate();
    }
    return true;
}

void ResponseRelay::finish() {
    if (parser_.finish() && head_sent_ && !complete_) {
        complete_ = true;
        finish_candidate();
    }
}

}  // namespace proxy
