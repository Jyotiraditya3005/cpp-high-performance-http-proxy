# ADR 0001: Multi-reactor epoll with SO_REUSEPORT

Status: accepted

## Context and decision

We need one design that scales past a single core without a thread per connection.

**Decision.** N reactor threads, each with its own epoll instance and its own listening socket
bound with `SO_REUSEPORT`, so the kernel spreads incoming connections and no accept lock or
shared queue exists. Each connection lives on exactly one reactor for its whole life, so
connection state needs no locking. Level-triggered epoll is used because it is harder to get
wrong than edge-triggered and the measured cost was not a bottleneck.

**Consequences.** Shared state (cache, limiter, metrics) is the only cross-thread surface and
is sharded or atomic. `SO_REUSEPORT` hashes by 4-tuple, so load can be uneven with few
connections. The thread-pool mode stays as a reference implementation and a baseline.
