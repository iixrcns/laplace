#!/bin/sh
# Runs once on first start of the postgres container: creates the runtime role (see control-plane/prisma/roles.sql).
set -eu
psql -v ON_ERROR_STOP=1 -U "$POSTGRES_USER" -d "$POSTGRES_DB" -v app_pw="$LDB_APP_PASSWORD" <<'SQL'
SELECT format('CREATE ROLE ldb_app LOGIN PASSWORD %L', :'app_pw')
WHERE NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'ldb_app')
\gexec
GRANT CONNECT ON DATABASE laplacedb TO ldb_app;
SQL
