import { jest } from '@jest/globals';
import { EngineEvent } from '../engine/engine-client';
import { EngineEventsService } from './engine-events.service';

const ev = (seq: number, extra: Partial<EngineEvent> = {}): EngineEvent => ({ seq: BigInt(seq), type: 'QUERY_EXECUTED', tsMs: 0, datasetEngineId: 1n, userId: 'u1', queryId: `q${seq}`, sql: 'SELECT 1', ...extra });

function setup(opts: { streams: (after: bigint) => AsyncIterable<EngineEvent>; cursor?: bigint }) {
  const stop = new AbortController();
  const saved: bigint[] = [];
  let cursor = opts.cursor ?? 0n;
  const seen = new Set<string>();
  const afterSeqs: bigint[] = [];
  const prisma: any = {
    engineCursor: {
      findUnique: async () => (cursor ? { seq: cursor } : null),
      upsert: async ({ create }: any) => { cursor = create.seq; saved.push(create.seq); },
    },
    dataset: { findUnique: async () => ({ id: 'ds' }) },
    user: { findUnique: async () => ({ id: 'u1' }) },
  };
  const queries = { record: jest.fn(async (e: any) => (seen.has(e.queryId) ? false : (seen.add(e.queryId), true))) };
  const approvals = { createFromEngine: jest.fn(async () => ({ fresh: true })), markUsed: jest.fn(async () => true) };
  const ws = { emit: jest.fn() };
  const engine: any = { streamEvents: (after: bigint) => { afterSeqs.push(after); return opts.streams(after); } };
  const svc = new EngineEventsService(engine, prisma, queries as any, approvals as any, ws as any);
  svc.sleep = async () => undefined;
  return { svc, stop, saved, queries, approvals, afterSeqs, ws };
}

describe('EngineEventsService', () => {
  it('resumes from the persisted cursor and ignores already-processed seqs', async () => {
    const t = setup({
      cursor: 5n,
      streams: async function* (after) {
        yield ev(5); // redelivered: skipped
        yield ev(6);
        yield ev(7);
        t.stop.abort();
        expect(after).toBe(5n);
      },
    });
    await t.svc.consume(t.stop.signal);
    expect(t.afterSeqs).toEqual([5n]);
    expect(t.queries.record).toHaveBeenCalledTimes(2);
    expect(t.saved).toEqual([6n, 7n]);
  });

  it('follows an engine whose event log restarted below the cursor', async () => {
    const t = setup({
      cursor: 6n,
      streams: async function* () {
        yield ev(1);
        yield ev(2);
        t.stop.abort();
      },
    });
    await t.svc.consume(t.stop.signal);
    expect(t.queries.record).toHaveBeenCalledTimes(2);
    expect(t.saved).toEqual([1n, 2n]);
  });

  it('reconnects with backoff after an error and resumes from the saved seq', async () => {
    let attempt = 0;
    const sleeps: number[] = [];
    const t = setup({
      streams: async function* () {
        attempt++;
        if (attempt === 1) { yield ev(1); throw new Error('boom'); }
        if (attempt === 2) throw new Error('still down');
        yield ev(2);
        t.stop.abort();
      },
    });
    t.svc.sleep = async (ms) => { sleeps.push(ms); };
    await t.svc.consume(t.stop.signal);
    expect(t.afterSeqs).toEqual([0n, 1n, 1n]);
    expect(t.saved).toEqual([1n, 2n]);
    expect(sleeps).toEqual([500, 1000]); // first failure after progress resets to 500, then doubles
  });

  it('is idempotent: a duplicated event does not emit twice', async () => {
    const t = setup({
      streams: async function* () {
        yield ev(1, { queryId: 'same' });
        yield ev(2, { queryId: 'same' });
        t.stop.abort();
      },
    });
    await t.svc.consume(t.stop.signal);
    expect(t.queries.record).toHaveBeenCalledTimes(2);
    expect(t.ws.emit).toHaveBeenCalledTimes(1);
  });

  it('APPROVAL_REQUESTED creates the approval with the engine hash; APPROVAL_USED marks it used', async () => {
    const t = setup({
      streams: async function* () {
        yield ev(1, { type: 'APPROVAL_REQUESTED', approvalId: 'ap', sqlHash: 'H', epsilonMicro: 5n, queryId: undefined });
        yield ev(2, { type: 'APPROVAL_USED', approvalId: 'ap', queryId: undefined });
        t.stop.abort();
      },
    });
    await t.svc.consume(t.stop.signal);
    expect(t.approvals.createFromEngine).toHaveBeenCalledWith(expect.objectContaining({ id: 'ap', sqlHash: 'H', analystId: 'u1', datasetId: 'ds', epsilonCostMicro: 5n }));
    expect(t.approvals.markUsed).toHaveBeenCalledWith('ap');
  });

  it('QUERY_REJECTED / QUERY_FAILED map to REJECTED / ERROR', async () => {
    const t = setup({
      streams: async function* () {
        yield ev(1, { type: 'QUERY_REJECTED', sqlstate: 'LDB01' });
        yield ev(2, { type: 'QUERY_FAILED', sqlstate: '42601' });
        t.stop.abort();
      },
    });
    await t.svc.consume(t.stop.signal);
    expect(t.queries.record.mock.calls.map((c: any) => [c[0].status, c[0].errorCode])).toEqual([['REJECTED', 'LDB01'], ['ERROR', '42601']]);
  });
});
