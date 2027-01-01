# Configuration reference

The configuration is a TOML file (`--config FILE`). Unknown keys and sections are errors.
Any scalar key can be overridden with `PROXY_<SECTION>_<KEY>` (for example
`PROXY_SERVER_PORT=3128`, `PROXY_SECURITY_CONNECT_PORTS=443,8443`). Precedence, lowest to
highest: defaults, file, environment, command-line flags. Commented examples:
`config/proxy.example.toml`, `config/reverse.example.toml`. Validate with
`http_proxy --check-config --config FILE`.

| Section | Key | Default | Meaning |
|---|---|---|---|
| top | `version` | 1 | Schema version; other values are rejected |
| `server` | `mode` | `forward` | `forward` or `reverse` |
| | `io` | `epoll` | `epoll` or `threads` |
| | `bind`, `port` | `127.0.0.1`, 8080 | Listener. Non-loopback + forward + no auth is refused unless `security.allow_unauthenticated_bind` |
| | `reactors` | 0 | Event loops (0 = one per CPU) |
| | `cpu_affinity` | false | Pin reactors to CPUs |
| | `workers`, `queue` | 32, 128 | Thread-pool mode only |
| | `max_connections` | 10240 | Client connections; beyond this, 503 |
| `limits` | `max_header_bytes` | 16384 | Request head limit (431) |
| | `max_body_bytes` | 1048576 | Request body limit (413); bodies are buffered |
| | `max_pipeline_bytes` | 65536 | Unparsed pipelined input kept per connection |
| | `max_conns_per_ip` | 256 | 0 = unlimited (429) |
| | `rate_rps_per_ip`, `rate_burst_per_ip`, `global_rps` | 0 | Token buckets; 0 = unlimited (429) |
| | `memory_mb` | 512 | Buffer budget; above it, 503 |
| `timeouts` | `dns_ms` `connect_ms` `header_ms` `body_ms` `upstream_header_ms` `total_ms` `idle_ms` `tunnel_idle_ms` `upstream_idle_ms` `drain_ms` `coalesce_ms` | see example | All milliseconds |
| `dns` | `ttl_s`, `negative_ttl_s`, `threads` | 30, 5, 4 | Resolver cache and worker threads |
| `cache` | `enabled`, `size_mb`, `max_object_kb`, `shards`, `stale_retention_s`, `coalesce` | true, 64, 2048, 16, 60, true | Response cache |
| `security` | `allow_private` | false | Permit loopback/private destinations (testing). Cloud metadata addresses stay blocked |
| | `http_ports`, `connect_ports` | [80], [443] | Destination ports |
| | `allow_domains`, `deny_domains` | [] | Patterns: `example.com`, `*.example.com`, `*` |
| | `allow_cidrs`, `deny_cidrs` | [] | Allow exempts from the private-range block; deny always blocks |
| | `require_auth`, `realm`, `auth_cache_s`, `auth_failures_per_min` | false, `proxy`, 60, 10 | Basic proxy authentication |
| | `allow_unauthenticated_bind` | false | Explicit opt-in for an open forward proxy on a non-loopback address |
| `[[role]]` | `name`, `allow_hosts`, `deny_hosts`, `allow_ports`, `allow_methods`, `rate_rps`, `rate_burst` | | Per-role restrictions; empty list = no restriction |
| `[[user]]` | `name`, `role`, `password_hash` | | Hash from `http_proxy --hash-password` |
| `upstream` | `health_interval_ms`, `health_timeout_ms`, `health_path`, `fail_threshold`, `pass_threshold`, `cb_failures`, `cb_cooldown_ms`, `retry_ratio`, `retry_min`, `backoff_base_ms`, `backoff_max_ms`, `pool_idle_per_host` | see example | Health, breaker, retry budget, pool |
| `[[route]]` | `name`, `host`, `path_prefix`, `balance`, `hash_key`, `host_header`, `cache_namespace`, `retries`, `backends` | | Reverse mode; `backends = ["host:port@weight"]` |
| `logging` | `format`, `level`, `access` | `text`, `info`, false | `json` for structured logs |
| `admin` | `enabled`, `bind`, `port` | true, `127.0.0.1`, 9090 | `/healthz`, `/readyz`, `/metrics` |

Command-line flags: `--config`, `--check-config`, `--hash-password`, `--bind`, `--port`, `--io`,
`--mode`, `--reactors`, `--workers`, `--queue`, `--max-connections`, `--cache-mb`,
`--connect-port`, `--http-port`, `--admin-port` (`-1` disables), `--allow-private`,
`--access-log`, `--quiet`.

## Metrics

All on the admin listener at `/metrics` (Prometheus text format). Request latency is a
histogram (`proxy_request_duration_seconds`) so quantiles come from
`histogram_quantile()`; the dashboard in `deploy/grafana` shows p50/p95/p99/p99.9. Other
families: requests, responses by status code, cache hits/misses/revalidations/coalesced,
connections, tunnels, upstream connects/reuse/retries, timeouts, rejections (rate limit, ACL,
auth, overload), per-backend health/breaker/active/latency, cache and buffer bytes, event-loop
worst iteration, process CPU/RSS/FDs.
