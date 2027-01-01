# Roadmap

Things that are deliberately not in 2.0, roughly in the order they would be worth doing.

- **TLS**: client-side termination and verified upstream TLS (OpenSSL is already linked for
  hashing; the work is integrating non-blocking TLS into the reactor state machine).
- **HTTP/2** on the client side (nghttp2).
- **Streaming request bodies** instead of buffering them (bounded today by `limits.max_body_bytes`).
- **Per-user bandwidth shaping.**
- **OpenTelemetry tracing** (request IDs and W3C `traceparent` pass-through exist today).
- **Disk cache tier** behind the in-memory cache.
- **io_uring** backend, benchmarked against epoll before any claim is made.
- **c-ares** for true asynchronous DNS; today `getaddrinfo` runs on a small worker pool.
- **Long soak test** (24 h) and published head-to-head results against Squid, HAProxy,
  NGINX and Envoy (`benchmarks/compare/` has the configs to run them).
- **Helm chart** (plain Kubernetes manifests exist in `deploy/k8s`).
