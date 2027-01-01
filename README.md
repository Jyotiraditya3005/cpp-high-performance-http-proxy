# cpp-high-performance-http-proxy

An HTTP/1.1 forward and reverse proxy written from scratch in C++20 on POSIX sockets and Linux
`epoll`: keep-alive, pipelining, an RFC 9111-style cache, HTTPS `CONNECT` tunnelling, load
balancing with health checks, an access-control gateway, and Prometheus metrics. It has a
multi-reactor epoll engine and a simpler thread-pool engine, so the two architectures can be
compared on the same workload.

It is a learning and portfolio project. It is **not** hardened for the public internet; see
[Limitations](#limitations) and `docs/threat-model.md`.

## Architecture

```
                 +------------- ProxyServer ---------------+
 clients ------> | SO_REUSEPORT listeners (one per reactor) |
                 +-----------------------------------------+
                         |                  |
                  Reactor 0 (epoll)   Reactor N (epoll)        Workers (DNS, PBKDF2)
                   state machine per connection  <--inbox/continuations-->
                         |
      Gateway: auth, ACLs, rate limits, loop detection
                         |
         Cache (sharded LRU, Vary, 304, coalescing) --hit--> client
                         | miss
      Balancer (reverse mode) / DNS+address check (forward mode)
                         |
      Upstream pool --> origin            CONNECT --> byte relay (no TLS inspection)

 Admin thread: /healthz  /readyz  /metrics        Thread-pool engine: acceptor + bounded queue + workers
```

Details: `docs/architecture.md`, decisions: `docs/adr/`.

## Features

| Area | What is implemented |
|---|---|
| Engines | epoll multi-reactor (default) and thread pool with bounded queue (one request per connection) |
| HTTP | keep-alive, pipelining (ordered), chunked request/response bodies, `100-continue`, HTTP/1.0 clients, WebSocket upgrade passthrough, header/body size limits |
| Forward proxy | absolute-URI `GET`/`HEAD`/`POST`..., `CONNECT` to allow-listed ports |
| Reverse proxy | routes by host/path prefix, 5 balancing algorithms, active health checks, circuit breakers, retry budget with backoff |
| Cache | sharded LRU, TTL, `Cache-Control`, `Vary`, `ETag`/`Last-Modified` revalidation, `Age`, request coalescing, `only-if-cached` |
| Security | binds to 127.0.0.1, blocked private/loopback/link-local/metadata addresses with post-DNS re-check, basic auth (PBKDF2), roles, domain/port/CIDR ACLs, per-IP and per-user rate limits, `Via` loop detection, idle/header timeouts |
| Operations | TOML config with `PROXY_<SECTION>_<KEY>` overrides, `SIGHUP` reload, graceful drain on `SIGTERM`, JSON logs, request IDs, access log |
| Observability | Prometheus metrics, Grafana dashboard, alert rules, health/readiness endpoints |
| Quality | 261 GoogleTest tests, ASan/UBSan/TSan runs, 5 libFuzzer targets, clang-tidy/cppcheck, CI workflow |

## Build

Ubuntu/WSL2:

```bash
sudo apt update && sudo apt install -y build-essential cmake libgtest-dev libssl-dev curl python3
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
```

Presets: `cmake --preset asan|tsan|coverage|fuzz|ci` (fuzz needs clang and `libclang-rt-dev`).

## Run

```bash
./build/http_proxy                      # 127.0.0.1:8080, epoll, admin on :9090
./build/http_proxy --io threads         # thread-pool engine
./build/http_proxy --config config/proxy.example.toml
./build/http_proxy --check-config --config config/reverse.example.toml
./build/http_proxy --hash-password      # for [[user]] entries
```

```bash
curl -v -x http://127.0.0.1:8080 http://example.com/      # plain HTTP
curl -v -x http://127.0.0.1:8080 https://example.com/     # CONNECT tunnel
curl http://127.0.0.1:9090/metrics
```

If your shell sets `no_proxy` to include `127.0.0.1`, curl will bypass the proxy; unset it when testing.
Local origins need `--allow-private --http-port <port>` because private addresses are blocked by default.
All flags and config keys: `docs/configuration.md`.

## Docker and Kubernetes

`docker/Dockerfile` (non-root, multi-stage), `docker-compose.yml` (proxy, Prometheus, Grafana, a sample origin)
and `deploy/k8s/proxy.yaml` are provided. **They have not been run on a real Docker daemon or cluster.**

## Testing

`docs/testing.md` covers unit, end-to-end (both engines), sanitizer, fuzz and coverage runs.
Last results in the development sandbox: 261/261 tests pass normally, under ASan+UBSan+LSan and under TSan
(the count at the time of those runs was 259; the 2 tests added afterward passed in the normal build only).
Each fuzz target ran for 25 s with no crashes; that is a smoke test, not a fuzzing campaign.

## Benchmarks

Measured in a **2-core shared sandbox** (origin, load generators and proxy on the same cores), so only the
*comparison* is meaningful, not the absolute figures. Full method and caveats: `docs/performance.md`.

| Scenario | epoll req/s | thread pool req/s |
|---|---:|---:|
| warm_keepalive (cache hits, persistent connections) | 45,391 | 9,860 |
| warm_newconn (cache hits, new connection each time) | 10,983 | 10,870 |
| cold (every request reaches origin) | 26,891 | 5,079 |
| mixed (~80% repeats) | 45,197 | 9,886 |

![benchmark](docs/benchmark.png)

Read it carefully: the large gaps come from keep-alive and upstream pooling, which thread mode lacks. With a new
connection per request (`warm_newconn`) the two engines are within about 1%. Where epoll is clearly better is
many idle connections (`idle_1000`: thread-pool p99 about 8 s). Re-run on your own hardware before quoting anything.

## Limitations

- No TLS termination or upstream certificate verification; HTTPS is tunnelled only (ADR 0005).
- No HTTP/2 or HTTP/3; request bodies are buffered up to a limit, not streamed.
- Thread mode closes the connection after every response.
- In-memory cache only; no disk tier.
- No OpenTelemetry tracing, no per-user bandwidth shaping.
- DNS uses a `getaddrinfo` worker pool with a cache, not an async resolver library.
- Not tested against public websites or under a long soak; CI, Docker and Kubernetes files are unexecuted.
- No results yet against Squid, HAProxy, NGINX or Envoy (`benchmarks/compare/` is incomplete scaffolding).

## Repository map

`include/`, `src/` (modules), `tests/`, `fuzz/`, `benchmarks/`, `config/`, `deploy/`, `docker/`, `docs/`.
See `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`, `ROADMAP.md`. Licensed MIT.
