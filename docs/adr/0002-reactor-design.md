# ADR 0002: Reactor design: inbox and continuations

Status: accepted

## Context and decision

Blocking work (DNS, PBKDF2 password verification) must never run on a reactor thread.

**Decision.** Such work runs on a small `Workers` pool. A job captures a `weak_ptr` to the
reactor's `Inbox` (an eventfd-backed queue) and posts its result there. The reactor resumes the
connection via a continuation that re-checks a per-connection sequence number and the expected
state, so a result that arrives after the connection closed or moved on is dropped safely.
Connections are identified by tags `(id << 2) | kind` instead of raw pointers, so a stale epoll
event cannot dereference freed memory. Timers are a lazy-deletion min-heap.

**Consequences.** No use-after-free on late results (covered by tests and ASan/TSan runs).
The cost is bookkeeping: every asynchronous step needs a state check.
