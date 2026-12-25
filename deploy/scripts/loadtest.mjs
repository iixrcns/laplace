#!/usr/bin/env node
// LaplaceDB load test: concurrent analysts over the PostgreSQL wire protocol.
//
//   setup (once): creates dataset "loadtest" (own large budget, so the demo budget is untouched),
//                 uploads a synthetic visits table and imports it.
//   run:          N concurrent connections issue a mix of DP aggregate queries for D seconds;
//                 prints throughput, latency percentiles and error counts per query kind.
//
// usage:
//   API_URL=http://host:18080 PG_HOST=host PG_PORT=15433 DEMO_PASSWORD=... \
//   ROWS=1000000 CLIENTS=16 DURATION=60 node deploy/scripts/loadtest.mjs [setup] [run]
//   DATASET (default loadtest): dataset name, created by setup if missing
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';
import path from 'node:path';

const here = path.dirname(fileURLToPath(import.meta.url));
const require = createRequire(path.join(here, '../../control-plane/package.json'));
const { Client } = require('pg');

const API = (process.env.API_URL ?? 'http://localhost:13000') + '/api';
const PG_HOST = process.env.PG_HOST ?? 'localhost';
const PG_PORT = Number(process.env.PG_PORT ?? 15433);
const PW = process.env.DEMO_PASSWORD ?? 'demo-password-123';
const DOMAIN = process.env.DEMO_DOMAIN ?? 'demo.laplacedb.local';
const ROWS = Number(process.env.ROWS ?? 1_000_000);
const CLIENTS = Number(process.env.CLIENTS ?? 16);
const DURATION = Number(process.env.DURATION ?? 60);
const SHARDS = Number(process.env.SHARDS ?? 4);
const DS = process.env.DATASET ?? 'loadtest';
const steps = process.argv.slice(2).length ? process.argv.slice(2) : ['setup', 'run'];

async function call(token, method, p, body, { raw = false, headers = {} } = {}) {
  const res = await fetch(API + p, {
    method,
    headers: { ...(token ? { Authorization: `Bearer ${token}` } : {}), ...(body && !raw ? { 'Content-Type': 'application/json' } : {}), ...headers },
    body: body === undefined ? undefined : raw ? body : JSON.stringify(body),
  });
  const text = await res.text();
  if (!res.ok) throw new Error(`${method} ${p} -> ${res.status} ${text}`);
  return text ? JSON.parse(text) : undefined;
}
const login = async (who) => (await call(null, 'POST', '/auth/login', { email: `${who}@${DOMAIN}`, password: PW })).accessToken;

const DEPTS = ['cardiology', 'neurology', 'oncology', 'pediatrics', 'surgery', 'orthopedics', 'dermatology', 'psychiatry'];
const REGIONS = Array.from({ length: 16 }, (_, i) => `r${String(i).padStart(2, '0')}`);

function makeCsv(rows) {
  // ~10 visits per patient, same values on every run. mulberry32 stays in 32-bit integers
  // (Math.imul). The float LCG used before lost precision past 2^53 and gave far fewer patients.
  let x = 0x9e3779b9;
  const rnd = () => {
    x = (x + 0x6d2b79f5) | 0;
    let z = Math.imul(x ^ (x >>> 15), 1 | x);
    z = (z + Math.imul(z ^ (z >>> 7), 61 | z)) ^ z;
    return ((z ^ (z >>> 14)) >>> 0) / 2 ** 32;
  };
  const patients = Math.max(1, Math.floor(rows / 10));
  const parts = ['patient_id,dept,region,age,stay_days\n'];
  for (let i = 0; i < rows; i++) {
    const pid = 1 + Math.floor(rnd() * patients);
    parts.push(`${pid},${DEPTS[pid % DEPTS.length]},${REGIONS[Math.floor(rnd() * 16)]},${pid % 90},${1 + Math.floor(rnd() * 30)}\n`);
  }
  return parts.join('');
}

