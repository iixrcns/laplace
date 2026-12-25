-- CreateSchema
CREATE SCHEMA IF NOT EXISTS "public";

-- CreateEnum
CREATE TYPE "org_role" AS ENUM ('OWNER', 'ANALYST', 'DPO');

-- CreateEnum
CREATE TYPE "dataset_status" AS ENUM ('CREATING', 'READY', 'ARCHIVED');

-- CreateEnum
CREATE TYPE "import_status" AS ENUM ('PENDING', 'RUNNING', 'DONE', 'FAILED');

-- CreateEnum
CREATE TYPE "data_type" AS ENUM ('BOOL', 'INT64', 'FLOAT64', 'STRING', 'DATE');

-- CreateEnum
CREATE TYPE "query_status" AS ENUM ('OK', 'REJECTED', 'ERROR');

-- CreateEnum
CREATE TYPE "approval_status" AS ENUM ('PENDING', 'APPROVED', 'REJECTED', 'USED', 'EXPIRED');

-- CreateTable
CREATE TABLE "user" (
    "id" UUID NOT NULL,
    "email" TEXT NOT NULL,
    "password_hash" TEXT NOT NULL,
    "is_admin" BOOLEAN NOT NULL DEFAULT false,
    "blocked_at" TIMESTAMPTZ(6),
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "user_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "organization" (
    "id" UUID NOT NULL,
    "name" TEXT NOT NULL,

    CONSTRAINT "organization_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "membership" (
    "user_id" UUID NOT NULL,
    "org_id" UUID NOT NULL,
    "role" "org_role" NOT NULL,

    CONSTRAINT "membership_pkey" PRIMARY KEY ("user_id","org_id","role")
);

-- CreateTable
CREATE TABLE "dataset" (
    "id" UUID NOT NULL,
    "org_id" UUID NOT NULL,
    "engine_id" BIGINT NOT NULL,
    "name" TEXT NOT NULL,
    "privacy_unit" TEXT NOT NULL,
    "epsilon_total_micro" BIGINT NOT NULL,
    "delta_total_pico" BIGINT NOT NULL,
    "shard_count" INTEGER NOT NULL,
    "float_granularity" DECIMAL NOT NULL DEFAULT 0.01,
    "status" "dataset_status" NOT NULL,
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "dataset_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "dataset_table" (
    "id" UUID NOT NULL,
    "dataset_id" UUID NOT NULL,
    "name" TEXT NOT NULL,
    "row_count" BIGINT,
    "import_status" "import_status" NOT NULL DEFAULT 'PENDING',

    CONSTRAINT "dataset_table_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "column_meta" (
    "id" UUID NOT NULL,
    "table_id" UUID NOT NULL,
    "name" TEXT NOT NULL,
    "type" "data_type" NOT NULL,
    "is_privacy_unit" BOOLEAN NOT NULL DEFAULT false,
    "lower_bound" DECIMAL,
    "upper_bound" DECIMAL,
    "public_domain" JSONB,

    CONSTRAINT "column_meta_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "policy" (
    "dataset_id" UUID NOT NULL,
    "max_epsilon_per_query" BIGINT NOT NULL,
    "auto_approve_epsilon" BIGINT NOT NULL,
    "default_max_groups" INTEGER NOT NULL DEFAULT 1,
    "default_max_rows" INTEGER NOT NULL DEFAULT 10,
    "default_epsilon_micro" BIGINT NOT NULL,
    "version" INTEGER NOT NULL DEFAULT 1,

    CONSTRAINT "policy_pkey" PRIMARY KEY ("dataset_id")
);

-- CreateTable
CREATE TABLE "dataset_grant" (
    "dataset_id" UUID NOT NULL,
    "user_id" UUID NOT NULL,
    "granted_by" UUID NOT NULL,

    CONSTRAINT "dataset_grant_pkey" PRIMARY KEY ("dataset_id","user_id")
);

