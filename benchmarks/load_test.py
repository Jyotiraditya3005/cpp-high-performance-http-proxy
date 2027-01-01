#!/usr/bin/env python3
"""Benchmark driver: starts an origin process, the proxy, and several load-generator
processes, then records throughput, latency percentiles, cache hit ratio, CPU and RSS of the
proxy, and writes everything to a JSON file.

    python3 benchmarks/load_test.py --proxy build/http_proxy --out results.json
    python3 benchmarks/load_test.py --scenarios warm_keepalive,cold --io epoll --duration 10

Nothing here invents numbers: every figure comes from this run on this machine. Results from
a shared or tiny machine are not representative; the JSON records the core count so the
context travels with the numbers.
"""
import argparse
import json
import os
import platform
import signal
import statistics
import subprocess
import tempfile
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))

SCENARIOS = {
    # name: (workload, keepalive, extra loadgen args)
    "warm_keepalive": ("warm", True, []),
    "warm_newconn": ("warm", False, []),
    "cold": ("cold", True, []),
    "mixed": ("mixed", True, []),
    "nocache_passthrough": ("nocache", True, []),
    "large_1mib": ("large", True, []),
    "idle_1000": ("warm", True, ["--idle", "1000"]),
}


def percentile(sorted_values, p):
    if not sorted_values:
        return None
    k = min(len(sorted_values) - 1, int(round(p / 100 * (len(sorted_values) - 1))))
    return sorted_values[k]


def proc_stats(pid):
    """(cpu_seconds, rss_bytes, open_fds) for a process, from /proc."""
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    ticks = int(fields[11]) + int(fields[12])
    cpu = ticks / os.sysconf("SC_CLK_TCK")
    rss = 0
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                rss = int(line.split()[1]) * 1024
    try:
        fds = len(os.listdir(f"/proc/{pid}/fd"))
    except OSError:
        fds = 0
    return cpu, rss, fds


def scrape(admin_port):
    try:
        text = urllib.request.urlopen(f"http://127.0.0.1:{admin_port}/metrics", timeout=2).read().decode()
    except Exception:  # noqa: BLE001
        return {}
    out = {}
    for line in text.splitlines():
        if line and not line.startswith("#") and "{" not in line:
            name, _, value = line.partition(" ")
            out[name] = float(value)
    return out


