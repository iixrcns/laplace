import {
  U64_MAX, approvalToProto, authToProto, clusterFromProto, columnSpecFromProto, columnSpecToProto, eventFromProto, explainFromProto,
  formatScaled, policyToProto, queryReqToProto, queryRespFromProto, toBig, u64, valueFromProto, valueToProto,
} from './grpc-mapping';

describe('uint64 handling', () => {
  it('round-trips 2^64-1 without precision loss', () => {
    expect(u64(U64_MAX)).toBe('18446744073709551615');
    expect(toBig('18446744073709551615')).toBe(U64_MAX);
    const p = policyToProto({ datasetEngineId: 1n, maxEpsilonPerQueryMicro: U64_MAX, autoApproveEpsilonMicro: 0n, defaultMaxGroups: 1, defaultMaxRows: 10, defaultEpsilonMicro: 5n, defaultDeltaPico: 0n, version: 3 });
    expect(p).toMatchObject({ datasetId: '1', maxEpsilonMicro: '18446744073709551615', version: '3', maxGroups: 1 });
  });
  it('rejects out-of-range values', () => {
    expect(() => u64(U64_MAX + 1n)).toThrow(RangeError);
    expect(() => u64(-1n)).toThrow(RangeError);
  });
  it('accepts Long-like objects and empty values', () => {
    expect(toBig({ low: -1, high: -1, unsigned: true })).toBe(U64_MAX);
    expect(toBig({ low: -1, high: -1, unsigned: false })).toBe(-1n);
    expect(toBig(undefined)).toBe(0n);
    expect(toBig('')).toBe(0n);
  });
  it('formats scaled decimals exactly', () => {
    expect(formatScaled(100_000n, 6)).toBe('0.1');
    expect(formatScaled(2_000_000n, 6)).toBe('2');
    expect(formatScaled(1n, 12)).toBe('0.000000000001');
    expect(formatScaled(U64_MAX, 6)).toBe('18446744073709.551615');
  });
});

describe('values', () => {
  it('decodes oneof values to plain JS values; big ints stay exact as strings', () => {
    expect(valueFromProto({ kind: 'intValue', intValue: '42' })).toBe(42);
    expect(valueFromProto({ kind: 'intValue', intValue: '9223372036854775807' })).toBe('9223372036854775807');
    expect(valueFromProto({ kind: 'doubleValue', doubleValue: 1.5 })).toBe(1.5);
    expect(valueFromProto({ kind: 'stringValue', stringValue: 'x' })).toBe('x');
    expect(valueFromProto({ kind: 'boolValue', boolValue: false })).toBe(false);
    expect(valueFromProto({ kind: 'isNull', isNull: true })).toBeNull();
    expect(valueFromProto({})).toBeNull();
  });
  it('encodes domain values by column type and rejects mismatches', () => {
    expect(valueToProto('INT64', 7)).toEqual({ intValue: '7' });
    expect(valueToProto('FLOAT64', 0.5)).toEqual({ doubleValue: 0.5 });
    expect(valueToProto('BOOL', true)).toEqual({ boolValue: true });
    expect(valueToProto('DATE', '2026-12-08')).toEqual({ stringValue: '2026-12-08' });
    expect(() => valueToProto('INT64', 1.5)).toThrow();
    expect(() => valueToProto('STRING', 1)).toThrow();
    expect(() => valueToProto('DATE', '08.12.2026')).toThrow();
  });
  it('column specs round-trip', () => {
    const spec = { name: 'age', type: 'INT64' as const, isPrivacyUnit: false, lowerBound: '0', upperBound: '120', publicDomain: [1, 2, 3] };
    const wire: any = columnSpecToProto(spec);
    expect(wire.publicDomain).toEqual([{ intValue: '1' }, { intValue: '2' }, { intValue: '3' }]);
    const back = columnSpecFromProto({ ...wire, publicDomain: wire.publicDomain.map((v: any) => ({ kind: 'intValue', ...v })) });
    expect(back).toEqual(spec);
    expect(columnSpecFromProto({ name: 'x', type: 'STRING', publicDomain: [] }).publicDomain).toBeNull();
  });
});

