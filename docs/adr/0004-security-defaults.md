# ADR 0004: Security defaults

Status: accepted

## Context and decision

**Decision.** Bind to 127.0.0.1. Allow CONNECT only to port 443. Block loopback, private,
link-local, reserved and cloud-metadata addresses, and re-check the *resolved* IP after DNS to
resist rebinding (IPv4-mapped IPv6 addresses are unmapped first). Limits on header size, body
size, connections per IP and total, idle and header timeouts. Refuse to start bound to a
non-loopback address with no authentication unless `security.allow_unauthenticated_bind` is set.
Metadata addresses stay blocked even when private ranges are allowed for testing.

**Consequences.** Local testing needs `--allow-private`. The defaults are safe to forget.
