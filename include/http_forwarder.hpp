#pragma once
#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "cache_manager.hpp"
#include "gateway.hpp"
#include "request_parser.hpp"
#include "response_parser.hpp"
#include "shared.hpp"

namespace proxy {

// What to do with a parsed request. Both I/O models run this, so policy lives in one place.
struct Plan {
    enum class Kind { Reply, Tunnel, Forward, NeedAuth, Coalesce };
    Kind kind = Kind::Reply;

    // Reply: a complete response for the client.
    std::string reply;
    int status = 0;
    bool keep_alive = false;
    std::string cache_state;  // HIT / MISS / REVALIDATED / BYPASS, or empty when caching is off

    // NeedAuth: run off the event loop, store the result in RequestCtx::auth, plan again.
    std::function<AuthResult()> auth_job;

    // Coalesce: another request is already fetching this URL; wait for it, then plan again.
    std::shared_ptr<Flight> wait_on;

    // Tunnel and Forward.
    Decision decision;
    std::string cache_key;      // non-empty: the response is a candidate for the cache
    std::string invalidate_key; // non-empty: a successful response invalidates this entry
    std::shared_ptr<const StoredResponse> stale;  // revalidate this entry with a conditional request
    std::unique_ptr<FlightHandle> flight;         // held while this request leads a coalesced fetch
};

Plan make_plan(Shared& shared, Gateway& gateway, const HttpRequest& request, RequestCtx& ctx);

std::string cache_key_for(const std::string& ns, const std::string& host, std::uint16_t port,
                          const std::string& path);
std::string connection_line(bool keep_alive, bool http10);  // "" when HTTP/1.1 keep-alive

struct UpstreamRequestInfo {
    bool reverse = false;
    std::string host_header;  // reverse proxy: value to send instead of the client's Host
    std::string client_ip, via, request_id;
    bool keep_alive = false;  // false: ask the origin to close after the response
    std::shared_ptr<const StoredResponse> revalidate;
};
std::string build_upstream_request(const HttpRequest& request, const UpstreamRequestInfo& info);

struct RelayInit {
    Shared* shared = nullptr;
    bool head_request = false;
    bool upgrade_request = false;
    bool client_http10 = false;
    bool client_keep_alive = false;  // the client asked for a persistent connection
    bool allow_keep_alive = true;    // false in thread-per-connection mode
    bool cache_enabled = false;
    std::string via, request_id, x_cache;  // x_cache: default value for the X-Cache header
    std::string cache_key, invalidate_key;
    std::string cache_ns, host;  // identify the URL space for invalidating related resources
    std::uint16_t port = 80;
    const http::Headers* request_headers = nullptr;
    std::shared_ptr<const StoredResponse> stale;
    std::chrono::system_clock::time_point request_time = std::chrono::system_clock::now();
};

// Turns origin bytes into client bytes: validates framing, rewrites headers, forwards
// interim responses, and fills or refreshes the cache when allowed.
class ResponseRelay {
public:
    explicit ResponseRelay(RelayInit init);
    ~ResponseRelay();

    // Appends bytes destined for the client to `out`. Returns false on a malformed response;
    // `out` is then unchanged unless head_sent() is already true.
    bool feed(std::string_view data, std::string& out);
    // The origin closed its side. Appends nothing.
    void finish();

    bool complete() const { return complete_; }
    bool head_sent() const { return head_sent_; }
    bool upgraded() const { return parser_.upgraded(); }
    int status() const { return status_; }
    // After completion: may the client connection carry another request?
    bool client_keep_alive() const { return client_keep_alive_; }
    // After completion: may the origin connection go back to the pool?
    bool origin_reusable() const;
    // False once the response is known not to be cacheable (lets a coalescing leader release
    // waiting requests early).
    bool head_decided() const { return head_sent_; }
    bool cache_candidate() const { return candidate_; }
    std::string_view cache_state() const { return x_cache_; }

private:
    std::string build_head();
    void begin_candidate();
    void finish_candidate();
    void drop_candidate();
    void invalidate_related();
    bool serve_revalidated(std::string& out);

    RelayInit init_;
    ResponseParser parser_;
    std::string x_cache_;
    bool head_sent_ = false, complete_ = false, candidate_ = false, revalidated_ = false;
    bool client_keep_alive_ = false, chunk_to_client_ = false, decode_for_client_ = false;
    int status_ = 0;
    std::string status_line_;
    std::string payload_;          // cache candidate body
    std::size_t reserved_ = 0;     // bytes charged to the memory budget for payload_
    std::chrono::system_clock::time_point response_time_;
};

}  // namespace proxy