def wait_port(port, timeout=10):
    import socket
    end = time.time() + timeout
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def run_scenario(args, name, origin_port, proxy_port, admin_port, proxy_pid):
    workload, keepalive, extra = SCENARIOS[name]
    procs = []
    before = scrape(admin_port)
    cpu0, _, _ = proc_stats(proxy_pid)
    peak_rss = peak_fds = 0
    t0 = time.time()
    for i in range(args.generators):
        cmd = [sys.executable, os.path.join(HERE, "loadgen.py"), "--proxy-port", str(proxy_port),
               "--origin-port", str(origin_port), "--connections", str(args.connections),
               "--duration", str(args.duration), "--workload", workload, "--seed", str(i + 1)]
        if keepalive:
            cmd.append("--keepalive")
        cmd += extra
        # Output goes to a file, not a pipe: a full pipe would block the generator before it exits.
        out = tempfile.TemporaryFile(mode="w+")
        procs.append((subprocess.Popen(cmd, stdout=out, text=True), out))
    while any(p.poll() is None for p, _ in procs):
        _, rss, fds = proc_stats(proxy_pid)
        peak_rss, peak_fds = max(peak_rss, rss), max(peak_fds, fds)
        time.sleep(0.2)
    elapsed = time.time() - t0
    cpu1, _, _ = proc_stats(proxy_pid)
    after = scrape(admin_port)

    lat, status, errors, kinds = [], {}, 0, {}
    for _, out in procs:
        out.seek(0)
        data = json.loads(out.read() or "{}")
        out.close()
        lat += data.get("lat", [])
        errors += data.get("errors", 0)
        for k, v in data.get("status", {}).items():
            status[k] = status.get(k, 0) + v
        for k, v in data.get("error_kinds", {}).items():
            kinds[k] = kinds.get(k, 0) + v
    lat.sort()
    hits = after.get("proxy_cache_hits_total", 0) - before.get("proxy_cache_hits_total", 0)
    misses = after.get("proxy_cache_misses_total", 0) - before.get("proxy_cache_misses_total", 0)
    total = len(lat)
    return {
        "scenario": name,
        "requests": total,
        "errors": errors,
        "error_kinds": kinds,
        "status": status,
        "duration_s": round(elapsed, 2),
        "throughput_rps": round(total / args.duration, 1),
        "latency_ms": {
            "mean": round(statistics.fmean(lat) * 1000, 3) if lat else None,
            "p50": round(percentile(lat, 50) * 1000, 3) if lat else None,
            "p95": round(percentile(lat, 95) * 1000, 3) if lat else None,
            "p99": round(percentile(lat, 99) * 1000, 3) if lat else None,
            "max": round(lat[-1] * 1000, 3) if lat else None,
        },
        "cache_hit_ratio": round(hits / (hits + misses), 4) if (hits + misses) else None,
        "proxy_cpu_percent_of_one_core": round((cpu1 - cpu0) / args.duration * 100, 1),
        "proxy_peak_rss_mib": round(peak_rss / 2**20, 1),
        "proxy_peak_fds": peak_fds,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--proxy", default=os.path.join(HERE, "..", "build", "http_proxy"))
    ap.add_argument("--io", choices=["epoll", "threads"], default="epoll")
    ap.add_argument("--reactors", type=int, default=0)
    ap.add_argument("--scenarios", default="warm_keepalive,warm_newconn,cold,mixed,nocache_passthrough,large_1mib")
    ap.add_argument("--duration", type=float, default=5)
    ap.add_argument("--generators", type=int, default=2, help="load-generator processes")
    ap.add_argument("--connections", type=int, default=16, help="connections per generator")
    ap.add_argument("--out", default="results.json")
    ap.add_argument("--origin-port", type=int, default=19000)
    ap.add_argument("--proxy-port", type=int, default=18080)
    ap.add_argument("--admin-port", type=int, default=19090)
    args = ap.parse_args()

    origin = subprocess.Popen([sys.executable, os.path.join(HERE, "origin_server.py"), "--port", str(args.origin_port)],
                              stdout=subprocess.DEVNULL)
    proxy_cmd = [args.proxy, "--io", args.io, "--port", str(args.proxy_port), "--admin-port", str(args.admin_port),
                 "--allow-private", "--http-port", str(args.origin_port), "--quiet",
                 "--max-connections", "20000"]
    if args.reactors:
        proxy_cmd += ["--reactors", str(args.reactors)]
    env = dict(os.environ, PROXY_LIMITS_MAX_CONNS_PER_IP="0", PROXY_LIMITS_MEMORY_MB="2048")
    proxy = subprocess.Popen(proxy_cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    results = []
    try:
        if not (wait_port(args.origin_port) and wait_port(args.proxy_port)):
            sys.exit("origin or proxy did not start")
        for name in args.scenarios.split(","):
            if name not in SCENARIOS:
                sys.exit(f"unknown scenario {name}; choose from {', '.join(SCENARIOS)}")
            print(f"== {name} ({args.io})", flush=True)
            r = run_scenario(args, name, args.origin_port, args.proxy_port, args.admin_port, proxy.pid)
            print(f"   {r['throughput_rps']} req/s  p50 {r['latency_ms']['p50']} ms  p99 {r['latency_ms']['p99']} ms  "
                  f"errors {r['errors']}  hit ratio {r['cache_hit_ratio']}", flush=True)
            results.append(r)
    finally:
        for p in (proxy, origin):
            p.send_signal(signal.SIGTERM)
        for p in (proxy, origin):
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()

    doc = {
        "meta": {
            "io": args.io,
            "reactors": args.reactors or "auto",
            "generators": args.generators,
            "connections_per_generator": args.connections,
            "duration_s": args.duration,
            "cpu_count": os.cpu_count(),
            "platform": platform.platform(),
            "python": platform.python_version(),
            "note": "Origin, load generators and proxy share this machine. Treat results as relative, not absolute.",
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        },
        "results": results,
    }
    with open(args.out, "w") as f:
        json.dump(doc, f, indent=2)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
