# ADR 0005: No TLS termination or interception

Status: accepted

## Context and decision

**Decision.** HTTPS is supported only as an opaque CONNECT tunnel. The proxy does not terminate
TLS, intercept traffic, or verify upstream certificates, and reverse-proxy backends are plain
HTTP.

**Why.** Interception needs a CA trust model and careful certificate handling that is a project
in itself, and a half-done version is worse than none. Run TLS termination in front (NGINX,
HAProxy, a cloud load balancer) when needed. Tracked in `ROADMAP.md`.
