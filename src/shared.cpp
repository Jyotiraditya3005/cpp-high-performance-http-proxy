#include "shared.hpp"

#include "util.hpp"

namespace proxy {

namespace {
CacheManager::Options cache_options(const Config& c) {
    CacheManager::Options o;
    o.max_bytes = c.cache.size_mb << 20;
    o.max_object_bytes = c.cache.max_object_kb << 10;
    o.shards = c.cache.shards;
    o.stale_retention = std::chrono::seconds(c.cache.stale_retention_s);
    return o;
}
}  // namespace

Shared::Shared(std::shared_ptr<const Config> config)
    : budget(config->limits.memory_mb << 20),
      cache(cache_options(*config), &metrics.cache_evictions),
      resolver(metrics),
      instance_id(util::random_hex(4)) {
    via_token = "cpp-proxy-" + instance_id;
    resolver.configure(config->dns.ttl_s, config->dns.negative_ttl_s);
    set_gateway(std::make_shared<Gateway>(std::move(config), limiters, metrics, via_token));
}

}  // namespace proxy
