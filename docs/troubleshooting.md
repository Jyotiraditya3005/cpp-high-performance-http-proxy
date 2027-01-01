# Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| `curl` ignores the proxy for `127.0.0.1` | `no_proxy` in the environment | `unset no_proxy NO_PROXY` or pass `--noproxy ''` |
| `403 Port Not Allowed` for an HTTP URL | Plain HTTP only to `security.http_ports` (80) | Add the port (`--http-port 8081` or config) |
| `403 CONNECT Port Not Allowed` | CONNECT only to `security.connect_ports` (443) | Add the port if you really need it |
| `403 Destination Not Allowed` for a local server | Loopback/private destinations are blocked | `--allow-private` for local testing only |
| `407` on every request | `require_auth` with no/invalid `Proxy-Authorization` | `curl -U user:pass -x ...`; create the hash with `--hash-password` |
| `429 Too Many Authentication Failures` | Failure rate limit per client address | Wait (`Retry-After`) or raise `auth_failures_per_min` |
| `429 Too Many Connections` | `limits.max_conns_per_ip` | Raise it, or fix a client leaking connections |
| `503` on all requests | `server.max_connections`, `limits.memory_mb`, draining, or (reverse mode) no healthy backend | `/metrics`: `proxy_connections_rejected_total`, `proxy_overload_rejected_total`, `proxy_backend_up` |
| `502` from a working origin | Origin sends an invalid status line or chunk framing | Check with `curl -v` directly; the proxy logs `request_id` |
| `504` | `timeouts.upstream_header_ms` or `connect_ms` exceeded | Raise the timeout or fix the origin |
| `error: configuration ...` at start | Unknown key, wrong type, refused bind | The message names the key and line |
| Refuses `0.0.0.0` bind | Open forward proxy protection | Enable `security.require_auth`, or set `allow_unauthenticated_bind` knowingly |
| `Too many open files` | `ulimit -n` too low for `max_connections` | Raise the limit (compose file sets 65536) |
| Cache never hits | Origin sends no explicit freshness (`max-age`, `s-maxage`, `Expires`), sends `Set-Cookie`, `private`, `no-store`, or the request has `Authorization` | `X-Cache` response header shows `MISS`/`HIT`/`REVALIDATED`; the proxy does not guess freshness |
| `/metrics` unreachable | Admin listener is loopback-only by default | `admin.bind`, and never expose it publicly |
| Reload ignored | Bind/port/io/mode/reactors need a restart | The log says which fields were ignored |

Every response carries `X-Request-ID`; the same ID appears in the access log and audit events.
