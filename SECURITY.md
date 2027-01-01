# Security policy

## Reporting a vulnerability

Please do not open a public issue for security problems. Use GitHub's private vulnerability
reporting ("Security" tab, "Report a vulnerability") on this repository, and include:

- what you found and the impact you expect,
- a minimal request sequence or configuration that reproduces it,
- the commit or release you tested.

You can expect an acknowledgement within a few days. This is a personal project maintained in
spare time, so there is no guaranteed fix window, but security reports come first.

## Supported versions

Only the latest release on `main` receives fixes.

## Scope and threat model

The threat model, and what the proxy deliberately does not defend against, is in
[docs/threat-model.md](docs/threat-model.md). In short: the defaults assume the proxy is
reachable only from a trusted network; a non-loopback bind for a forward proxy is refused
unless authentication is on (or you opt out explicitly); TLS is not terminated; and the
admin listener has no authentication, so it binds to loopback by default.

## Hardening checklist for operators

1. Keep `server.bind` on loopback, or enable `security.require_auth` and restrict clients at
   the network layer.
2. Leave `security.allow_private = false` unless you are testing.
3. Keep `security.connect_ports` minimal (443 by default).
4. Put the admin listener on a private interface; never publish it.
5. Run as a non-root user with a read-only filesystem (the provided Dockerfile and Kubernetes
   manifest do this).
6. Set `limits.max_conns_per_ip`, `limits.rate_rps_per_ip` and `limits.memory_mb` for your load.
