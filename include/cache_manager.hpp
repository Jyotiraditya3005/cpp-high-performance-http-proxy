#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "http_common.hpp"

namespace proxy {

// Parsed Cache-Control (RFC 9111 section 5.2), quoted-string aware.
struct CacheControl {
    bool no_store = false, no_cache = false, is_private = false, is_public = false;
    bool must_revalidate = false, only_if_cached = false;
    std::optional<unsigned long long> max_age, s_maxage, min_fresh;
    bool max_age_invalid = false;  // present but unparseable: a response must then count as stale

    static CacheControl parse(const http::Headers& headers);
};

// A stored response plus everything needed to judge and revalidate it.
struct StoredResponse {
    int status = 200;
    std::string status_line;  // "HTTP/1.1 200 OK"
    http::Headers headers;    // end-to-end headers; no framing, Age, Via or hop-by-hop fields
    std::string body;         // decoded
    std::chrono::seconds initial_age{0};  // corrected_initial_age, RFC 9111 section 4.2.3
    std::chrono::seconds lifetime{0};     // freshness lifetime
    std::string etag, last_modified;      // validators
    std::vector<std::string> vary_fields, vary_values;

    std::size_t bytes() const;
    bool has_validator() const { return !etag.empty() || !last_modified.empty(); }
    // Full response (status line to body). `extra` is zero or more "Name: value\r\n" lines.
    std::string serialize(std::chrono::seconds age, std::string_view extra) const;
};

struct Timing {
    std::chrono::system_clock::time_point request_time, response_time;
};

// Cheap check made when response headers arrive: is it worth buffering the body?
bool worth_storing(int status, const http::Headers& response_headers);

// Decides whether a complete response may be stored by a shared cache and computes its
// freshness. Conservative: never Set-Cookie, Vary: *, private or no-store; needs an explicit
// lifetime (s-maxage, max-age or Expires) and no heuristics.
std::optional<StoredResponse> build_stored(int status, std::string status_line,
                                           const http::Headers& response_headers, std::string body,
                                           const http::Headers& request_headers, const Timing& timing);

// Sharded, thread-safe LRU cache with per-entry freshness, Vary variants, validators,
// and an expiry index so stale entries are removed without scanning.
class CacheManager {
public:
    using Clock = std::chrono::steady_clock;

    struct Options {
        std::size_t max_bytes = 64 << 20;
        std::size_t max_object_bytes = 2 << 20;
        std::size_t shards = 16;
        std::chrono::seconds stale_retention{60};  // keep validatable entries this long past expiry
    };
    struct Lookup {
        std::shared_ptr<const StoredResponse> entry;
        std::chrono::seconds age{0};
        bool fresh = false;
    };

    explicit CacheManager(Options options, std::atomic<std::uint64_t>* evictions = nullptr);

    std::optional<Lookup> get(const std::string& key, const http::Headers& request_headers,
                              Clock::time_point now = Clock::now());
    void put(const std::string& key, StoredResponse response, Clock::time_point now = Clock::now());
    void invalidate(const std::string& key);  // every variant of the URL
    std::size_t sweep(Clock::time_point now = Clock::now());  // drops expired entries

    std::size_t size_bytes() const;
    std::size_t entries() const;
    std::size_t max_object_bytes() const { return options_.max_object_bytes; }

private:
    struct Entry;
    using List = std::list<Entry>;
    struct Entry {
        std::string key;       // full key (base key + variant suffix)
        std::string base;
        std::shared_ptr<const StoredResponse> response;
        Clock::time_point stored, fresh_until, retain_until;
        std::size_t bytes = 0;
        std::multimap<Clock::time_point, std::string>::iterator expiry;
    };
    struct VaryInfo {
        std::vector<std::string> fields;
        std::unordered_set<std::string> variants;  // full keys, for invalidation
    };
    struct Shard {
        mutable std::mutex mutex;
        List lru;  // front = most recently used
        std::unordered_map<std::string, List::iterator> index;
        std::unordered_map<std::string, VaryInfo> vary;
        std::multimap<Clock::time_point, std::string> expiry;
        std::size_t bytes = 0;
    };

    Shard& shard_for(const std::string& base);
    void remove(Shard& s, List::iterator it, bool evicted);
    static std::string variant_key(const std::string& base, const std::vector<std::string>& fields,
                                   const http::Headers& request_headers);

    Options options_;
    std::size_t shard_bytes_;
    std::vector<std::unique_ptr<Shard>> shards_;
    std::atomic<std::uint64_t>* evictions_;
};

// One upstream fetch shared by concurrent requests for the same cache key.
class Flight {
public:
    // Returns false (and does not store the waiter) if the flight has already finished.
    bool add_waiter(std::function<void()> waiter);
    bool wait_for(std::chrono::milliseconds timeout);  // blocks; for thread-per-request mode
    bool done() const;
    bool uncacheable() const { return uncacheable_.load(); }

private:
    friend class FlightTable;
    void finish(bool uncacheable);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::atomic<bool> uncacheable_{false};
    std::vector<std::function<void()>> waiters_;
};

class FlightTable {
public:
    struct Join {
        std::shared_ptr<Flight> flight;
        bool leader = false;
    };
    // True if a recent fetch for this key turned out uncacheable (hit-for-pass window).
    bool known_uncacheable(const std::string& key);
    Join join(const std::string& key);
    void finish(const std::string& key, const std::shared_ptr<Flight>& flight, bool uncacheable);

private:
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Flight>> flights_;
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> pass_;
};

// RAII: the leader's claim on a flight. Destruction (or finish()) wakes the followers.
class FlightHandle {
public:
    FlightHandle(FlightTable& table, std::string key, std::shared_ptr<Flight> flight)
        : table_(&table), key_(std::move(key)), flight_(std::move(flight)) {}
    FlightHandle(const FlightHandle&) = delete;
    FlightHandle& operator=(const FlightHandle&) = delete;
    ~FlightHandle() { finish(false); }
    void finish(bool uncacheable) {
        if (flight_) table_->finish(key_, flight_, uncacheable);
        flight_.reset();
    }

private:
    FlightTable* table_;
    std::string key_;
    std::shared_ptr<Flight> flight_;
};

}  // namespace proxy
