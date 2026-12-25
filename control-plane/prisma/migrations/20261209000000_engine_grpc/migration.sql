-- dataset_table.source_uri: CSV source remembered for re-imports
ALTER TABLE "dataset_table" ADD COLUMN "source_uri" TEXT;

-- policy.default_delta_pico: PolicySnapshot.default_delta_pico
ALTER TABLE "policy" ADD COLUMN "default_delta_pico" BIGINT NOT NULL DEFAULT 0;

-- engine_cursor: resume point of the engine StreamEvents consumer
CREATE TABLE "engine_cursor" (
    "id" INTEGER NOT NULL DEFAULT 1,
    "seq" BIGINT NOT NULL DEFAULT 0,
    "updated_at" TIMESTAMPTZ(6) NOT NULL DEFAULT CURRENT_TIMESTAMP,

    CONSTRAINT "engine_cursor_pkey" PRIMARY KEY ("id"),
    CONSTRAINT "engine_cursor_single_row" CHECK ("id" = 1)
);

DO $$ BEGIN
  IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'ldb_app') THEN
    GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO ldb_app;
    GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA public TO ldb_app;
    REVOKE UPDATE, DELETE, TRUNCATE ON "audit_event" FROM ldb_app;
  END IF;
END $$;
