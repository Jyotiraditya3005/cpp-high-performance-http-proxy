#!/usr/bin/env bash
# Runs the same load_test scenarios against other proxies that are installed on this machine and
# skips the ones that are not. Produces one JSON per proxy in benchmarks/results/.
# Nothing here has been run for the published docs: no comparison results exist yet.
set -u
cd "$(dirname "$0")/../.."
OUT=benchmarks/results
mkdir -p "$OUT"
ORIGIN_PORT=${ORIGIN_PORT:-19000}
PORT=${PORT:-18080}

run() {  # name, start-command...
  local name=$1; shift
  echo "== $name"
  "$@" >/dev/null 2>&1 &
  local pid=$!
  sleep 1
  python3 benchmarks/load_test.py --external "127.0.0.1:$PORT" --origin-port "$ORIGIN_PORT" \
      --duration "${DURATION:-8}" --out "$OUT/compare-$name.json" || echo "   run failed"
  kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
}

have() { command -v "$1" >/dev/null 2>&1; }

have nginx   && run nginx   nginx -c "$PWD/benchmarks/compare/nginx.conf" -g 'daemon off;' || echo "skip nginx (not installed)"
have haproxy && run haproxy haproxy -f benchmarks/compare/haproxy.cfg                     || echo "skip haproxy (not installed)"
have squid   && run squid   squid -N -f "$PWD/benchmarks/compare/squid.conf"               || echo "skip squid (not installed)"
have envoy   && run envoy   envoy -c benchmarks/compare/envoy.yaml                        || echo "skip envoy (not installed)"