-- CreateTable
CREATE TABLE "api_token" (
    "id" UUID NOT NULL,
    "user_id" UUID NOT NULL,
    "hash" BYTEA NOT NULL,
    "name" TEXT NOT NULL,
    "expires_at" TIMESTAMPTZ(6) NOT NULL,
    "revoked_at" TIMESTAMPTZ(6),
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "api_token_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "refresh_token" (
    "id" UUID NOT NULL,
    "user_id" UUID NOT NULL,
    "hash" BYTEA NOT NULL,
    "expires_at" TIMESTAMPTZ(6) NOT NULL,
    "revoked_at" TIMESTAMPTZ(6),
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "refresh_token_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "query_log" (
    "id" UUID NOT NULL,
    "dataset_id" UUID NOT NULL,
    "user_id" UUID NOT NULL,
    "sql_text" TEXT NOT NULL,
    "sql_hash" BYTEA NOT NULL,
    "epsilon_cost_micro" BIGINT NOT NULL DEFAULT 0,
    "status" "query_status" NOT NULL,
    "error_code" TEXT,
    "duration_ms" INTEGER,
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "query_log_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "approval_request" (
    "id" UUID NOT NULL,
    "dataset_id" UUID NOT NULL,
    "analyst_id" UUID NOT NULL,
    "decided_by" UUID,
    "sql_text" TEXT NOT NULL,
    "sql_hash" BYTEA NOT NULL,
    "epsilon_cost_micro" BIGINT NOT NULL,
    "delta_cost_pico" BIGINT NOT NULL DEFAULT 0,
    "status" "approval_status" NOT NULL DEFAULT 'PENDING',
    "comment" TEXT,
    "decided_at" TIMESTAMPTZ(6),
    "expires_at" TIMESTAMPTZ(6),
    "created_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "approval_request_pkey" PRIMARY KEY ("id")
);

-- CreateTable
CREATE TABLE "audit_event" (
    "id" BIGSERIAL NOT NULL,
    "ts" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,
    "actor_id" UUID,
    "action" TEXT NOT NULL,
    "dataset_id" UUID,
    "payload" JSONB NOT NULL,
    "prev_hash" BYTEA NOT NULL,
    "hash" BYTEA NOT NULL,

    CONSTRAINT "audit_event_pkey" PRIMARY KEY ("id")
);

-- CreateIndex
CREATE UNIQUE INDEX "user_email_key" ON "user"("email");

-- CreateIndex
CREATE UNIQUE INDEX "dataset_engine_id_key" ON "dataset"("engine_id");

-- CreateIndex
CREATE UNIQUE INDEX "dataset_table_dataset_id_name_key" ON "dataset_table"("dataset_id", "name");

-- CreateIndex
CREATE UNIQUE INDEX "column_meta_table_id_name_key" ON "column_meta"("table_id", "name");

-- CreateIndex
CREATE UNIQUE INDEX "api_token_hash_key" ON "api_token"("hash");

-- CreateIndex
CREATE UNIQUE INDEX "refresh_token_hash_key" ON "refresh_token"("hash");

-- CreateIndex
CREATE INDEX "query_log_dataset_id_created_at_idx" ON "query_log"("dataset_id", "created_at");

-- CreateIndex
CREATE INDEX "query_log_user_id_created_at_idx" ON "query_log"("user_id", "created_at");

-- CreateIndex
CREATE INDEX "approval_request_dataset_id_status_idx" ON "approval_request"("dataset_id", "status");

-- CreateIndex
CREATE INDEX "audit_event_ts_idx" ON "audit_event"("ts");

