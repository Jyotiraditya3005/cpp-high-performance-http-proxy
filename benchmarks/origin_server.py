#!/usr/bin/env python3
"""Controlled HTTP origin for benchmarks. Runs as its own process so that the load generator,
the proxy and the origin never share a Python interpreter.

Paths:
  /small          200 bytes, Cache-Control: max-age=60 (cacheable)
  /large          1 MiB, cacheable
  /nocache        200 bytes, Cache-Control: no-store
  /unique/<n>     200 bytes, cacheable, distinct URL per n (cold-cache traffic)
  /delay/<ms>     200 bytes after a sleep
"""
import argparse
import asyncio
import sys

BODIES = {"small": b"x" * 200, "large": b"y" * (1 << 20)}


def response(body: bytes, cache: str, keep_alive: bool) -> bytes:
    head = (
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
        f"Content-Length: {len(body)}\r\nCache-Control: {cache}\r\n"
        f"Connection: {'keep-alive' if keep_alive else 'close'}\r\n\r\n"
    )
    return head.encode() + body


async def handle(reader, writer):
    try:
        while True:
            head = await reader.readuntil(b"\r\n\r\n")
            line = head.split(b"\r\n", 1)[0].decode("latin1").split()
            path = line[1] if len(line) > 1 else "/"
            keep = b"connection: close" not in head.lower()
            cache = "max-age=60"
            if path.startswith("/large"):
                body = BODIES["large"]
            elif path.startswith("/nocache"):
                body, cache = BODIES["small"], "no-store"
            elif path.startswith("/delay/"):
                await asyncio.sleep(int(path.split("/")[2]) / 1000)
                body, cache = BODIES["small"], "no-store"
            else:
                body = BODIES["small"]
            writer.write(response(body, cache, keep))
            await writer.drain()
            if not keep:
                break
    except (asyncio.IncompleteReadError, ConnectionError, asyncio.LimitOverrunError):
        pass
    finally:
        writer.close()


async def main(port: int):
    server = await asyncio.start_server(handle, "127.0.0.1", port, backlog=4096)
    print(f"origin listening on 127.0.0.1:{port}", flush=True)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=9000)
    args = ap.parse_args()
    try:
        asyncio.run(main(args.port))
    except KeyboardInterrupt:
        sys.exit(0)
