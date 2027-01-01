# Contributing

## Build and test

```bash
cmake --preset ci && cmake --build build-ci -j"$(nproc)"
ctest --test-dir build-ci --output-on-failure
```

Before sending a change, also run the sanitizer presets. Concurrency bugs only show up there:

```bash
cmake --preset asan && cmake --build build-asan -j && ctest --test-dir build-asan --output-on-failure
cmake --preset tsan && cmake --build build-tsan -j && ctest --test-dir build-tsan --output-on-failure
```

## Rules of the road

- **Every bug fix gets a regression test** that fails without the fix.
- **Protocol parsers are security-critical.** A change under `request_parser`, `response_parser`
  or `chunked` needs tests for the malformed inputs it touches, and the matching fuzz target
  (`fuzz/`) must still run clean for a minute.
- **Never block the event loop.** Anything that can block (DNS, password hashing, disk) runs on
  `Workers` and returns through the reactor's inbox. See `docs/adr/0002-reactor-design.md`.
- **Never log credentials, cookies or query strings.** Use `log::audit` for security events.
- **No invented numbers.** Benchmark claims in docs must come from `benchmarks/load_test.py`
  output that you commit alongside (`docs/performance.md` says how results are recorded).
- New configuration keys need validation, a line in `docs/configuration.md`, and an example.

## Style

C++20, `-Wall -Wextra -Wpedantic` clean (CI uses `-Werror`). `.clang-format` and `.clang-tidy`
are provided; the tree has not been mass-reformatted, so keep diffs to the code you change.

## Commit messages

Imperative mood, one logical change per commit, reference the issue if there is one.