-- AddForeignKey
ALTER TABLE "membership" ADD CONSTRAINT "membership_user_id_fkey" FOREIGN KEY ("user_id") REFERENCES "user"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "membership" ADD CONSTRAINT "membership_org_id_fkey" FOREIGN KEY ("org_id") REFERENCES "organization"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "dataset" ADD CONSTRAINT "dataset_org_id_fkey" FOREIGN KEY ("org_id") REFERENCES "organization"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "dataset_table" ADD CONSTRAINT "dataset_table_dataset_id_fkey" FOREIGN KEY ("dataset_id") REFERENCES "dataset"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "column_meta" ADD CONSTRAINT "column_meta_table_id_fkey" FOREIGN KEY ("table_id") REFERENCES "dataset_table"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "policy" ADD CONSTRAINT "policy_dataset_id_fkey" FOREIGN KEY ("dataset_id") REFERENCES "dataset"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "dataset_grant" ADD CONSTRAINT "dataset_grant_dataset_id_fkey" FOREIGN KEY ("dataset_id") REFERENCES "dataset"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "dataset_grant" ADD CONSTRAINT "dataset_grant_user_id_fkey" FOREIGN KEY ("user_id") REFERENCES "user"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "dataset_grant" ADD CONSTRAINT "dataset_grant_granted_by_fkey" FOREIGN KEY ("granted_by") REFERENCES "user"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "api_token" ADD CONSTRAINT "api_token_user_id_fkey" FOREIGN KEY ("user_id") REFERENCES "user"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "refresh_token" ADD CONSTRAINT "refresh_token_user_id_fkey" FOREIGN KEY ("user_id") REFERENCES "user"("id") ON DELETE CASCADE ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "query_log" ADD CONSTRAINT "query_log_dataset_id_fkey" FOREIGN KEY ("dataset_id") REFERENCES "dataset"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "query_log" ADD CONSTRAINT "query_log_user_id_fkey" FOREIGN KEY ("user_id") REFERENCES "user"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "approval_request" ADD CONSTRAINT "approval_request_dataset_id_fkey" FOREIGN KEY ("dataset_id") REFERENCES "dataset"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "approval_request" ADD CONSTRAINT "approval_request_analyst_id_fkey" FOREIGN KEY ("analyst_id") REFERENCES "user"("id") ON DELETE RESTRICT ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "approval_request" ADD CONSTRAINT "approval_request_decided_by_fkey" FOREIGN KEY ("decided_by") REFERENCES "user"("id") ON DELETE SET NULL ON UPDATE CASCADE;

-- AddForeignKey
ALTER TABLE "audit_event" ADD CONSTRAINT "audit_event_actor_id_fkey" FOREIGN KEY ("actor_id") REFERENCES "user"("id") ON DELETE SET NULL ON UPDATE CASCADE;


-- CHECK constraints from description section 8.2 (not expressible in Prisma schema)
ALTER TABLE "dataset" ADD CONSTRAINT "dataset_epsilon_total_positive" CHECK ("epsilon_total_micro" > 0);
ALTER TABLE "dataset" ADD CONSTRAINT "dataset_delta_total_nonneg" CHECK ("delta_total_pico" >= 0);
ALTER TABLE "dataset" ADD CONSTRAINT "dataset_shard_count_min" CHECK ("shard_count" >= 1);
ALTER TABLE "column_meta" ADD CONSTRAINT "column_meta_bounds_order" CHECK ("lower_bound" IS NULL OR "upper_bound" IS NULL OR "lower_bound" <= "upper_bound");
ALTER TABLE "policy" ADD CONSTRAINT "policy_max_epsilon_positive" CHECK ("max_epsilon_per_query" > 0);

-- Audit log immutability. The application role `ldb_app` (created beforehand by
-- prisma/roles.sql, see README "Database roles") gets DML on all tables, but on audit_event
-- only INSERT/SELECT: history cannot be rewritten through the application connection.
DO $$
BEGIN
  IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'ldb_app') THEN
    GRANT USAGE ON SCHEMA public TO ldb_app;
    GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO ldb_app;
    GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA public TO ldb_app;
    REVOKE UPDATE, DELETE, TRUNCATE ON "audit_event" FROM ldb_app;
  ELSE
    RAISE WARNING 'role ldb_app does not exist: audit_event immutability NOT enforced (run prisma/roles.sql first)';
  END IF;
END $$;
REVOKE UPDATE, DELETE, TRUNCATE ON "audit_event" FROM PUBLIC;
