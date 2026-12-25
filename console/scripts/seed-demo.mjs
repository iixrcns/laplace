#!/usr/bin/env node
// Seeds a demo organization through the control plane REST API. Idempotent: safe to re-run.
//   API_URL=http://localhost:3000 ADMIN_EMAIL=... ADMIN_PASSWORD=... node scripts/seed-demo.mjs
//   DEMO_SHARDS (default 2): shards of the demo dataset, spread over the workers
const API = (process.env.API_URL ?? 'http://localhost:3000') + '/api';
const ADMIN_EMAIL = process.env.ADMIN_EMAIL ?? 'admin@laplacedb.local';
const ADMIN_PASSWORD = process.env.ADMIN_PASSWORD;
const DEMO_PASSWORD = process.env.DEMO_PASSWORD ?? 'demo-password-123';
const DOMAIN = process.env.DEMO_DOMAIN ?? 'demo.laplacedb.local';
if (!ADMIN_PASSWORD) {
  console.error('Set ADMIN_PASSWORD (the bootstrap admin password from control-plane/.env).');
  process.exit(1);
}

async function call(token, method, path, body, { raw = false, headers = {} } = {}) {
  const res = await fetch(API + path, {
    method,
    headers: { ...(token ? { Authorization: `Bearer ${token}` } : {}), ...(body && !raw ? { 'Content-Type': 'application/json' } : {}), ...headers },
    body: body === undefined ? undefined : raw ? body : JSON.stringify(body),
  });
  const text = await res.text();
  let data;
  try { data = text ? JSON.parse(text) : undefined; } catch { data = text; }
  if (!res.ok) throw Object.assign(new Error(`${method} ${path} -> ${res.status} ${text}`), { status: res.status, data });
  return data;
}
const login = async (email, password) => (await call(null, 'POST', '/auth/login', { email, password })).accessToken;

const admin = await login(ADMIN_EMAIL, ADMIN_PASSWORD);

// organization
const orgs = await call(admin, 'GET', '/orgs');
const org = orgs.find((o) => o.name === 'Demo Hospital') ?? (await call(admin, 'POST', '/orgs', { name: 'Demo Hospital' }));

// users
const existing = await call(admin, 'GET', '/users');
async function ensureUser(email) {
  return existing.find((u) => u.email === email) ?? (await call(admin, 'POST', '/users', { email, password: DEMO_PASSWORD }));
}
const owner = await ensureUser(`owner@${DOMAIN}`);
const analyst = await ensureUser(`analyst@${DOMAIN}`);
const dpo = await ensureUser(`dpo@${DOMAIN}`);
for (const [u, role] of [[owner, 'OWNER'], [analyst, 'ANALYST'], [dpo, 'DPO']]) {
  await call(admin, 'POST', `/orgs/${org.id}/members`, { userId: u.id, role });
}

// dataset (as owner)
const ownerTok = await login(owner.email, DEMO_PASSWORD);
const datasets = await call(ownerTok, 'GET', '/datasets');
let ds = datasets.find((d) => d.name === 'hospital');
if (!ds) {
  ds = await call(ownerTok, 'POST', '/datasets', {
    orgId: org.id, name: 'hospital', privacyUnit: 'patient_id',
    epsilonTotalMicro: 10_000_000, deltaTotalPico: 10_000_000, shardCount: Number(process.env.DEMO_SHARDS ?? 2),
  });
  // tighten the policy so that big queries need DPO approval (demo of LDB03)
  await call(ownerTok, 'PUT', `/datasets/${ds.id}/policy`, {
    maxEpsilonPerQuery: 5_000_000, autoApproveEpsilon: 2_000_000, defaultMaxGroups: 1, defaultMaxRows: 3, defaultEpsilonMicro: 1_000_000,
  });
}

const tables = await call(ownerTok, 'GET', `/datasets/${ds.id}/tables`);
if (!tables.some((t) => t.name === 'visits')) {
  const depts = ['cardiology', 'neurology', 'oncology', 'pediatrics'];
  let csv = 'patient_id,dept,stay_days\n';
  for (let i = 1; i <= 500; i++) csv += `${i},${depts[i % depts.length]},${1 + ((i * 7) % 30)}\n`;
  const up = await call(ownerTok, 'POST', `/datasets/${ds.id}/upload-url`, {});
  await call(ownerTok, 'PUT', up.uploadUrl.replace(/^\/api/, ''), csv, { raw: true, headers: { 'Content-Type': 'text/csv' } });
  const table = await call(ownerTok, 'POST', `/datasets/${ds.id}/tables`, { name: 'visits', sourceUri: up.sourceUri });
  await call(ownerTok, 'PUT', `/tables/${table.id}/schema`, {
    columns: [
      { name: 'patient_id', type: 'INT64', isPrivacyUnit: true },
      { name: 'dept', type: 'STRING', publicDomain: depts },
      { name: 'stay_days', type: 'INT64', lowerBound: '0', upperBound: '60' },
    ],
  });
  await call(ownerTok, 'POST', `/tables/${table.id}/import`, { sourceUri: up.sourceUri });
}

await call(ownerTok, 'POST', `/datasets/${ds.id}/grants`, { userId: analyst.id });

console.log(`Demo ready. Organization "${org.name}", dataset "hospital".`);
console.log('Log in at http://localhost:5173 with (password for all: ' + DEMO_PASSWORD + '):');
for (const u of [owner, analyst, dpo]) console.log('  ' + u.email);
console.log(`  ${ADMIN_EMAIL} (admin)`);
