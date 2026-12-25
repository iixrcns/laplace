import { jest } from '@jest/globals';
import { resolve } from 'node:path';
import * as grpc from '@grpc/grpc-js';
import { EngineGrpcClient, loadEngineAdminService } from '../src/engine/engine-grpc.client';
import type { EngineEvent } from '../src/engine/engine-client';

jest.setTimeout(30_000);

const PROTO = resolve(process.cwd(), '../engine/proto/engine_admin.proto');
const KEY = 'test-engine-key';
const MAX = '18446744073709551615';

/** In-process fake of the C++ coordinator, built from the same .proto. */
describe('EngineGrpcClient against a fake EngineAdmin server', () => {
  let server: grpc.Server;
  let client: EngineGrpcClient;
  let addr: string;
  const seenKeys: string[] = [];
  const seenRequests: any[] = [];
  const events = [1, 2, 3, 4].map((n) => ({
    seq: String(n), tsUnixMs: '1000', type: n === 3 ? 'APPROVAL_REQUESTED' : 'QUERY_EXECUTED', queryId: `q${n}`, userId: 'u1',
    datasetId: '7', sql: 'SELECT 1', sqlHash: 'hash', epsilonMicro: MAX, approvalId: n === 3 ? 'ap-1' : '',
  }));
  const streamAfter: string[] = [];
  let reconnects = 0;

  beforeAll(async () => {
    const Svc = loadEngineAdminService(PROTO);
    server = new grpc.Server();
    const guard = (call: any) => {
      seenKeys.push(call.metadata.get('x-engine-key')[0] as string);
      return call.metadata.get('x-engine-key')[0] === KEY;
    };
    server.addService(Svc.service, {
      ExecuteQuery: (call: any, cb: any) => {
        if (!guard(call)) return cb({ code: grpc.status.UNAUTHENTICATED, details: 'bad key' });
        seenRequests.push(call.request);
        if (call.request.sql.includes('needs approval')) {
          return cb(null, { queryId: 'qq', error: { sqlstate: 'LDB03', message: 'approval required', approvalId: 'ap-9', sqlHash: 'deadbeef' } });
        }
        cb(null, {
          queryId: 'qq',
          columns: [{ name: 'dept', type: 'STRING' }, { name: 'n', type: 'INT64' }],
          rows: [
            { values: [{ stringValue: 'a' }, { intValue: '12' }] },
            { values: [{ isNull: true }, { intValue: '9223372036854775807' }] },
          ],
          mechanisms: [{ mechanism: 'discrete laplace', aggregate: 'count(*)', sensitivity: '1', epsilonMicro: '500000', deltaPico: '0', noiseScale: 2, ci95: 5.99, outputColumn: 1 }],
          epsilonSpentMicro: '500000', deltaSpentPico: '0', epsilonRemainingMicro: MAX, notices: ['ok'],
        });
      },
      PushAuth: (call: any, cb: any) => { seenRequests.push(call.request); cb(null, { ok: true }); },
      GetBudget: (_c: any, cb: any) => cb(null, { datasetId: '7', epsilonTotalMicro: MAX, epsilonSpentMicro: '1', epsilonReservedMicro: '0', deltaTotalPico: '5', deltaSpentPico: '0' }),
      StreamEvents: (call: any) => {
        guard(call);
        streamAfter.push(call.request.afterSeq);
        for (const e of events.filter((x) => BigInt(x.seq) > BigInt(call.request.afterSeq))) call.write(e);
        // stay open like the real stream
      },
    });
    const port: number = await new Promise((res, rej) => server.bindAsync('127.0.0.1:0', grpc.ServerCredentials.createInsecure(), (e, p) => (e ? rej(e) : res(p))));
    addr = `127.0.0.1:${port}`;
    client = new EngineGrpcClient({ addr, key: KEY, protoPath: PROTO });
    client.onReconnect(() => reconnects++);
  });

  afterAll(async () => {
    client.close();
    server.forceShutdown();
  });

  it('ExecuteQuery: sends x-engine-key and maps columns, rows, mechanisms, uint64 values', async () => {
    const r = await client.executeQuery({ queryId: 'qq', userId: 'u1', datasetEngineId: 7n, sql: 'SELECT dept, count(*) FROM t GROUP BY dept', settings: { epsilonMicro: 500_000n } });
    expect(seenKeys.every((k) => k === KEY)).toBe(true);
    expect(seenRequests.at(-1)).toMatchObject({ userId: 'u1', datasetId: '7', settings: { 'laplace.epsilon': '0.5' } });
    expect(r.status).toBe('OK');
    expect(r.columns).toEqual([{ name: 'dept', type: 'STRING' }, { name: 'n', type: 'INT64' }]);
    expect(r.rows).toEqual([['a', 12], [null, '9223372036854775807']]);
    expect(r.mechanisms).toEqual([{ mechanism: 'discrete laplace', aggregate: 'count(*)', sensitivity: 1n, epsilonMicro: 500_000n, deltaPico: 0n, noiseScale: 2, ci95: 5.99, outputColumn: 1 }]);
    expect(r.epsilonSpentMicro).toBe(500_000n);
    expect(r.epsilonRemainingMicro).toBe(18446744073709551615n);
    expect(r.notices).toEqual(['ok']);
    expect(r.error).toBeUndefined();
  });

  it('ExecuteQuery: LDB03 error carries approval id and the engine sql hash', async () => {
    const r = await client.executeQuery({ queryId: 'qq', userId: 'u1', datasetEngineId: 7n, sql: 'needs approval', settings: {} });
    expect(r.status).toBe('REJECTED');
    expect(r.error).toEqual({ sqlstate: 'LDB03', message: 'approval required', approvalId: 'ap-9', sqlHash: 'deadbeef' });
  });

  it('GetBudget keeps uint64 epsilon_total exact; PushAuth maps the snapshot', async () => {
    const b = await client.getBudget(7n);
    expect(b.epsilonTotalMicro).toBe(18446744073709551615n);
    await client.pushAuth({ generation: 2, tokens: [{ tokenHash: 'aa', userId: 'u1', userName: 'a@b', expiresAt: new Date(5000_000) }], grants: [{ datasetEngineId: 7n, userId: 'u1' }] });
    expect(seenRequests.at(-1)).toMatchObject({ version: '2', tokens: [{ tokenSha256Hex: 'aa', expiresAtUnix: '5000' }], grants: [{ userId: 'u1', datasetIds: ['7'] }] });
  });

  it('StreamEvents resumes after the given seq and maps events', async () => {
    const ctl = new AbortController();
    const got: EngineEvent[] = [];
    for await (const e of client.streamEvents(1n, ctl.signal)) {
      got.push(e);
      if (got.length === 3) ctl.abort();
    }
    expect(streamAfter).toContain('1');
    expect(got.map((e) => e.seq)).toEqual([2n, 3n, 4n]);
    expect(got[1]).toMatchObject({ type: 'APPROVAL_REQUESTED', approvalId: 'ap-1', sqlHash: 'hash', datasetEngineId: 7n, epsilonMicro: 18446744073709551615n });
  });

  it('a wrong key is reported as an error; connectivity READY fired the reconnect callback', async () => {
    const bad = new EngineGrpcClient({ addr, key: 'nope', protoPath: PROTO, monitor: false });
    await expect(bad.executeQuery({ queryId: 'q', userId: 'u', datasetEngineId: 1n, sql: 'SELECT 1', settings: {} })).rejects.toThrow(/UNAUTHENTICATED/);
    bad.close();
    expect(reconnects).toBeGreaterThanOrEqual(1);
  });
});
