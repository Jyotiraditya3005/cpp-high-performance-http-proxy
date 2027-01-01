#!/usr/bin/env python3
"""Fail if a benchmark run is meaningfully slower than a stored baseline.

    python3 benchmarks/check_regression.py baseline.json current.json --tolerance 0.30

CI runners are noisy, so the default tolerance is generous; this catches accidental
order-of-magnitude regressions, not 5% drifts.
"""
import argparse
import json
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("baseline")
    ap.add_argument("current")
    ap.add_argument("--tolerance", type=float, default=0.30)
    args = ap.parse_args()
    base = {r["scenario"]: r for r in json.load(open(args.baseline))["results"]}
    cur = {r["scenario"]: r for r in json.load(open(args.current))["results"]}
    failed = False
    for name, c in cur.items():
        b = base.get(name)
        if not b:
            print(f"{name}: no baseline, skipped")
            continue
        floor = b["throughput_rps"] * (1 - args.tolerance)
        ok = c["throughput_rps"] >= floor and c["errors"] <= b["errors"] + max(5, 0.001 * c["requests"])
        print(f"{name}: {c['throughput_rps']} req/s (baseline {b['throughput_rps']}, floor {floor:.0f}), "
              f"errors {c['errors']} -> {'ok' if ok else 'REGRESSION'}")
        failed |= not ok
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
