#!/usr/bin/env python3
"""One load-generator process. Several of these run in parallel (see load_test.py) so that the
generator is not the bottleneck. Prints one JSON object on stdout: counts and raw latencies.

Speaks just enough HTTP/1.1 over asyncio streams to drive a forward proxy.
"""
import argparse
import asyncio
import json
import random
import time


async def read_response(reader):
    """Returns (status, server_will_close)."""
    head = await reader.readuntil(b"\r\n\r\n")
    status = int(head.split(b" ", 2)[1])
    lower = head.lower()
    if b"transfer-encoding: chunked" in lower:
        while True:
            size = int((await reader.readline()).strip().split(b";")[0], 16)
            if size == 0:
                await reader.readuntil(b"\r\n")
                break
            await reader.readexactly(size + 2)
    else:
        marker = b"content-length:"
        idx = lower.find(marker)
        if idx >= 0:
            n = int(lower[idx + len(marker): lower.find(b"\r\n", idx)].strip())
            if n:
                await reader.readexactly(n)
    return status, b"connection: close" in lower


def make_request(args, n: int) -> bytes:
    if args.workload == "cold":
        path = f"/unique/{args.seed}-{n}"
    elif args.workload == "mixed":
        path = f"/unique/{args.seed}-{n}" if random.random() < 0.2 else "/small"
    elif args.workload == "large":
        path = "/large"
    elif args.workload == "nocache":
        path = "/nocache"
    else:
        path = "/small"
    host = f"{args.origin_host}:{args.origin_port}"
    conn = "keep-alive" if args.keepalive else "close"
    return f"GET http://{host}{path} HTTP/1.1\r\nHost: {host}\r\nConnection: {conn}\r\n\r\n".encode()


async def worker(args, deadline, stats):
    reader = writer = None
    n = 0
    while time.perf_counter() < deadline:
        n += 1
        start = time.perf_counter()
        try:
            if writer is None:
                reader, writer = await asyncio.wait_for(
                    asyncio.open_connection(args.proxy_host, args.proxy_port), 5)
            uid = stats["issued"]  # unique across this generator: no two requests share a cold URL
            stats["issued"] += 1
            writer.write(make_request(args, uid))
            await writer.drain()
            status, server_closes = await asyncio.wait_for(read_response(reader), 30)
            stats["lat"].append(time.perf_counter() - start)
            stats["status"][status] = stats["status"].get(status, 0) + 1
            if not args.keepalive or server_closes:  # honour the server's decision to close (thread-pool mode always does)
                writer.close()
                writer = None
        except Exception as e:  # noqa: BLE001 - every failure is a data point
            stats["errors"] += 1
            stats["error_kinds"][type(e).__name__] = stats["error_kinds"].get(type(e).__name__, 0) + 1
            if writer:
                writer.close()
            writer = None
            await asyncio.sleep(0.01)
        if args.think_ms:
            await asyncio.sleep(args.think_ms / 1000)
    if writer:
        writer.close()


async def idle_connections(args, stats):
    """Open idle connections and keep them for the run: measures per-connection cost."""
    held = []
    for _ in range(args.idle):
        try:
            r, w = await asyncio.open_connection(args.proxy_host, args.proxy_port)
            held.append(w)
        except Exception:  # noqa: BLE001
            stats["errors"] += 1
    await asyncio.sleep(args.duration)
    for w in held:
        w.close()


async def main(args):
    stats = {"lat": [], "status": {}, "errors": 0, "error_kinds": {}, "issued": 0}
    random.seed(args.seed)
    deadline = time.perf_counter() + args.duration
    tasks = [asyncio.create_task(worker(args, deadline, stats)) for _ in range(args.connections)]
    if args.idle:
        tasks.append(asyncio.create_task(idle_connections(args, stats)))
    t0 = time.perf_counter()
    await asyncio.gather(*tasks)
    stats["elapsed"] = time.perf_counter() - t0
    print(json.dumps(stats))


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--proxy-host", default="127.0.0.1")
    ap.add_argument("--proxy-port", type=int, required=True)
    ap.add_argument("--origin-host", default="127.0.0.1")
    ap.add_argument("--origin-port", type=int, required=True)
    ap.add_argument("--connections", type=int, default=16)
    ap.add_argument("--duration", type=float, default=5)
    ap.add_argument("--workload", choices=["warm", "cold", "mixed", "large", "nocache"], default="warm")
    ap.add_argument("--keepalive", action="store_true")
    ap.add_argument("--think-ms", type=int, default=0)
    ap.add_argument("--idle", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    asyncio.run(main(ap.parse_args()))
