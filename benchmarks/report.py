#!/usr/bin/env python3
"""Render results JSON files as a Markdown table (so numbers in docs are pasted by a script,
never typed by hand).   python3 benchmarks/report.py a.json b.json"""
import json
import sys

docs = [json.load(open(p)) for p in sys.argv[1:]]
scenarios = [r["scenario"] for r in docs[0]["results"]]
print("| Scenario | Mode | req/s | p50 ms | p95 ms | p99 ms | errors | cache hit ratio | proxy CPU % of 1 core | peak RSS MiB |")
print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|")
for s in scenarios:
    for d in docs:
        r = next((x for x in d["results"] if x["scenario"] == s), None)
        if not r:
            continue
        l = r["latency_ms"]
        hit = "n/a" if r["cache_hit_ratio"] is None else f'{r["cache_hit_ratio"]:.2f}'
        print(f'| {s} | {d["meta"].get("label", d["meta"]["io"])} | {r["throughput_rps"]:,.0f} | {l["p50"]} | {l["p95"]} | {l["p99"]} | '
              f'{r["errors"]} | {hit} | {r["proxy_cpu_percent_of_one_core"]} | {r["proxy_peak_rss_mib"]} |')
