# Threat model

## Assets
The network position of the proxy (what it can reach that its clients cannot), the credentials
it verifies, the integrity of cached content, and its own availability.

## Trust boundaries
1. **Client → proxy.** Untrusted input: everything in the request.
2. **Proxy → origin.** Untrusted input: everything in the response.
3. **Operator → proxy.** The configuration file and environment are trusted but validated.
4. **Admin listener.** Unauthenticated; must be unreachable by untrusted parties.

## Threats and mitigations

| Threat | Mitigation | Test |
|---|---|---|
| **Open proxy abuse** | Loopback bind by default; non-loopback forward proxy refused unless authentication is enabled or explicitly opted out; port allow-lists (80 / 443) | `Config.RefusesOpenForwardProxyOnPublicBind`, `Gateway.AllowsOnlyConfiguredPorts` |
| **SSRF to internal services** | Loopback, private, link-local, CGNAT, multicast, reserved and documentation ranges blocked; IPv4-mapped IPv6 judged as IPv4; checks apply to the addresses actually connected to | `AddressPolicy.*`, `PrivateAndLoopbackDestinationsAreBlockedByDefault` |
| **Cloud metadata theft** | 169.254.169.254, 169.254.169.124, 100.100.100.200, `fd00:ec2::254` always blocked, even with `allow_private` | `MetadataAddressIsBlockedEvenWhenPrivateIsAllowed` |
| **DNS rebinding** | Policy applied to every resolution result at connect time; the DNS cache stores raw addresses and policy is re-applied each time | `AddressPolicy.FilterAppliesToTheResolvedAddresses` |
| **Request smuggling** | One Host; CL+TE conflicts, duplicate/invalid CL, stacked or unknown transfer codings, TE on HTTP/1.0, bare-LF chunk framing all rejected; origin responses validated the same way | `RequestParser.SmugglingShapesAreRejected`, `Chunked.*`, `ResponseParser.*` |
| **Slowloris** | Absolute header deadline, body deadline, per-IP and global connection caps, idle timeouts | `SlowlorisIsCutOffAtTheHeaderDeadline` |
| **Resource exhaustion** | Header/body limits, pipeline cap, memory budget (503), descriptor-exhaustion recovery, bounded queues, backpressure | `OversizedHeadersAndBodiesAreRejected`, `MaxConnectionsShedsLoadWith503` |
| **Credential guessing** | PBKDF2-SHA256 hashes, constant-time compare, dummy hash for unknown users, failure-only rate limit, lockout returns 429 before hashing | `GatewayAuth.*` |
| **Credential leakage** | `Proxy-Authorization` never forwarded; not logged; query strings and cookies never logged; log fields sanitised against control characters | `StripsHopByHopAndCredentialsTowardsTheOrigin` |
| **Cache poisoning / leakage** | Only GET/HEAD-derived responses with explicit freshness; never `Set-Cookie`, `private`, `no-store`, `Vary: *`; authorised requests bypass; Vary honoured; unsafe methods invalidate | `NonCacheableResponsesAreNeverStored`, `AuthorizedRequestsBypassTheCache` |
| **Forwarding loops** | `Via` token unique per process; 508 on sight | `ForwardingLoopIsDetected` |
| **Log injection** | Control characters escaped in all log fields | logger tests via JSON format |

## Explicitly out of scope (2.0)
- **TLS interception or termination.** CONNECT tunnels are opaque. Clients talk plaintext HTTP
  to the proxy, so credentials in `Proxy-Authorization` are visible on the client hop; use a
  trusted network or a TLS-terminating front.
- **Admin authentication.** Bind it to loopback or a private network.
- **Denial of service by volumetric floods** below the application layer.
- **Origin-side authentication** beyond passing headers through.
- **Hash upgrade / password policy.** Hashes are verified, not managed.
