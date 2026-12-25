#!/bin/sh
# Applies migrations (owner role) and then starts the app (ldb_app role).
set -eu
if [ "${SKIP_MIGRATE:-false}" != "true" ]; then
  echo "[entrypoint] prisma migrate deploy"
  ./node_modules/.bin/prisma migrate deploy
fi
exec "$@"