async function setup() {
  const owner = await login('owner');
  const orgs = await call(owner, 'GET', '/orgs');
  const org = orgs.find((o) => o.name === 'Demo Hospital');
  let ds = (await call(owner, 'GET', '/datasets')).find((d) => d.name === DS);
  if (ds) { console.log(`dataset ${DS} exists, skipping setup`); return; }
  ds = await call(owner, 'POST', '/datasets', {
    orgId: org.id, name: DS, privacyUnit: 'patient_id',
    epsilonTotalMicro: 1_000_000_000_000, deltaTotalPico: 1_000_000_000, shardCount: SHARDS,
  });
  await call(owner, 'PUT', `/datasets/${ds.id}/policy`, {
    maxEpsilonPerQuery: 1_000_000, autoApproveEpsilon: 1_000_000, defaultMaxGroups: 3, defaultMaxRows: 5, defaultEpsilonMicro: 100_000,
  });
  let t0 = Date.now();
  const csv = makeCsv(ROWS);
  console.log(`generated ${ROWS} rows (${(csv.length / 2 ** 20).toFixed(1)} MiB) in ${Date.now() - t0} ms`);
  const up = await call(owner, 'POST', `/datasets/${ds.id}/upload-url`, {});
  t0 = Date.now();
  await call(owner, 'PUT', up.uploadUrl.replace(/^\/api/, ''), csv, { raw: true, headers: { 'Content-Type': 'text/csv' } });
  console.log(`uploaded in ${Date.now() - t0} ms`);
  const table = await call(owner, 'POST', `/datasets/${ds.id}/tables`, { name: 'visits', sourceUri: up.sourceUri });
  await call(owner, 'PUT', `/tables/${table.id}/schema`, {
    columns: [
      { name: 'patient_id', type: 'INT64', isPrivacyUnit: true },
      { name: 'dept', type: 'STRING', publicDomain: DEPTS },
      { name: 'region', type: 'STRING', publicDomain: REGIONS },
      { name: 'age', type: 'INT64', lowerBound: '0', upperBound: '100' },
      { name: 'stay_days', type: 'INT64', lowerBound: '0', upperBound: '60' },
    ],
  });
  t0 = Date.now();
  const job = await call(owner, 'POST', `/tables/${table.id}/import`, { sourceUri: up.sourceUri });
  let st = job;
  while (st.state === 'RUNNING' || st.state === 'PENDING') {
    await new Promise((r) => setTimeout(r, 1000));
    st = await call(owner, 'GET', `/tables/${table.id}/import-status/${job.jobId}`);
  }
  console.log(`import ${st.state} in ${Date.now() - t0} ms:`, JSON.stringify(st));
  if (st.state !== 'DONE') process.exit(1);
  const analystId = (await call(owner, 'GET', `/orgs/${org.id}/members`)).find((m) => (m.email ?? m.user?.email) === `analyst@${DOMAIN}`);
  await call(owner, 'POST', `/datasets/${ds.id}/grants`, { userId: analystId.userId ?? analystId.user?.id ?? analystId.id });
}

const QUERIES = {
  count_by_dept: 'SELECT dept, COUNT(*) FROM visits GROUP BY dept',
  avg_by_region: 'SELECT region, AVG(stay_days) FROM visits GROUP BY region',
  filtered_sum: "SELECT dept, SUM(stay_days) FROM visits WHERE age >= 40 AND region <> 'r03' GROUP BY dept",
  count_distinct: 'SELECT COUNT(DISTINCT patient_id) FROM visits',
  global_avg: 'SELECT COUNT(*), AVG(age) FROM visits',
};

const pct = (sorted, p) => sorted.length ? sorted[Math.min(sorted.length - 1, Math.floor((p / 100) * sorted.length))] : NaN;

async function run() {
  const analyst = await login('analyst');
  const { token } = await call(analyst, 'POST', '/tokens', { name: 'loadtest', expiresInDays: 1 });
  const kinds = Object.keys(QUERIES);
  const lat = Object.fromEntries(kinds.map((k) => [k, []]));
  const errors = {};
  const deadline = Date.now() + DURATION * 1000;
  console.log(`running ${CLIENTS} clients for ${DURATION}s against ${PG_HOST}:${PG_PORT}/${DS}`);
  const t0 = Date.now();
  await Promise.all(Array.from({ length: CLIENTS }, async (_, c) => {
    const cl = new Client({ host: PG_HOST, port: PG_PORT, user: 'analyst', password: token, database: DS, ssl: false });
    cl.on('notice', () => {});
    await cl.connect();
    await cl.query('SET laplace.epsilon = 0.01');
    for (let i = c; Date.now() < deadline; i++) {
      const k = kinds[i % kinds.length];
      const s = performance.now();
      try {
        await cl.query(QUERIES[k]);
        lat[k].push(performance.now() - s);
      } catch (e) {
        const key = `${k}: ${String(e.message).slice(0, 80)}`;
        errors[key] = (errors[key] ?? 0) + 1;
      }
    }
    await cl.end();
  }));
  const secs = (Date.now() - t0) / 1000;
  const all = kinds.flatMap((k) => lat[k]).sort((a, b) => a - b);
  console.log(`\nqueries ok: ${all.length}, errors: ${Object.values(errors).reduce((a, b) => a + b, 0)}, throughput: ${(all.length / secs).toFixed(1)} q/s`);
  console.log('kind              n      p50 ms   p95 ms   p99 ms   max ms');
  for (const k of [...kinds, 'ALL']) {
    const v = k === 'ALL' ? all : lat[k].sort((a, b) => a - b);
    console.log(`${k.padEnd(16)} ${String(v.length).padStart(5)} ${[50, 95, 99, 100].map((p) => pct(v, p).toFixed(0).padStart(8)).join(' ')}`);
  }
  for (const [k, n] of Object.entries(errors)) console.log(`  error x${n}: ${k}`);
}

if (steps.includes('setup')) await setup();
if (steps.includes('run')) await run();
