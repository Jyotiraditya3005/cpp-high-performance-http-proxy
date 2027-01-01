#include "cache_manager.hpp"

#include <algorithm>

namespace proxy {

CacheControl CacheControl::parse(const http::Headers& headers) {
    CacheControl cc;
    const auto value = http::find(headers, "Cache-Control");
    if (!value) return cc;
    for (const auto& d : http::parse_directives(*value)) {
        const auto number = [&](std::optional<unsigned long long>& target) {
            if (!d.value) return false;
            target = http::parse_number(*d.value);
            return target.has_value();
        };
        if (d.name == "no-store") cc.no_store = true;
        else if (d.name == "no-cache") cc.no_cache = true;
        else if (d.name == "private") cc.is_private = true;
        else if (d.name == "public") cc.is_public = true;
        else if (d.name == "must-revalidate" || d.name == "proxy-revalidate") cc.must_revalidate = true;
        else if (d.name == "only-if-cached") cc.only_if_cached = true;
        else if (d.name == "max-age") { if (!number(cc.max_age)) cc.max_age_invalid = true; }
        else if (d.name == "s-maxage") { if (!number(cc.s_maxage)) cc.max_age_invalid = true; }
        else if (d.name == "min-fresh") number(cc.min_fresh);
    }
    return cc;
}

std::size_t StoredResponse::bytes() const {
    std::size_t n = sizeof(StoredResponse) + status_line.size() + body.size() + etag.size() +
                    last_modified.size() + 256;  // allowance for node and index overhead
    for (const auto& h : headers) n += h.name.size() + h.value.size() + 2 * sizeof(std::string);
    for (const auto& v : vary_fields) n += v.size() + sizeof(std::string);
    for (const auto& v : vary_values) n += v.size() + sizeof(std::string);
    return n;
}

std::string StoredResponse::serialize(std::chrono::seconds age, std::string_view extra) const {
    std::string out = status_line + "\r\n";
    for (const auto& h : headers) out += h.name + ": " + h.value + "\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Age: " + std::to_string(age.count()) + "\r\n";
    out += extra;
    out += "\r\n";
    out += body;
    return out;
}

namespace {

bool cacheable_status(int s) {
    return s == 200 || s == 203 || s == 301 || s == 308 || s == 404 || s == 410;
}

// Freshness lifetime per RFC 9111 section 4.2.1; nullopt when nothing explicit is given.
std::optional<std::chrono::seconds> explicit_lifetime(const CacheControl& cc,
                                                      const http::Headers& h,
                                                      std::optional<std::time_t> date) {
    using s = std::chrono::seconds;
    constexpr unsigned long long kCap = 31536000;  // one year
    if (cc.s_maxage) return s(std::min(*cc.s_maxage, kCap));
    if (cc.max_age) return s(std::min(*cc.max_age, kCap));
    if (cc.max_age_invalid) return s(0);
    if (const auto expires = http::find(h, "Expires")) {
        const auto e = http::parse_date(*expires);
        if (!e || !date) return s(0);  // invalid Expires means already expired
        return s(std::clamp<long long>(*e - *date, 0, static_cast<long long>(kCap)));
    }
    return std::nullopt;
}

}  // namespace

bool worth_storing(int status, const http::Headers& h) {
    if (!cacheable_status(status)) return false;
    if (http::find(h, "Set-Cookie")) return false;
    if (http::has_token(h, "Vary", "*")) return false;
    const auto cc = CacheControl::parse(h);
    if (cc.no_store || cc.is_private) return false;
    return cc.s_maxage || cc.max_age || cc.max_age_invalid || http::find(h, "Expires");
}

std::optional<StoredResponse> build_stored(int status, std::string status_line,
                                           const http::Headers& h, std::string body,
                                           const http::Headers& req, const Timing& timing) {
    using s = std::chrono::seconds;
    if (!worth_storing(status, h)) return std::nullopt;
    const auto cc = CacheControl::parse(h);
    // RFC 9111 section 3.5: a shared cache may reuse a response to an authorized request only
    // if the origin says so explicitly.
    if (http::find(req, "Authorization") && !(cc.is_public || cc.s_maxage || cc.must_revalidate))
        return std::nullopt;

    const auto resp_wall = std::chrono::system_clock::to_time_t(timing.response_time);
    const auto req_wall = std::chrono::system_clock::to_time_t(timing.request_time);
    const auto date_header = http::find(h, "Date");
    const auto date = date_header ? http::parse_date(*date_header) : std::nullopt;

    auto lifetime = explicit_lifetime(cc, h, date);
    if (!lifetime) return std::nullopt;
    if (cc.no_cache) lifetime = s(0);  // may be stored, but every use must be validated

    // RFC 9111 section 4.2.3
    const long long date_value = date.value_or(resp_wall);
    const long long apparent_age = std::max<long long>(0, resp_wall - date_value);
    const long long age_value =
        static_cast<long long>(http::parse_number(http::find(h, "Age").value_or("0")).value_or(0));
    const long long response_delay = std::max<long long>(0, resp_wall - req_wall);
    const long long initial = std::max(apparent_age, age_value + response_delay);

    StoredResponse r;
    r.status = status;
    r.status_line = std::move(status_line);
    r.body = std::move(body);
    r.lifetime = *lifetime;
    r.initial_age = s(std::min<long long>(initial, 31536000));
    r.etag = http::find(h, "ETag").value_or("");
    if (r.etag.find(',') != std::string::npos) r.etag.clear();  // merged duplicates: unusable
    r.last_modified = http::find(h, "Last-Modified").value_or("");
    if (!r.has_validator() && r.initial_age >= r.lifetime) return std::nullopt;

    if (const auto vary = http::find(h, "Vary")) {
        r.vary_fields = http::split_list(*vary);
        for (const auto& f : r.vary_fields)
            r.vary_values.push_back(std::string(http::trim(http::find(req, f).value_or(""))));
    }

    const auto connection = http::split_list(http::find(h, "Connection").value_or(""));
    for (const auto& hd : h) {
        if (http::is_hop_by_hop(hd.name, connection) || http::iequals(hd.name, "Content-Length") ||
            http::iequals(hd.name, "Transfer-Encoding") || http::iequals(hd.name, "Age") ||
            http::iequals(hd.name, "Via") || http::iequals(hd.name, "X-Cache") ||
            http::iequals(hd.name, "X-Request-ID"))
            continue;
        r.headers.push_back(hd);
    }
    return r;
}

// ---------------------------------------------------------------- CacheManager

CacheManager::CacheManager(Options options, std::atomic<std::uint64_t>* evictions)
    : options_(options), evictions_(evictions) {
    const auto n = std::max<std::size_t>(1, options_.shards);
    shard_bytes_ = std::max<std::size_t>(1, options_.max_bytes / n);
    for (std::size_t i = 0; i < n; ++i) shards_.push_back(std::make_unique<Shard>());
}

CacheManager::Shard& CacheManager::shard_for(const std::string& base) {
    return *shards_[std::hash<std::string>{}(base) % shards_.size()];
}

std::string CacheManager::variant_key(const std::string& base, const std::vector<std::string>& fields,
                                      const http::Headers& req) {
    std::string key = base;
    for (const auto& f : fields) {
        key += '\n';
        key += f;
        key += '=';
        key += http::trim(http::find(req, f).value_or(""));
    }
    return key;
}

void CacheManager::remove(Shard& s, List::iterator it, bool evicted) {
    s.bytes -= it->bytes;
    s.expiry.erase(it->expiry);
    if (const auto v = s.vary.find(it->base); v != s.vary.end()) {
        v->second.variants.erase(it->key);
        if (v->second.variants.empty()) s.vary.erase(v);
    }
    s.index.erase(it->key);
    s.lru.erase(it);
    if (evicted && evictions_) evictions_->fetch_add(1, std::memory_order_relaxed);
}

std::optional<CacheManager::Lookup> CacheManager::get(const std::string& base,
                                                      const http::Headers& req,
                                                      Clock::time_point now) {
    auto& s = shard_for(base);
    std::lock_guard lock(s.mutex);
    std::string key = base;
    if (const auto v = s.vary.find(base); v != s.vary.end()) key = variant_key(base, v->second.fields, req);
    const auto found = s.index.find(key);
    if (found == s.index.end()) return std::nullopt;
    const auto it = found->second;
    if (now >= it->retain_until) {
        remove(s, it, false);
        return std::nullopt;
    }
    s.lru.splice(s.lru.begin(), s.lru, it);  // O(1); iterators stay valid
    const auto resident = std::chrono::duration_cast<std::chrono::seconds>(now - it->stored);
    Lookup l;
    l.entry = it->response;
    l.age = it->response->initial_age + resident;
    l.fresh = l.age < it->response->lifetime;
    return l;
}

void CacheManager::put(const std::string& base, StoredResponse response, Clock::time_point now) {
    const std::size_t bytes = response.bytes() + base.size() * 3;
    if (bytes > options_.max_object_bytes || bytes > shard_bytes_) return;

    const auto remaining = std::max(std::chrono::seconds(0), response.lifetime - response.initial_age);
    Entry e;
    e.base = base;
    e.stored = now;
    e.fresh_until = now + remaining;
    e.retain_until = e.fresh_until + (response.has_validator() ? options_.stale_retention
                                                                : std::chrono::seconds(0));
    e.bytes = bytes;
    if (e.retain_until <= now) return;

    e.key = variant_key(base, response.vary_fields, [&] {
        http::Headers synthetic;  // the request values captured when the response was built
        for (std::size_t i = 0; i < response.vary_fields.size(); ++i)
            synthetic.push_back({response.vary_fields[i], response.vary_values[i]});
        return synthetic;
    }());
    const auto fields = response.vary_fields;
    e.response = std::make_shared<const StoredResponse>(std::move(response));

    auto& s = shard_for(base);
    std::lock_guard lock(s.mutex);
    if (const auto old = s.index.find(e.key); old != s.index.end()) remove(s, old->second, false);
    while (s.bytes + bytes > shard_bytes_ && !s.lru.empty()) remove(s, std::prev(s.lru.end()), true);

    const auto key = e.key;
    e.expiry = s.expiry.emplace(e.retain_until, key);
    s.lru.push_front(std::move(e));
    s.index[key] = s.lru.begin();
    s.bytes += bytes;
    // The newest response's Vary list defines how variants are keyed from now on.
    if (!fields.empty()) {
        auto& info = s.vary[base];
        info.fields = fields;
        info.variants.insert(key);
    } else if (const auto v = s.vary.find(base); v != s.vary.end()) {
        v->second.fields.clear();
    }
}

void CacheManager::invalidate(const std::string& base) {
    auto& s = shard_for(base);
    std::lock_guard lock(s.mutex);
    std::vector<std::string> keys{base};
    if (const auto v = s.vary.find(base); v != s.vary.end())
        keys.insert(keys.end(), v->second.variants.begin(), v->second.variants.end());
    for (const auto& k : keys)
        if (const auto f = s.index.find(k); f != s.index.end()) remove(s, f->second, false);
}

std::size_t CacheManager::sweep(Clock::time_point now) {
    std::size_t removed = 0;
    for (auto& sp : shards_) {
        auto& s = *sp;
        std::lock_guard lock(s.mutex);
        while (!s.expiry.empty() && s.expiry.begin()->first <= now) {
            const auto f = s.index.find(s.expiry.begin()->second);
            if (f == s.index.end()) { s.expiry.erase(s.expiry.begin()); continue; }
            remove(s, f->second, false);
            ++removed;
        }
    }
    return removed;
}

std::size_t CacheManager::size_bytes() const {
    std::size_t n = 0;
    for (const auto& s : shards_) {
        std::lock_guard lock(s->mutex);
        n += s->bytes;
    }
    return n;
}

std::size_t CacheManager::entries() const {
    std::size_t n = 0;
    for (const auto& s : shards_) {
        std::lock_guard lock(s->mutex);
        n += s->index.size();
    }
    return n;
}

// ---------------------------------------------------------------- flights

bool Flight::add_waiter(std::function<void()> waiter) {
    std::lock_guard lock(mutex_);
    if (done_) return false;
    waiters_.push_back(std::move(waiter));
    return true;
}

bool Flight::wait_for(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, timeout, [this] { return done_; });
}

