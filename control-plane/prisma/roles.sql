-- Run ONCE as a superuser/owner BEFORE `prisma migrate deploy`:
--   psql "$MIGRATE_DATABASE_URL" -f prisma/roles.sql
-- Creates the runtime role used by the NestJS app (DATABASE_URL). The migration then grants it
-- DML on all tables and revokes UPDATE/DELETE/TRUNCATE on audit_event.
DO $$
BEGIN
  IF NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'ldb_app') THEN
    CREATE ROLE ldb_app LOGIN PASSWORD 'ldb_app';  -- change the password in production
  END IF;
END $$;
GRANT CONNECT ON DATABASE laplacedb TO ldb_app;
