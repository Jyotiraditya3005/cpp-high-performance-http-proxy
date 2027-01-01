# Architecture

```
                         ┌───────────────────────────── ProxyServer ─────────────────────────────┐
 clients ──► kernel ──►  │ Reactor 0 (thread)   Reactor 1 (thread)  ...  Reactor N-1            │
 (SO_REUSEPORT spreads   │  epoll + timer heap   epoll + timer heap        one listening socket  │
  connections)           │  client conns         client conns              per reactor           │
                         │  upstream pool        upstream pool                                   │
                         └──────┬───────────────────────┬────────────────────────────────────────┘
                                │ offload               │ lock-free on the hot path; shared only:
                                ▼                       ▼
                         Workers (DNS, PBKDF2)     Shared { Cache, Flights, Limiters, Metrics,
                         results return via          MemoryBudget, Resolver, Gateway (swapped on reload) }
                         each reactor's inbox
   HealthChecker thread ── probes backends ──►  Backend state (health, circuit breaker, EWMA latency)
   Cache sweeper thread ── expires entries
   AdminServer thread ──── /healthz /readyz /metrics on a separate listener
```

`io = "threads"` replaces the reactors with an accept loop and a bounded `ThreadPool` running
`handle_connection()`; it serves one request per connection and is kept as a simple reference
implementation and benchmark baseline. Both modes share the parsers, the gateway (policy), the
cache and the response relay.

## Modules

| Module | Files | Responsibility |
|---|---|---|
| Parsing | `request_parser`, `response_parser`, `chunked`, `http_common` | Incremental, limit-enforcing HTTP/1.x parsing; request-smuggling defences |
| Policy | `gateway`, `auth`, `limiter`, `socket_manager` (`AddressPolicy`) | Ports, domains, CIDRs, metadata block, auth, roles, rate limits, routing |
| Upstream | `upstream`, `resolver` | Backends, balancing, health, circuit breakers, retry budget, DNS cache |
| Forwarding | `http_forwarder` | Builds upstream requests, relays responses (`ResponseRelay`), cache decisions |
| Cache | `cache_manager` | RFC 9111 storage, Vary, validators, sharded LRU, request coalescing |
| Engines | `event_loop` (`Reactor`), `connection_handler`, `proxy_server` | epoll state machine; thread-per-connection reference; lifecycle |
| Ops | `config`, `toml`, `logger`, `metrics`, `admin_server` | Configuration, logs, Prometheus |

## The request path (epoll mode)

A client connection is a state machine; each state has exactly one thing it is waiting for.

```
ReadReq ─► [Auth] ─► [Coalesce] ─► Resolve ─► Connect ─► Exchange ─► Respond ─► ReadReq (keep-alive)
   │          │           │            │          │           │           └─► Linger ─► close
   │          └ worker    └ leader     └ worker   └ retry/    └ relay streams the response;
   │            (PBKDF2)    finishes     (DNS)      backoff     cache store happens at the end
   └─► Tunnel (CONNECT / WebSocket): bytes pumped both ways with bounded buffers and half-close
```

- **Ordering and pipelining.** The next request on a connection is parsed only after the
  previous response has been handed to the kernel, so responses are always in request order.
  Pipelined bytes wait in the input buffer (capped by `limits.max_pipeline_bytes`).
- **Backpressure.** Each direction has a buffer; when more than 256 KiB waits for the slower
  side, the proxy stops reading from the faster side (`EPOLLIN` is dropped from the mask).
- **Deadlines.** Every state arms one deadline in a lazy-deletion min-heap: header (absolute,
  so trickling bytes do not extend it), body, connect, upstream header, idle, tunnel idle, and a
  total ceiling per request.
- **Retries.** A failed attempt is retried only if nothing has been sent to the client and
  either nothing was sent upstream or the method is idempotent; on a reverse-proxy route the
  retry must also fit the route's retry budget and waits an exponentially backed-off,
  fully-jittered delay. A stale pooled connection gets one transparent retry on a fresh one.
- **Head sent.** `ResponseRelay::head_sent()` is the single source of truth for whether an
  error page can still be sent. After that, the only honest signal is closing the connection.

## Memory and descriptors

- `Buffer` is an offset-based queue (no `erase(0, n)` on every write) charged to one global
  `MemoryBudget`; above `limits.memory_mb` new connections are refused with 503.
- Each reactor reserves a spare descriptor; on `EMFILE` it closes the spare, accepts one
  connection, answers 503 and re-opens the spare, instead of spinning on an unacceptable
  connection.

## Cross-thread rules

Workers never touch a reactor directly. A job captures a `weak_ptr<Inbox>`; when it finishes it
posts a continuation that the reactor runs on its own thread, after checking that the
connection still exists, is still on the same request (`seq`) and is still in the state that
was waiting. A stale result is dropped. This is what makes shutdown, client disconnects and
reloads safe while work is in flight.

## Reload and shutdown

- **SIGHUP** re-reads the file, builds a new `Gateway` (carrying over unchanged backends and
  their health/breaker state) and publishes it with a generation counter; reactors pick it up
  at the top of the next loop. Listener, I/O mode and reactor count need a restart (logged).
- **SIGTERM/SIGINT** starts a drain: stop accepting, close idle keep-alive connections, let
  in-flight requests finish for up to `timeouts.drain_ms`. A second signal stops immediately.
