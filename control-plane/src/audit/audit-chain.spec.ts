import { canonicalJson, ChainRow, computeAuditHash, GENESIS_HASH, verifyChain } from './audit-chain';

function build(n: number): ChainRow[] {
  const rows: ChainRow[] = [];
  let prev: Uint8Array = GENESIS_HASH;
  for (let i = 1; i <= n; i++) {
    const e = { payload: { i, nested: { b: 1, a: [1, 2] } }, ts: new Date(Date.UTC(2026, 11, 8, 12, 0, i)), action: 'TEST', actorId: i % 2 ? 'u1' : null, datasetId: null };
    const hash = computeAuditHash(prev, e);
    rows.push({ ...e, id: BigInt(i), prevHash: prev, hash });
    prev = hash;
  }
  return rows;
}

describe('canonicalJson', () => {
  it('sorts keys recursively and is whitespace-free', () => {
    expect(canonicalJson({ b: 1, a: { d: [3, { y: 1, x: 2 }], c: null } })).toBe('{"a":{"c":null,"d":[3,{"x":2,"y":1}]},"b":1}');
  });
  it('ignores undefined and key order', () => {
    expect(canonicalJson({ a: 1, b: undefined })).toBe(canonicalJson({ a: 1 }));
    expect(canonicalJson({ x: 1, y: 2 })).toBe(canonicalJson({ y: 2, x: 1 }));
  });
  it('serializes bigint as string', () => {
    expect(canonicalJson({ n: 5n })).toBe('{"n":"5"}');
  });
});

describe('audit hash chain', () => {
  it('hash covers prev_hash, payload, ts, action, actor and dataset', () => {
    const base = { payload: { a: 1 }, ts: new Date(0), action: 'X', actorId: 'a', datasetId: 'd' };
    const h = computeAuditHash(GENESIS_HASH, base);
    expect(h).toHaveLength(32);
    expect(computeAuditHash(GENESIS_HASH, { ...base, payload: { a: 2 } })).not.toEqual(h);
    expect(computeAuditHash(GENESIS_HASH, { ...base, ts: new Date(1) })).not.toEqual(h);
    expect(computeAuditHash(GENESIS_HASH, { ...base, action: 'Y' })).not.toEqual(h);
    expect(computeAuditHash(GENESIS_HASH, { ...base, actorId: 'b' })).not.toEqual(h);
    expect(computeAuditHash(GENESIS_HASH, { ...base, datasetId: null })).not.toEqual(h);
    expect(computeAuditHash(new Uint8Array(32).fill(1), base)).not.toEqual(h);
    expect(computeAuditHash(GENESIS_HASH, base)).toEqual(h);
  });

  it('accepts an intact chain (and the empty chain)', () => {
    expect(verifyChain(build(20))).toMatchObject({ ok: true, checked: 20, firstBrokenId: null });
    expect(verifyChain([])).toMatchObject({ ok: true, checked: 0 });
  });

  it('detects a modified payload and reports the exact row', () => {
    const rows = build(10);
    rows[4] = { ...rows[4], payload: { i: 999 } };
    expect(verifyChain(rows)).toMatchObject({ ok: false, firstBrokenId: 5n, reason: 'HASH_MISMATCH' });
  });

  it('detects a modified action, timestamp, actor', () => {
    for (const patch of [{ action: 'EVIL' }, { ts: new Date(5) }, { actorId: 'attacker' }]) {
      const rows = build(6);
      rows[2] = { ...rows[2], ...patch };
      expect(verifyChain(rows)).toMatchObject({ ok: false, firstBrokenId: 3n });
    }
  });

  it('detects a deleted row (link of the following row breaks)', () => {
    const rows = build(8);
    rows.splice(3, 1); // remove id 4
    expect(verifyChain(rows)).toMatchObject({ ok: false, firstBrokenId: 5n, reason: 'PREV_HASH_MISMATCH' });
  });

  it('detects deletion of the first row and tampering that recomputes the row hash only', () => {
    expect(verifyChain(build(5).slice(1))).toMatchObject({ ok: false, firstBrokenId: 2n });
    // attacker rewrites row 3 and fixes its own hash but cannot fix row 4's prev_hash
    const rows = build(5);
    const forged = { ...rows[2], payload: { forged: true } };
    forged.hash = computeAuditHash(forged.prevHash, forged);
    rows[2] = forged;
    expect(verifyChain(rows)).toMatchObject({ ok: false, firstBrokenId: 4n, reason: 'PREV_HASH_MISMATCH' });
  });

  it('can verify in batches by carrying the last hash', () => {
    const rows = build(10);
    const a = verifyChain(rows.slice(0, 5));
    expect(a.ok).toBe(true);
    expect(verifyChain(rows.slice(5), a.lastHash)).toMatchObject({ ok: true, checked: 5 });
  });
});
