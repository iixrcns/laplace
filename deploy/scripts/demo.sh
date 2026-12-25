#!/usr/bin/env bash
# Brings the LaplaceDB stack up, seeds demo data, creates an analyst API token, prints a psql command.
# Dev-only credentials come from deploy/.env (created from .env.example if missing).
set -euo pipefail
cd "$(dirname "$0")/.."
[ -f .env ] || cp .env.example .env
set -a; . ./.env; set +a
API_PORT="${API_PORT:-13000}"; PG_ENGINE_PORT="${PG_ENGINE_PORT:-15433}"
API="http://localhost:${API_PORT}"

docker compose up -d --build

echo "waiting for the control plane ..."
for _ in $(seq 1 90); do curl -fsS "$API/api/config" >/dev/null 2>&1 && break; sleep 2; done
curl -fsS "$API/api/config" >/dev/null || { echo "control plane did not become ready" >&2; docker compose ps; exit 1; }

echo "seeding demo data ..."
( cd ../console && API_URL="$API" ADMIN_EMAIL="$ADMIN_EMAIL" ADMIN_PASSWORD="$ADMIN_PASSWORD" node scripts/seed-demo.mjs )

DOMAIN="${DEMO_DOMAIN:-demo.laplacedb.local}"; PW="${DEMO_PASSWORD:-demo-password-123}"
json() { node -e "let s='';process.stdin.on('data',d=>s+=d).on('end',()=>console.log(JSON.parse(s)$1))"; }
JWT=$(curl -fsS -X POST "$API/api/auth/login" -H 'Content-Type: application/json' \
  -d "{\"email\":\"analyst@${DOMAIN}\",\"password\":\"${PW}\"}" | json .accessToken)
TOKEN=$(curl -fsS -X POST "$API/api/tokens" -H "Authorization: Bearer $JWT" -H 'Content-Type: application/json' \
  -d '{"name":"demo-psql","expiresInDays":7}' | json .token)

cat <<MSG

Console:     http://localhost:${CONSOLE_PORT:-18080}   (analyst@${DOMAIN} / ${PW})
Grafana:     http://localhost:${GRAFANA_PORT:-13001}   (admin / ${GRAFANA_ADMIN_PASSWORD:-dev-grafana})
Prometheus:  http://localhost:${PROMETHEUS_PORT:-19090}

psql (analyst API token, valid 7 days):
  PGPASSWORD='${TOKEN}' psql "host=localhost port=${PG_ENGINE_PORT} user=analyst dbname=hospital sslmode=disable" \\
    -c "SELECT dept, COUNT(*) FROM visits GROUP BY dept"
MSG
