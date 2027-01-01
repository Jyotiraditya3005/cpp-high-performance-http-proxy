# Changelog

## Unreleased

### Fixed
- Thread mode now sends `Connection: close` on cache hits too (it previously advertised keep-alive and then closed).
- `toml::Value` compiles with clang (special members defined out of line).
- Clang `-Werror` build (unused private field) and multithreaded coverage capture (`-fprofile-update=atomic`) for CI.
- Thread-safe `errno` messages; clearer branches flagged by clang-tidy.

## 2.0.0

A rewrite of the networking core and a large expansion of scope, driven by an external review
of 1.0. See `docs/architecture.md` for the design.

### Fixed (defects found in 1.0)
- HTTP/1.1 requests without `Host` are rejected with 400; duplicate `Host` headers are rejected.
- CONNECT framing is strict: authority-form target only, no body or Transfer-Encoding, and a
  `Host` header that disagrees with the target is rejected.
- Malformed chunked framing from an origin is detected (bad hex, missing CRLF, oversized
  trailers) and turned into 502 if no bytes were sent yet.
- Upstream status lines are validated (`HTTP/1.0` or `HTTP/1.1`, three-digit status 100-599).
- `Cache-Control: only-if-cached` on a miss returns 504 without contacting the origin.
- Quoted directive values (`max-age="0"`) are parsed correctly.
- The relay records whether response headers were actually written, so errors after that point
  close the connection instead of appending an error page to a half-sent response.
- `Trailer` and `Connection`-listed headers are treated as hop-by-hop.
- Origin responses that close without an answer report 502 (not 504) in thread mode.

### Added
- Multi-reactor epoll engine (`SO_REUSEPORT`, optional CPU pinning), timer heap, offset buffers,
  backpressure, memory budget, file-descriptor exhaustion recovery, asynchronous DNS with a
  positive/negative cache.
- HTTP/1.1 keep-alive, ordered pipelining, upstream connection pool, chunked request bodies,
  1xx handling, WebSocket tunnelling, HTTP/1.0 compatibility.
- Security gateway: Basic proxy authentication (PBKDF2), roles, domain/CIDR ACLs, metadata
  endpoint protection, loop detection, per-IP/user/global rate limits, connection caps,
  audit log.
- RFC 9111 cache: validators and 304 revalidation, Vary, Age/Date accounting, invalidation,
  request coalescing, sharded LRU, proactive expiry, per-route namespaces.
- Reverse proxy and load balancing: round robin, weighted, least connections, consistent hash,
  least response time; health checks, circuit breakers, retry budgets, host/path routing.
- Graceful shutdown, configuration reload (SIGHUP), TOML configuration with environment overrides.
- Prometheus metrics, `/healthz`, `/readyz`, JSON logs, request IDs, Grafana dashboard, alerts.
- 259 tests, five libFuzzer targets, sanitizer and static-analysis configuration, GitHub Actions.
- Multi-process benchmark suite with JSON output and plots.

### Changed
- Configuration moved from command-line flags to TOML (the common flags still work as overrides).
- The default I/O mode is now `epoll`.

## 1.0.0
Initial version: thread-pool and single-reactor epoll proxy, cache, CONNECT tunnelling.
