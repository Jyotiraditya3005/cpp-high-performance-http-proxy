# Interview notes

Use these to check that you can explain the code, not to memorise answers. Each points at the
place to read. If you cannot explain a line, do not claim the feature on a resume.

## Sockets and HTTP
1. **Why loop on send/recv?** TCP is a byte stream; one call may move part of the data. `send_all`, `RequestParser::feed`.
2. **How is a response's end found?** `Content-Length`, the zero chunk, or connection close (`response_parser.cpp`). Why are close-delimited responses never cached or reused?
3. **What is request smuggling and what stops it here?** Conflicting `Content-Length`/`Transfer-Encoding` and duplicate `Host` are rejected (`request_parser.cpp`); chunk framing is strict (`chunked.cpp`, fuzzed).
4. **Hop-by-hop headers?** `Connection`, `Keep-Alive`, `Upgrade` and any header named in `Connection` are stripped per hop; WebSocket upgrades are the deliberate exception.
5. **Why does CONNECT need a port allow-list?** Otherwise the proxy becomes a generic TCP relay to any service.
6. **What happens on a 1xx, `Expect: 100-continue`, or HTTP/1.0 client?** See `take_continue()` and `connection_line()`.

## Event loop (epoll mode)
7. **Why non-blocking sockets?** One blocking call would stall every connection on that reactor.
8. **Level vs edge triggered; why level here?** Level is harder to get wrong; edge needs draining to `EAGAIN`.
9. **Why SO_REUSEPORT listeners instead of one accept thread?** No shared accept queue or lock; see ADR 0001.
10. **How does DNS or PBKDF2 avoid blocking a reactor?** `Workers` + `Inbox` (eventfd) + continuations that check `seq`; ADR 0002.
11. **How is a stale epoll event made harmless?** Tags are ids, not pointers; the lookup fails for a closed connection.
12. **Backpressure?** A 256 KiB high-water mark stops reading the other side until the writer drains.
13. **What is a lingering close and why?** Closing with unread input makes the kernel send RST, which can destroy the response the client has not read yet.
14. **What if `accept()` returns EMFILE?** A spare `/dev/null` fd is released, the pending connection accepted and dropped, the spare re-opened.
15. **Why a lazy-deletion timer heap?** Cancelling is O(1) (mark dead); stale entries are skipped on pop.

## Connections and upstream
16. **Keep-alive and pipelining order?** Responses go out in request order; `settle()` pumps pipelined input after each response.
17. **Upstream pool pitfalls?** A pooled socket may have been closed by the origin; one transparent retry on a stale connection, only for idempotent requests. Idle pooled sockets are watched in epoll so a remote close is noticed.
18. **Half-close in a tunnel?** `shutdown(SHUT_WR)` is propagated, not a full close.

## Cache (ADR 0003)
19. **Why is LRU O(1)?** Hash map of list iterators plus `list::splice`.
20. **Why shard?** One mutex would serialise every request; hits still mutate LRU order, so `shared_mutex` does not help.
21. **What does `Vary` do to the key?** A key holds variants matched on the listed request headers.
22. **What is coalescing and what is hit-for-pass?** One fetch serves concurrent misses; uncacheable URLs are marked so later requests do not queue behind each other.
23. **Why no heuristic freshness?** A wrongly cached response is worse than a miss.

## Security (ADR 0004, `docs/threat-model.md`)
24. **DNS rebinding?** The resolved IP is validated and then connected to directly; it is never resolved twice.
25. **Why are metadata addresses blocked even with `--allow-private`?** Cloud credential theft via 169.254.169.254.
26. **How are passwords stored and why is there a verify cache?** PBKDF2-HMAC-SHA256 on a worker thread; a short-lived cache avoids re-hashing every request.
27. **Proxy loops?** A `Via` header containing our own id returns 508.

## Reverse proxy
28. **Load-balancing algorithms and when each fits?** Round robin, smooth weighted RR, least connections, consistent hash, least response time.
29. **Circuit breaker states?** Closed, Open, HalfOpen with a single trial request.
30. **Why a retry budget?** Unlimited retries turn a partial outage into a retry storm.

## Testing and honesty
31. **What does each sanitizer catch that the others do not?** ASan/UBSan: memory and UB. TSan: data races.
32. **What did fuzzing find?** Write down your own answer after running `fuzz/`; the last run here found no crashes.
33. **Which numbers in `docs/performance.md` would you quote, and with what caveat?** Relative ones, with the 2-core shared-sandbox caveat.

## Exercises that make it yours
- Add a per-user bandwidth limit.
- Add a `Retry-After` header on 429/503 responses.
- Stream request bodies instead of buffering them.
- Make thread mode keep connections alive and re-run `idle_1000`.
