# Testing

```bash
cmake --preset ci && cmake --build build-ci -j"$(nproc)"
ctest --test-dir build-ci --output-on-failure
```

`REQUIRE_TESTS=ON` (used by the `ci` preset) makes configuration fail if GoogleTest is missing,
so the suite cannot be skipped by accident.

## What is covered

| Suite | Kind | What it checks |
|---|---|---|
| `test_parser` | unit | Request parsing, incremental feeding, CONNECT framing, smuggling shapes, chunked decoder, header helpers |
| `test_response_parser` | unit | Status line/version validation, framing, interim responses, truncation, malformed chunks |
| `test_cache` | unit | Cache-Control parsing (including quoted values), storability rules, freshness/Age, LRU, Vary, invalidation, sweep, sharding, coalescing |
| `test_config` | unit | TOML subset, schema validation, environment overrides, safety refusals |
| `test_security` | unit | Address policy, CIDR, metadata block, rate limiters, PBKDF2 auth |
| `test_gateway` | unit | ACLs, roles, routing, all five balancing algorithms, health, circuit breaker, retry budget, reload |
| `test_thread_pool` | unit | Bounded queue, shutdown, worker detach |
| `test_proxy` | end-to-end | Real proxy on loopback against scripted origins, each case in both I/O modes; keep-alive, pipelining, pooling, WebSocket, CONNECT, caching, coalescing, drain, slowloris, reverse proxy failover |

Defects from the external review each have a regression test, named in `CHANGELOG.md` order:
missing/duplicate Host, CONNECT framing, malformed upstream chunks, invalid upstream version,
`only-if-cached`, quoted `max-age="0"`, head-sent tracking, hop-by-hop handling.

## Sanitizers

```bash
cmake --preset asan && cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
cmake --preset tsan && cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure
```

## Fuzzing (Clang)

```bash
cmake --preset fuzz && cmake --build build-fuzz -j
./build-fuzz/fuzz_request_parser -max_total_time=60 fuzz/corpus/request
```

Targets: `request_parser`, `response_parser`, `chunked`, `toml`, `cache_control`.

## Static analysis and coverage

```bash
cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON && run-clang-tidy -p build 'src/.*\.cpp'
cppcheck --enable=warning,performance,portability -Iinclude -q src
cmake --preset coverage && cmake --build build-cov -j && ctest --test-dir build-cov && lcov --capture --directory build-cov -o cov.info
```