describe('requests', () => {
  it('maps query settings', () => {
    const w: any = queryReqToProto({ queryId: 'q', userId: 'u', datasetEngineId: 9n, sql: 'SELECT 1', settings: { epsilonMicro: 250_000n, approvalId: 'a-1' } });
    expect(w).toEqual({ userId: 'u', datasetId: '9', sql: 'SELECT 1', settings: { 'laplace.epsilon': '0.25', 'laplace.approval': 'a-1' } });
  });
  it('groups grants per user and converts expiry to unix seconds', () => {
    const w: any = authToProto({
      generation: 5,
      tokens: [{ tokenHash: 'ab', userId: 'u1', userName: 'a@x', expiresAt: new Date(1_700_000_000_999) }],
      grants: [{ datasetEngineId: 1n, userId: 'u1' }, { datasetEngineId: 2n, userId: 'u1' }, { datasetEngineId: 2n, userId: 'u2' }],
    });
    expect(w.version).toBe('5');
    expect(w.tokens[0]).toEqual({ tokenSha256Hex: 'ab', userId: 'u1', userName: 'a@x', expiresAtUnix: '1700000000' });
    expect(w.grants).toEqual([{ userId: 'u1', datasetIds: ['1', '2'] }, { userId: 'u2', datasetIds: ['2'] }]);
  });
  it('passes the engine sql_hash through verbatim in GrantApproval', () => {
    const w: any = approvalToProto({ id: 'a', datasetEngineId: 3n, userId: 'u', sqlHash: 'Engine-Hash:01', expiresAt: new Date(2_000_000_000_000) });
    expect(w).toEqual({ approvalId: 'a', datasetId: '3', userId: 'u', sqlHash: 'Engine-Hash:01', expiresAtUnix: '2000000000' });
  });
});

describe('responses', () => {
  it('maps a successful query with mechanisms and uint64 epsilon', () => {
    const r = queryRespFromProto({
      queryId: 'q1',
      columns: [{ name: 'n', type: 'INT64' }],
      rows: [{ values: [{ kind: 'intValue', intValue: '5' }] }],
      mechanisms: [{ mechanism: 'discrete laplace', aggregate: 'count(*)', sensitivity: '1', epsilonMicro: '500000', deltaPico: '0', noiseScale: 2, ci95: 6, outputColumn: 0 }],
      epsilonSpentMicro: '500000', deltaSpentPico: '0', epsilonRemainingMicro: '18446744073709551615', notices: ['n'], error: null,
    }, 'fallback', 12);
    expect(r.status).toBe('OK');
    expect(r.rows).toEqual([[5]]);
    expect(r.columns).toEqual([{ name: 'n', type: 'INT64' }]);
    expect(r.mechanisms[0]).toMatchObject({ outputColumn: 0, ci95: 6, sensitivity: 1n, epsilonMicro: 500_000n });
    expect(r.epsilonRemainingMicro).toBe(U64_MAX);
    expect(r.durationMs).toBe(12);
  });
  it('maps LDB03 to REJECTED with approval id and engine hash; other codes to ERROR', () => {
    const e = queryRespFromProto({ queryId: '', error: { sqlstate: 'LDB03', message: 'm', hint: '', approvalId: 'ap', sqlHash: 'h' } }, 'q', 1);
    expect(e.status).toBe('REJECTED');
    expect(e.queryId).toBe('q');
    expect(e.error).toEqual({ sqlstate: 'LDB03', message: 'm', approvalId: 'ap', sqlHash: 'h' });
    expect(queryRespFromProto({ error: { sqlstate: '42601', message: 'syntax' } }, 'q', 1).status).toBe('ERROR');
  });
  it('maps explain, cluster and events', () => {
    const x = explainFromProto({ mechanisms: [], epsilonCostMicro: '1', deltaCostPico: '2', epsilonRemainingMicro: '3', deltaRemainingPico: '4', requiresApproval: true, sqlHash: 'h', selectionThreshold: '17' });
    expect(x).toMatchObject({ epsilonCostMicro: 1n, deltaRemainingPico: 4n, requiresApproval: true, sqlHash: 'h', selectionThreshold: 17 });
    const c = clusterFromProto({ nodes: [{ id: 'n1', role: 'worker', address: 'a', up: false, shards: [1, 2], lastSeenUnixMs: '5' }], datasets: '2', queriesTotal: '18446744073709551615' });
    expect(c.nodes[0]).toMatchObject({ state: 'DOWN', shards: [1, 2], lastSeenMs: 5 });
    expect(c.queriesTotal).toBe(U64_MAX);
    const ev = eventFromProto({ seq: '18446744073709551614', tsUnixMs: '1', type: 'APPROVAL_REQUESTED', datasetId: '4', userId: 'u', approvalId: 'ap', sqlHash: 'h', sql: 's', queryId: '', epsilonMicro: '9', deltaPico: '0', durationMs: '0', rows: '0' });
    expect(ev).toMatchObject({ seq: U64_MAX - 1n, datasetEngineId: 4n, approvalId: 'ap', queryId: undefined, epsilonMicro: 9n });
  });
});
