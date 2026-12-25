#!/usr/bin/env bash
# End-to-end smoke test: build, start laplaced (--insecure-dev), create a dataset via grpcurl, query via psql.
set -euo pipefail
command -v grpcurl >/dev/null || { echo "grpcurl not installed: skipping"; exit 0; }
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
B="${BUILD_DIR:-$ROOT/../build}"
cmake -S "$ROOT" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Debug >/dev/null && cmake --build "$B" --target laplaced
T="$(mktemp -d)"; trap 'kill $PID 2>/dev/null || true; rm -rf "$T"' EXIT
echo '{"tokens":[{"token":"tok1","user_id":"u1","user_name":"a"}],"grants":{"u1":[1]}}' > "$T/auth.json"
"$B/laplaced" --insecure-dev --dev-auth "$T/auth.json" --data-dir "$T/data" --import-root "$T" \
  --pg-host 127.0.0.1 --pg-port 15433 --grpc-addr 127.0.0.1:15051 --metrics-port 19187 2>"$T/log" & PID=$!
sleep 2
grpcurl -plaintext -import-path "$ROOT/proto" -proto engine_admin.proto \
  -d '{"name":"demo","privacy_unit":"pid","epsilon_total_micro":10000000,"delta_total_pico":1000000000,"shard_count":1}' \
  127.0.0.1:15051 laplacedb.v1.EngineAdmin/CreateDataset
PGPASSWORD=tok1 psql "host=127.0.0.1 port=15433 dbname=demo user=a" -c "select version()"
curl -fs localhost:19187/healthz; echo
