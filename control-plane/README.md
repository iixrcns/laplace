# LaplaceDB control plane

NestJS 12 + Prisma 7 + PostgreSQL. Implements SPEC section 11 (REST `/api`, socket.io `/ws`, `/metrics`) and talks to the
engine through the `EngineClient` interface (SPEC section 10). Two implementations: `EngineGrpcClient`
(real, `@grpc/grpc-js`, contract `engine/proto/engine_admin.proto`) and `EngineClientStub` (in-memory, dev/tests).

## Engine connection

| Env var | Default | Meaning |
|---|---|---|
| `ENGINE_STUB` | `true` | `true` = in-memory stub; `false` = real gRPC client |
| `ENGINE_ADDR` | `localhost:50051` | engine coordinator gRPC address (insecure channel; mTLS is [CUT]) |
| `ENGINE_KEY` | empty | shared secret, sent as metadata `x-engine-key` on every call |
| `ENGINE_PROTO_PATH` | `../engine/proto/engine_admin.proto` (from cwd) | proto file loaded at runtime by proto-loader. **The Docker image must copy this file** (e.g. `COPY engine/proto/engine_admin.proto /app/proto/` and `ENGINE_PROTO_PATH=/app/proto/engine_admin.proto`) |
| `ENGINE_PG_HOST` / `ENGINE_PG_PORT` | `localhost` / `5433` | engine PostgreSQL-protocol address, returned by public `GET /api/config` for connection strings |
| `APPROVAL_TTL_HOURS` | `24` | lifetime of a granted approval (`GrantApproval.expires_at_unix` = decision time + TTL) |

- Deadlines: `ExecuteQuery` 5 min, everything else 10 s. `UNAVAILABLE`/`DEADLINE_EXCEEDED` become HTTP 503.
- uint64 values travel as decimal strings (proto-loader `longs: String`) and are converted with `BigInt` (`src/engine/grpc-mapping.ts`).
  Query settings are sent as `laplace.epsilon` / `laplace.delta` (decimal units, e.g. `0.25`) and `laplace.approval` (approval id).
- Events: `StreamEvents` is consumed from the seq saved in table `engine_cursor`; on a dropped stream it reconnects with
  exponential backoff (0.5 s .. 30 s). Every time the channel becomes READY the client fires `onReconnect`, which makes
  `EngineSyncService` push the full auth snapshot and all policies.
- Approvals: the **engine** computes `sql_hash`. The control plane creates `approval_request` from the LDB03 error
  (`approval_id`, `sql_hash`) or from an `APPROVAL_REQUESTED` event (psql queries), idempotently by approval id, stores the hash
  as opaque UTF-8 bytes and passes it back unchanged in `GrantApproval`. The `approval_request.id` column is a UUID, so the engine
  must use UUIDs as approval ids.
- Events handled: `QUERY_EXECUTED/REJECTED/FAILED` -> `query_log` (idempotent by query id) + `audit_event`;
  `APPROVAL_USED` -> status USED; `IMPORT_PROGRESS` -> `GetImportStatus(import_job_id)` -> `dataset_table.import_status/row_count` + WS `import.progress`.

## Run

```bash
# 1. PostgreSQL (dev)
docker run -d --name ldb-pg -e POSTGRES_PASSWORD=ldb -p 55432:5432 postgres:17
docker exec ldb-pg psql -U postgres -c 'CREATE DATABASE laplacedb'

# 2. App
cp .env.example .env            # set JWT_ACCESS_SECRET (>= 32 chars), ADMIN_PASSWORD
npm install
npm run build                   # prisma generate + nest build
psql "postgresql://postgres:ldb@localhost:55432/laplacedb" -f prisma/roles.sql   # once, creates role ldb_app
npm run prisma:migrate          # uses MIGRATE_DATABASE_URL (owner role)
npm run start                   # or: npm run start:dev
```

On the first start an admin is created from `ADMIN_EMAIL` / `ADMIN_PASSWORD` when the user table is empty.

Tests: `npm test` (unit, no DB), `npm run test:e2e` (needs the postgres above, creates DB `laplacedb_e2e`; also runs `EngineGrpcClient` against an in-process fake gRPC server), `npm run lint`.
Jest runs in native ESM mode (`--experimental-vm-modules`) because NestJS 12 packages are ESM-only.

## Database roles

Two connections are used:

| Env var | Role | Used by |
|---|---|---|
| `MIGRATE_DATABASE_URL` | owner/superuser | `prisma migrate deploy` only |
| `DATABASE_URL` | `ldb_app` | the running app |

`prisma/roles.sql` creates `ldb_app`. The initial migration then grants it SELECT/INSERT/UPDATE/DELETE on all tables and
sequences, and **revokes UPDATE, DELETE, TRUNCATE on `audit_event`** (also from PUBLIC). Any later migration that adds
tables must repeat the `GRANT ... ON ALL TABLES` line. The audit hash chain additionally detects tampering made by a
superuser (`GET /api/audit/verify` returns the first broken id).

## Notes

- Budgets are `BigInt` (epsilon micro x10^6, delta pico x10^12); JSON output uses numbers when safe, else strings.
  Request bodies take integers.
- WebSocket: `io(url, { path: '/ws', auth: { token: <access JWT> } })`; events `approval.requested`, `approval.decided`,
  `import.progress`, `query.executed`.
- Local uploads: `POST /api/datasets/:id/upload-url` then `PUT` the CSV to the returned `uploadUrl` (stored under `UPLOAD_DIR`).

## API additions (engine integration)

- `POST /datasets/:id/query` returns `columns`, `columnTypes`, `rows` (plain values), `mechanisms[]` (with `outputColumn`, `ci95`),
  `epsilonCostMicro`, `epsilonRemainingMicro`, `notices`. `POST /datasets/:id/explain` returns `mechanisms`, costs, remaining,
  `requiresApproval`, `sqlHash`, `selectionThreshold`.
- `GET /orgs/:id/members` (OWNER, DPO, admin): members with `email` and `roles`.
- `GET /datasets/:id/budget/history?bucket=hour|query` (OWNER, DPO): cumulative epsilon spent from `query_log`.
- `GET /config` (public): `{ enginePgHost, enginePgPort }`.
- `dataset_table.source_uri` is stored on table creation/import; `POST /tables/:id/import` body `sourceUri` is optional.
- `column.publicDomain`: array of JSON scalars typed by the column type (STRING string, INT64 integer, FLOAT64 number, BOOL boolean,
  DATE `"YYYY-MM-DD"`), at most 10000 values; `null`/omitted = none.
- `policy.default_delta_pico` (optional `defaultDeltaPico` in `PUT /datasets/:id/policy`, default 0) is pushed as `PolicySnapshot.default_delta_pico`.
