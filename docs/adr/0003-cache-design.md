# ADR 0003: Cache design

Status: accepted

## Context and decision

**Decision.** An in-memory, sharded LRU keyed by method plus normalised URL, with `Vary`
variants per key, validation (`ETag`, `Last-Modified`, 304), `Age`, stale retention and request
coalescing (concurrent misses for one key wait for a single origin fetch). Only explicit
freshness is honoured: no heuristic freshness from `Last-Modified`. Responses with
`Set-Cookie`, `private`, `no-store` or `Vary: *` are not stored; requests with `Authorization`
are stored only for `public`, `s-maxage` or `must-revalidate` responses.

**Why conservative.** A shared cache that serves one user's response to another is a security
bug, while a missed cache opportunity only costs latency.

**Consequences.** Lower hit ratio than a heuristic cache on origins that omit freshness
headers. A hit-for-pass marker stops coalescing from serialising uncacheable URLs.
