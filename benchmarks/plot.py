#!/usr/bin/env python3
"""Draw bar charts from one or more results JSON files (e.g. epoll.json threads.json).

    python3 benchmarks/plot.py epoll.json threads.json --out docs/benchmark.png
"""
import argparse
import json
import os
import sys

try:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
except ImportError:
    sys.exit("matplotlib is required: pip install matplotlib")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("--out", default="benchmark.png")
    args = ap.parse_args()
    docs = []
    for path in args.files:
        with open(path) as f:
            d = json.load(f)
        docs.append((d["meta"].get("label") or os.path.splitext(os.path.basename(path))[0], d))
    scenarios = [r["scenario"] for r in docs[0][1]["results"]]
    fig, axes = plt.subplots(1, 3, figsize=(15, 4.5))
    width = 0.8 / len(docs)
    for ax, (title, key) in zip(axes, [("Throughput (req/s)", lambda r: r["throughput_rps"]),
                                       ("p50 latency (ms)", lambda r: r["latency_ms"]["p50"]),
                                       ("p99 latency (ms)", lambda r: r["latency_ms"]["p99"])]):
        for i, (label, d) in enumerate(docs):
            by_name = {r["scenario"]: r for r in d["results"]}
            ys = [key(by_name[s]) if s in by_name and key(by_name[s]) is not None else 0 for s in scenarios]
            ax.bar([x + i * width for x in range(len(scenarios))], ys, width, label=label)
        ax.set_title(title)
        ax.set_xticks([x + width * (len(docs) - 1) / 2 for x in range(len(scenarios))])
        ax.set_xticklabels(scenarios, rotation=30, ha="right")
        ax.spines[["top", "right"]].set_visible(False)
    axes[0].legend()
    meta = docs[0][1]["meta"]
    fig.suptitle(f"{meta['cpu_count']} CPU(s), {meta['generators']}x{meta['connections_per_generator']} connections, "
                 f"{meta['duration_s']}s per scenario", fontsize=9)
    fig.tight_layout()
    fig.savefig(args.out, dpi=150)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
