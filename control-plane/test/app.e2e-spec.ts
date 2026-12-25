import { jest } from '@jest/globals';
import { execFileSync } from 'node:child_process';
import { Test } from '@nestjs/testing';
import type { INestApplication } from '@nestjs/common';
import request from 'supertest';
import { Client } from 'pg';
import { io, type Socket } from 'socket.io-client';

// Requires a PostgreSQL: docker run -d --name ldb-pg -e POSTGRES_PASSWORD=ldb -p 55432:5432 postgres:17
// plus `psql -f prisma/roles.sql` is NOT needed here: the test creates the ldb_app role itself.
const ADMIN_URL = process.env.E2E_ADMIN_URL ?? 'postgresql://postgres:ldb@localhost:55432/postgres';
const DB = 'laplacedb_e2e';
// Same server as ADMIN_URL, other database/credentials. The superuser keeps ADMIN_URL's credentials.
const urlFor = (user: string, pass: string) => {
  const u = new URL(ADMIN_URL);
  if (user !== 'postgres') {
    u.username = user;
    u.password = pass;
  }
  u.pathname = `/${DB}`;
  return u.toString();
};

jest.setTimeout(120_000);

describe('control plane e2e', () => {
  let app: INestApplication;
  let http: ReturnType<INestApplication['getHttpServer']>;
  let engine: any;
  let owner: string, dpo: string, analyst: string, outsider: string, admin: string;
  const ids: Record<string, string> = {};
  let dsId = '';
  let su: Client;

  const login = async (email: string, password: string) =>
    (await request(http).post('/api/auth/login').send({ email, password }).expect(200)).body.accessToken as string;
  const auth = (t: string) => ({ Authorization: `Bearer ${t}` });

  beforeAll(async () => {
    const adm = new Client({ connectionString: ADMIN_URL });
    await adm.connect();
    await adm.query(`DROP DATABASE IF EXISTS ${DB} WITH (FORCE)`);
    await adm.query(`CREATE DATABASE ${DB}`);
    await adm.query(`DO $$ BEGIN IF NOT EXISTS (SELECT 1 FROM pg_roles WHERE rolname='ldb_app') THEN CREATE ROLE ldb_app LOGIN; END IF; END $$`);
    await adm.query(`ALTER ROLE ldb_app LOGIN PASSWORD 'ldb_app'`);
    await adm.query(`GRANT CONNECT ON DATABASE ${DB} TO ldb_app`);
    await adm.end();
    execFileSync('npx', ['prisma', 'migrate', 'deploy'], { env: { ...process.env, MIGRATE_DATABASE_URL: urlFor('postgres', 'ldb') }, stdio: 'pipe' });
    su = new Client({ connectionString: urlFor('postgres', 'ldb') });
    await su.connect();

    Object.assign(process.env, {
      DATABASE_URL: urlFor('ldb_app', 'ldb_app'),
      JWT_ACCESS_SECRET: 'e2e-secret-e2e-secret-e2e-secret-1234',
      ADMIN_EMAIL: 'admin@e2e.test',
      ADMIN_PASSWORD: 'admin-password-123',
      ENGINE_STUB: 'true',
      UPLOAD_DIR: '/tmp/ldb-e2e-uploads',
    });
    const { AppModule } = await import('../src/app.module');
    const { configureApp } = await import('../src/setup');
    const { ENGINE_CLIENT } = await import('../src/engine/engine-client');
    const mod = await Test.createTestingModule({ imports: [AppModule] }).compile();
    app = mod.createNestApplication();
    configureApp(app, 'http://localhost');
    await app.init();
    await app.listen(0);
    http = app.getHttpServer();
    engine = app.get(ENGINE_CLIENT);
  });

  afterAll(async () => {
    await app?.close();
    await su?.end();
  });

  it('metrics endpoint is public and unprefixed', async () => {
    const r = await request(http).get('/metrics').expect(200);
    expect(r.text).toContain('ldb_cp_http_requests_total');
  });

  it('requires authentication', async () => {
    await request(http).get('/api/datasets').expect(401);
  });

  it('bootstrap admin sets up users, org and memberships', async () => {
    admin = await login('admin@e2e.test', 'admin-password-123');
    for (const n of ['owner', 'dpo', 'analyst', 'outsider']) {
      const r = await request(http).post('/api/users').set(auth(admin)).send({ email: `${n}@e2e.test`, password: `${n}-password-123` }).expect(201);
      ids[n] = r.body.id;
    }
    owner = await login('owner@e2e.test', 'owner-password-123');
    dpo = await login('dpo@e2e.test', 'dpo-password-123');
    analyst = await login('analyst@e2e.test', 'analyst-password-123');
    outsider = await login('outsider@e2e.test', 'outsider-password-123');
    await request(http).post('/api/users').set(auth(owner)).send({ email: 'x@e2e.test', password: 'whatever-123456' }).expect(403);
    const org = await request(http).post('/api/orgs').set(auth(admin)).send({ name: 'Clinic' }).expect(201);
    ids.org = org.body.id;
    for (const [u, role] of [['owner', 'OWNER'], ['dpo', 'DPO'], ['analyst', 'ANALYST']]) {
      await request(http).post(`/api/orgs/${ids.org}/members`).set(auth(admin)).send({ userId: ids[u], role }).expect(201);
    }
  });

  it('only an OWNER of the org can create a dataset; policy defaults are pushed to the engine', async () => {
    const body = { orgId: ids.org, name: 'patients', privacyUnit: 'patient_id', epsilonTotalMicro: 10_000_000, deltaTotalPico: 1_000_000, shardCount: 2 };
    await request(http).post('/api/datasets').set(auth(analyst)).send(body).expect(403);
    await request(http).post('/api/datasets').set(auth(outsider)).send(body).expect(403);
    const r = await request(http).post('/api/datasets').set(auth(owner)).send(body).expect(201);
    dsId = r.body.id;
    expect(r.body.engineId).toBeDefined();
    expect(engine.policyPushes.length).toBeGreaterThan(0);
  });

  it('analyst needs a grant; grants/membership trigger a full PushAuth', async () => {
    await request(http).get(`/api/datasets/${dsId}`).set(auth(analyst)).expect(403);
    await request(http).get(`/api/datasets/${dsId}`).set(auth(outsider)).expect(403);
    const before = engine.authPushes.length;
    await request(http).post(`/api/datasets/${dsId}/grants`).set(auth(dpo)).send({ userId: ids.analyst }).expect(201);
    expect(engine.authPushes.length).toBeGreaterThan(before);
    expect(engine.authSnapshot.grants).toEqual([{ datasetEngineId: expect.anything(), userId: ids.analyst }]);
    await request(http).get(`/api/datasets/${dsId}`).set(auth(analyst)).expect(200);
    await request(http).post(`/api/datasets/${dsId}/grants`).set(auth(dpo)).send({ userId: ids.outsider }).expect(400); // not an analyst of the org
    const list = await request(http).get('/api/datasets').set(auth(analyst)).expect(200);
    expect(list.body.map((d: any) => d.id)).toEqual([dsId]);
    expect((await request(http).get('/api/datasets').set(auth(outsider)).expect(200)).body).toEqual([]);
  });

  it('tables: infer, schema update, row_count hidden from analysts, import', async () => {
    const t = await request(http).post(`/api/datasets/${dsId}/tables`).set(auth(owner)).send({ name: 'visits', sourceUri: 'file:///x.csv' }).expect(201);
    await request(http).post(`/api/datasets/${dsId}/tables`).set(auth(analyst)).send({ name: 'z', sourceUri: 'file:///x.csv' }).expect(403);
    await request(http).put(`/api/tables/${t.body.id}/schema`).set(auth(owner)).send({
      columns: [{ name: 'patient_id', type: 'INT64', isPrivacyUnit: true }, { name: 'age', type: 'INT64', lowerBound: '0', upperBound: '120' }],
    }).expect(200);
    await request(http).put(`/api/tables/${t.body.id}/schema`).set(auth(owner)).send({ columns: [{ name: 'a', type: 'INT64', lowerBound: '5', upperBound: '1' }] }).expect(400);
    await request(http).post(`/api/tables/${t.body.id}/import`).set(auth(owner)).send({ sourceUri: 'file:///x.csv' }).expect(201);
    const asOwner = await request(http).get(`/api/datasets/${dsId}/tables`).set(auth(owner)).expect(200);
    expect(asOwner.body[0].rowCount).toBe(1000);
    const asAnalyst = await request(http).get(`/api/datasets/${dsId}/tables`).set(auth(analyst)).expect(200);
    expect(asAnalyst.body[0].rowCount).toBeUndefined();
    expect(asAnalyst.body[0].columns).toHaveLength(2);
  });

  it('query within the auto-approve threshold executes, is logged and spends budget', async () => {
    const r = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql: 'SELECT count(*) FROM visits', epsilonMicro: 100_000 }).expect(200);
    expect(r.body.status).toBe('OK');
    const hist = await request(http).get(`/api/queries?dataset=${dsId}`).set(auth(analyst)).expect(200);
    expect(hist.body).toHaveLength(1);
    expect(hist.body[0].epsilonCostMicro).toBe(100_000);
    const b = await request(http).get(`/api/datasets/${dsId}/budget`).set(auth(analyst)).expect(200);
    expect(b.body.epsilonSpentMicro).toBe(100_000);
    expect(b.body.epsilonRemainingMicro).toBe(9_900_000);
  });

  let approvalId = '';
  it('policy change by DPO is pushed; analyst cannot change policy; LDB04 for too large epsilon', async () => {
    const pol = { maxEpsilonPerQuery: 2_000_000, autoApproveEpsilon: 200_000, defaultMaxGroups: 1, defaultMaxRows: 10, defaultEpsilonMicro: 100_000 };
    await request(http).put(`/api/datasets/${dsId}/policy`).set(auth(analyst)).send(pol).expect(403);
    const n = engine.policyPushes.length;
    const r = await request(http).put(`/api/datasets/${dsId}/policy`).set(auth(dpo)).send(pol).expect(200);
    expect(r.body.version).toBe(2);
    expect(engine.policyPushes.length).toBe(n + 1);
    const e = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql: 'SELECT 1', epsilonMicro: 5_000_000 }).expect(422);
    expect(e.body.code).toBe('LDB04');
  });

  it('LDB03 -> approval request -> websocket notification -> approve -> one-time use', async () => {
    const addr = app.getHttpServer().address();
    const dpoSock: Socket = io(`http://localhost:${addr.port}`, { path: '/ws', auth: { token: dpo }, transports: ['websocket'] });
    const analystSock: Socket = io(`http://localhost:${addr.port}`, { path: '/ws', auth: { token: analyst }, transports: ['websocket'] });
    await Promise.all([new Promise((r) => dpoSock.on('connect', () => r(null))), new Promise((r) => analystSock.on('connect', () => r(null)))]);
    await new Promise((r) => setTimeout(r, 300)); // rooms are joined after connect
    const requested = new Promise<any>((r) => dpoSock.on('approval.requested', r));
    const decided = new Promise<any>((r) => analystSock.on('approval.decided', r));

    const sql = 'SELECT count(*) FROM visits WHERE age > 40';
    const q = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql, epsilonMicro: 500_000 }).expect(202);
    expect(q.body.code).toBe('LDB03');
    approvalId = q.body.hint;
    expect((await requested).id).toBe(approvalId);

    await request(http).post(`/api/approvals/${approvalId}/approve`).set(auth(analyst)).send({}).expect(403);
    await request(http).post(`/api/approvals/${approvalId}/approve`).set(auth(owner)).send({}).expect(403); // owner is not DPO
    const mine = await request(http).get('/api/approvals?status=PENDING').set(auth(dpo)).expect(200);
    expect(mine.body.map((a: any) => a.id)).toContain(approvalId);

    // not usable before approval
    await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql, epsilonMicro: 500_000, approvalId }).expect(422);
    await request(http).post(`/api/approvals/${approvalId}/approve`).set(auth(dpo)).send({ comment: 'ok for research' }).expect(200);
    expect((await decided).decision).toBe('APPROVED');
    await request(http).post(`/api/approvals/${approvalId}/reject`).set(auth(dpo)).send({ comment: 'too late' }).expect(409); // one-time decision

    // bound to the SQL text
    const wrong = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql: 'SELECT count(*) FROM visits', epsilonMicro: 500_000, approvalId }).expect(422);
    expect(wrong.body.code).toBe('LDB05');
    await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql: sql + ';', epsilonMicro: 500_000, approvalId }).expect(200);
    const used = await request(http).get('/api/approvals?status=USED').set(auth(analyst)).expect(200);
    expect(used.body.map((a: any) => a.id)).toContain(approvalId);
    const again = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql, epsilonMicro: 500_000, approvalId }).expect(422);
    expect(again.body.code).toBe('LDB05');
    dpoSock.close();
    analystSock.close();
  });

  it('query result and explain carry mechanisms; /config is public; members list; source_uri; budget history', async () => {
    const q = await request(http).post(`/api/datasets/${dsId}/query`).set(auth(analyst)).send({ sql: 'SELECT count(*) FROM visits', epsilonMicro: 100_000 }).expect(200);
    expect(q.body.rows).toEqual([[42]]);
    expect(q.body.columns).toEqual(['count']);
    expect(q.body.mechanisms[0]).toMatchObject({ outputColumn: 0, aggregate: 'count(*)' });
    expect(q.body.mechanisms[0].ci95).toBeGreaterThan(0);
    const ex = await request(http).post(`/api/datasets/${dsId}/explain`).set(auth(analyst)).send({ sql: 'SELECT count(*) FROM visits', epsilonMicro: 100_000 }).expect(200);
    expect(ex.body.mechanisms).toHaveLength(1);
    expect(ex.body).toMatchObject({ requiresApproval: false, selectionThreshold: 0 });

    const cfg = await request(http).get('/api/config').expect(200);
    expect(cfg.body).toEqual({ enginePgHost: 'localhost', enginePgPort: 5433 });

    for (const t of [owner, dpo, admin]) {
      const m = await request(http).get(`/api/orgs/${ids.org}/members`).set(auth(t)).expect(200);
      expect(m.body.find((x: any) => x.email === 'analyst@e2e.test').roles).toEqual(['ANALYST']);
    }
    await request(http).get(`/api/orgs/${ids.org}/members`).set(auth(analyst)).expect(403);

    const tables = await request(http).get(`/api/datasets/${dsId}/tables`).set(auth(owner)).expect(200);
    expect(tables.body[0].sourceUri).toBe('file:///x.csv');
    await request(http).post(`/api/tables/${tables.body[0].id}/import`).set(auth(owner)).send({}).expect(201); // uses the stored URI

    const h = await request(http).get(`/api/datasets/${dsId}/budget/history`).set(auth(dpo)).expect(200);
    expect(h.body.bucket).toBe('hour');
    const last = h.body.points[h.body.points.length - 1];
    const b = await request(http).get(`/api/datasets/${dsId}/budget`).set(auth(owner)).expect(200);
    expect(last.epsilonSpentMicro).toBe(b.body.epsilonSpentMicro);
    const hq = await request(http).get(`/api/datasets/${dsId}/budget/history?bucket=query`).set(auth(owner)).expect(200);
    expect(hq.body.points.length).toBeGreaterThan(1);
    await request(http).get(`/api/datasets/${dsId}/budget/history`).set(auth(analyst)).expect(403);
  });

  it('publicDomain is validated against the column type', async () => {
    const t = (await request(http).get(`/api/datasets/${dsId}/tables`).set(auth(owner)).expect(200)).body[0];
    const put = (columns: unknown[]) => request(http).put(`/api/tables/${t.id}/schema`).set(auth(owner)).send({ columns });
    await put([{ name: 'patient_id', type: 'INT64', isPrivacyUnit: true }, { name: 'sex', type: 'STRING', publicDomain: ['F', 'M'] }, { name: 'd', type: 'DATE', publicDomain: ['2026-12-08'] }]).expect(200);
    await put([{ name: 'a', type: 'STRING', publicDomain: [1] }]).expect(400);
    await put([{ name: 'a', type: 'INT64', publicDomain: [1.5] }]).expect(400);
    await put([{ name: 'a', type: 'DATE', publicDomain: ['2026-02-30'] }]).expect(400);
    await put([{ name: 'a', type: 'BOOL', publicDomain: 'x' }]).expect(400);
    await put([{ name: 'patient_id', type: 'INT64', isPrivacyUnit: true }, { name: 'age', type: 'INT64', lowerBound: '0', upperBound: '120' }]).expect(200);
  });

  it('engine events: psql-origin APPROVAL_REQUESTED/QUERY_* are recorded idempotently; cursor is persisted', async () => {
    const { uuidv7 } = await import('../src/common/hash');
    const ds = (await request(http).get(`/api/datasets/${dsId}`).set(auth(owner)).expect(200)).body;
    const approvalId = uuidv7(), queryId = uuidv7();
    const ev = { datasetEngineId: BigInt(ds.engineId), userId: ids.analyst, sql: 'SELECT count(*) FROM visits GROUP BY age', epsilonMicro: 700_000n };
    engine.emit({ ...ev, type: 'APPROVAL_REQUESTED', approvalId, sqlHash: 'engine-hash-1' });
    engine.emit({ ...ev, type: 'APPROVAL_REQUESTED', approvalId, sqlHash: 'engine-hash-1' }); // duplicate delivery
    engine.emit({ ...ev, type: 'QUERY_EXECUTED', queryId, durationMs: 3 });
    engine.emit({ ...ev, type: 'QUERY_EXECUTED', queryId, durationMs: 3 });
    let rows: any[] = [];
    for (let i = 0; i < 50 && rows.length < 1; i++) {
      await new Promise((r) => setTimeout(r, 100));
      rows = (await su.query('SELECT * FROM query_log WHERE id=$1', [queryId])).rows;
    }
    expect(rows).toHaveLength(1);
    const ap = await su.query('SELECT * FROM approval_request WHERE id=$1', [approvalId]);
    expect(ap.rows).toHaveLength(1);
    expect(ap.rows[0].status).toBe('PENDING');
    expect(ap.rows[0].sql_hash.toString('utf8')).toBe('engine-hash-1');
    const audits = await su.query(`SELECT count(*)::int AS n FROM audit_event WHERE payload->>'queryId'=$1`, [queryId]);
    expect(audits.rows[0].n).toBe(1);
    const cur = await su.query('SELECT seq FROM engine_cursor WHERE id=1');
    expect(BigInt(cur.rows[0].seq)).toBeGreaterThanOrEqual(4n);
  });

  it('API tokens: shown once, only the hash is stored, synced to the engine, revocable', async () => {
    const r = await request(http).post('/api/tokens').set(auth(analyst)).send({ name: 'laptop', expiresInDays: 30 }).expect(201);
    const token: string = r.body.token;
    expect(token).toMatch(/^ldb_[A-Za-z0-9_-]{43}$/);
    const row = await su.query('SELECT * FROM api_token WHERE id=$1', [r.body.id]);
    expect(JSON.stringify(row.rows[0])).not.toContain(token);
    const { createHash } = await import('node:crypto');
    expect(row.rows[0].hash.toString('hex')).toBe(createHash('sha256').update(token).digest('hex'));
    expect(engine.authSnapshot.tokens.map((t: any) => t.tokenHash)).toContain(row.rows[0].hash.toString('hex'));
    const list = await request(http).get('/api/tokens').set(auth(analyst)).expect(200);
    expect(JSON.stringify(list.body)).not.toContain(token);
    expect(list.body[0].hash).toBeUndefined();
    await request(http).delete(`/api/tokens/${r.body.id}`).set(auth(outsider)).expect(404);
    await request(http).delete(`/api/tokens/${r.body.id}`).set(auth(analyst)).expect(204);
    expect(engine.authSnapshot.tokens).toHaveLength(0);
  });

  it('blocking a user drops access and syncs the engine', async () => {
    await request(http).post('/api/tokens').set(auth(outsider)).send({ name: 'x' }).expect(201);
    expect(engine.authSnapshot.tokens).toHaveLength(1);
    await request(http).patch(`/api/users/${ids.outsider}/block`).set(auth(admin)).send({ blocked: true }).expect(200);
    expect(engine.authSnapshot.tokens).toHaveLength(0);
    await request(http).get('/api/auth/me').set(auth(outsider)).expect(401);
    await request(http).post('/api/auth/login').send({ email: 'outsider@e2e.test', password: 'outsider-password-123' }).expect(401);
  });

  it('refresh cookie is httpOnly, rotates, and logout revokes', async () => {
    const agent = request.agent(http);
    const l = await agent.post('/api/auth/login').send({ email: 'dpo@e2e.test', password: 'dpo-password-123' }).expect(200);
    const cookie = (l.headers['set-cookie'] as unknown as string[])[0];
    expect(cookie).toMatch(/ldb_refresh=.+HttpOnly/i);
    expect(cookie).toMatch(/SameSite=Strict/i);
    expect(l.body.refreshToken).toBeUndefined();
    const r = await agent.post('/api/auth/refresh').expect(200);
    expect(r.body.accessToken).toBeTruthy();
    const old = cookie.split(';')[0];
    await request(http).post('/api/auth/refresh').set('Cookie', old).expect(401); // rotated-away token = reuse
    await agent.post('/api/auth/refresh').expect(401); // family revoked by the reuse
    const a2 = request.agent(http);
    await a2.post('/api/auth/login').send({ email: 'dpo@e2e.test', password: 'dpo-password-123' }).expect(200);
    await a2.post('/api/auth/logout').expect(204);
    await a2.post('/api/auth/refresh').expect(401);
  });

  it('audit: chain verifies, CSV export with filters, app role cannot rewrite, tampering is located', async () => {
    const v = await request(http).get('/api/audit/verify').set(auth(admin)).expect(200);
    expect(v.body).toMatchObject({ ok: true, firstBrokenId: null });
    expect(v.body.checked).toBeGreaterThan(10);
    await request(http).get('/api/audit/verify').set(auth(analyst)).expect(403);

    const csv = await request(http).get(`/api/audit/export.csv?dataset=${dsId}&action=POLICY_CHANGED`).set(auth(admin)).expect(200);
    expect(csv.headers['content-type']).toContain('text/csv');
    const lines = csv.text.trim().split('\r\n');
    expect(lines[0]).toBe('id,ts,actor_id,action,dataset_id,payload,prev_hash,hash');
    expect(lines).toHaveLength(2);
    expect(lines[1]).toContain('POLICY_CHANGED');
    // DPO sees only their org's dataset events; analyst nothing
    await request(http).get('/api/audit').set(auth(dpo)).expect(200);
    await request(http).get('/api/audit').set(auth(analyst)).expect(403);

    // application role: UPDATE/DELETE denied at the database level
    const app_ = new Client({ connectionString: urlFor('ldb_app', 'ldb_app') });
    await app_.connect();
    await expect(app_.query(`UPDATE audit_event SET action='X' WHERE id=1`)).rejects.toThrow(/permission denied/);
    await expect(app_.query(`DELETE FROM audit_event WHERE id=1`)).rejects.toThrow(/permission denied/);
    await app_.end();

    // a superuser tampers with row 5 -> verify points at it
    await su.query(`UPDATE audit_event SET payload = '{"evil":true}'::jsonb WHERE id = 5`);
    const bad = await request(http).get('/api/audit/verify').set(auth(admin)).expect(200);
    expect(bad.body).toMatchObject({ ok: false, firstBrokenId: '5', reason: 'HASH_MISMATCH' });
  });

  it('concurrent audit appends keep a single linear chain', async () => {
    const { AuditService } = await import('../src/audit/audit.service');
    const audit = app.get(AuditService);
    await su.query(`TRUNCATE audit_event`);
    await Promise.all(Array.from({ length: 30 }, (_, i) => audit.append({ action: 'CONCURRENT', payload: { i } })));
    const v = await audit.verify(7);
    expect(v).toMatchObject({ ok: true, checked: 30 });
  });

  it('cluster endpoint is admin-only', async () => {
    await request(http).get('/api/cluster').set(auth(analyst)).expect(403);
    const r = await request(http).get('/api/cluster').set(auth(admin)).expect(200);
    expect(r.body.nodes.length).toBeGreaterThan(0);
  });
});
