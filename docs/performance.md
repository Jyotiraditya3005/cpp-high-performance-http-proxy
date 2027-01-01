# Performance

**Read this first.** Every number below was measured in a *two-core shared sandbox* where the
origin server, both load generators and the proxy all ran on the same two cores. They are useful
for comparing the two I/O modes with each other under identical conditions, and for catching
regressions. They are **not** absolute capacity figures and must not be quoted as such.
Re-run the benchmark on your own hardware before putting any number anywhere.

## Reproduce

```bash
python3 benchmarks/load_test.py --io epoll   --duration 8 --out benchmarks/results/epoll.json
python3 benchmarks/load_test.py --io threads --duration 8 --out benchmarks/results/threads.json
python3 benchmarks/report.py benchmarks/results/epoll.json benchmarks/results/threads.json   # Markdown table
python3 benchmarks/plot.py   benchmarks/results/epoll.json benchmarks/results/threads.json --out docs/benchmark.png
```

`load_test.py` starts a local origin (`origin_server.py`), starts the proxy binary as a separate
process, runs N independent load-generator processes (`loadgen.py`, asyncio) and records the
proxy's CPU time and peak RSS from `/proc`. Each run writes JSON including the machine it ran on.

## Method

- 2 generator processes x 16 connections each, 8 s per scenario, after a warm-up.
- Scenarios: `warm_keepalive` (cache hits, persistent connections), `warm_newconn` (cache hits,
  a new TCP connection per request), `cold` (every URL unique, so every request reaches the
  origin), `mixed` (about 80% repeated URLs), `nocache_passthrough` (origin sends `no-store`),
  `large_1mib` (1 MiB bodies), `idle_1000` (1000 idle connections held open while the load runs).
- Latency is measured per request in the generator. p95/p99 come from all samples, not from
  averages of averages.
- Errors are counted and printed. Any scenario with errors is not a valid throughput figure.

## Results (2 shared cores, sandbox, 8 s per scenario)

| Scenario | Mode | req/s | p50 ms | p95 ms | p99 ms | errors | cache hit ratio | proxy CPU % of 1 core | peak RSS MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| warm_keepalive | epoll | 45,391 | 0.517 | 2.188 | 4.123 | 0 | 1.00 | 72.9 | 6.5 |
| warm_keepalive | thread pool | 9,860 | 2.869 | 5.237 | 6.046 | 0 | 1.00 | 55.0 | 7.3 |
| warm_newconn | epoll | 10,983 | 2.723 | 4.834 | 6.583 | 0 | 1.00 | 51.8 | 10.1 |
| warm_newconn | thread pool | 10,870 | 2.806 | 3.864 | 5.194 | 0 | 1.00 | 56.5 | 7.3 |
| cold | epoll | 26,891 | 1.085 | 2.067 | 3.096 | 0 | 0.00 | 83.9 | 87.0 |
| cold | thread pool | 5,079 | 6.081 | 9.672 | 11.626 | 0 | 0.00 | 58.1 | 53.9 |
| mixed | epoll | 45,197 | 0.594 | 1.742 | 2.732 | 0 | 0.82 | 73.5 | 87.9 |
| mixed | thread pool | 9,886 | 3.015 | 4.812 | 5.982 | 0 | 0.90 | 57.2 | 62.7 |
| nocache_passthrough | epoll | 32,252 | 0.939 | 1.697 | 2.34 | 0 | 0.00 | 67.5 | 87.9 |
| nocache_passthrough | thread pool | 5,602 | 5.562 | 8.613 | 10.245 | 0 | 0.00 | 53.4 | 62.9 |
| large_1mib | epoll | 1,979 | 15.833 | 24.633 | 32.938 | 0 | 1.00 | 80.9 | 122.9 |
| large_1mib | thread pool | 1,618 | 19.435 | 23.011 | 26.247 | 0 | 1.00 | 52.7 | 96.9 |
| idle_1000 | epoll | 46,871 | 0.45 | 2.384 | 4.383 | 0 | 1.00 | 72.9 | 119.9 |
| idle_1000 | thread pool | 37 | 2.608 | 8109.666 | 8112.093 | 0 | 1.00 | 1.2 | 96.9 |

![benchmark](benchmark.png)

Raw data: `benchmarks/results/sandbox-2cpu-epoll.json`, `benchmarks/results/sandbox-2cpu-threads.json`.
"proxy CPU %" is CPU time divided by wall time, so 100 means one full core.

## What the numbers do and do not say

- **Persistent connections.** The epoll engine handles a keep-alive client at roughly 4.6x the
  thread-pool rate here. The thread-pool engine is a deliberately simple reference
  implementation that serves one request per connection and closes it, so every request pays
  for a TCP handshake. `warm_newconn` removes that difference: both modes make a new
  connection per request and come out within about 1% of each other (10,983 vs 10,870 req/s),
  so on that workload neither architecture is faster on this machine.
- **Cold and pass-through.** These need an upstream connection per request in thread mode
  (no upstream pool), while epoll reuses pooled origin connections. That is the gap in `cold`
  and `nocache_passthrough`, and it comes from the pool, not from epoll as such.
- **idle_1000.** With 1000 idle connections, thread mode has only its configured worker threads,
  so connections queue behind idle ones and p99 reaches about 8 s. epoll is unaffected.
  This is the real architectural difference between the two modes.
- **Memory.** Peak RSS is in the table. It rose from about 7-10 MiB in the warm scenarios to
  about 88 MiB in `cold`/`mixed` (cache filling with unique entries) and about 120 MiB with 1 MiB
  bodies or 1000 idle connections. Only the peak was recorded, so this does not separate cache
  contents from per-connection buffers.
- **CPU.** Neither mode saturates the proxy's core in every scenario because the load
  generators compete for the same two cores. A dedicated load-generation host is needed for
  a saturation test.

## Not measured

- Comparison against Squid, HAProxy, NGINX or Envoy (`benchmarks/compare/` holds scaffolding
  that runs them if installed; no results exist yet).
- A long soak test (memory growth over 24 h).
- Throughput on a separate load-generator machine, or over a real network.
- HTTPS CONNECT tunnel throughput.

## Regression check

`benchmarks/check_regression.py` compares a fresh run with `benchmarks/baseline.json` and fails
on a drop of more than a configurable percentage. The committed baseline comes from the sandbox
above; CI runners differ, so the CI job is a smoke test with wide tolerance. Regenerate the
baseline on the machine you care about.