bool Flight::done() const {
    std::lock_guard lock(mutex_);
    return done_;
}

void Flight::finish(bool uncacheable) {
    std::vector<std::function<void()>> waiters;
    {
        std::lock_guard lock(mutex_);
        if (done_) return;
        done_ = true;
        uncacheable_ = uncacheable;
        waiters.swap(waiters_);
    }
    cv_.notify_all();
    for (auto& w : waiters) w();  // outside the lock: they only post to other threads
}

bool FlightTable::known_uncacheable(const std::string& key) {
    std::lock_guard lock(mutex_);
    const auto it = pass_.find(key);
    if (it == pass_.end()) return false;
    if (std::chrono::steady_clock::now() >= it->second) {
        pass_.erase(it);
        return false;
    }
    return true;
}

FlightTable::Join FlightTable::join(const std::string& key) {
    std::lock_guard lock(mutex_);
    const auto it = flights_.find(key);
    if (it != flights_.end()) return {it->second, false};
    auto flight = std::make_shared<Flight>();
    flights_.emplace(key, flight);
    return {flight, true};
}

void FlightTable::finish(const std::string& key, const std::shared_ptr<Flight>& flight,
                         bool uncacheable) {
    {
        std::lock_guard lock(mutex_);
        const auto it = flights_.find(key);
        if (it != flights_.end() && it->second == flight) flights_.erase(it);
        if (uncacheable) {
            if (pass_.size() > 10000) pass_.clear();
            pass_[key] = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        }
    }
    flight->finish(uncacheable);
}

}  // namespace proxy
