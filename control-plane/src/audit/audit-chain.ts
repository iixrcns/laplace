import { createHash } from 'node:crypto';

/** 32 zero bytes: prev_hash of the first audit event. */
export const GENESIS_HASH: Uint8Array<ArrayBuffer> = new Uint8Array(32);

export interface AuditHashInput {
  payload: unknown;
  ts: Date;
  action: string;
  actorId: string | null;
  datasetId: string | null;
}

export interface ChainRow extends AuditHashInput {
  id: bigint;
  prevHash: Uint8Array;
  hash: Uint8Array;
}

/** Deterministic JSON: object keys sorted recursively, no whitespace, undefined dropped. */
export function canonicalJson(value: unknown): string {
  if (value === null || typeof value !== 'object') {
    if (typeof value === 'bigint') return JSON.stringify(value.toString());
    return JSON.stringify(value) ?? 'null';
  }
  if (value instanceof Date) return JSON.stringify(value.toISOString());
  if (Array.isArray(value)) return '[' + value.map((v) => canonicalJson(v === undefined ? null : v)).join(',') + ']';
  const obj = value as Record<string, unknown>;
  const keys = Object.keys(obj).filter((k) => obj[k] !== undefined).sort();
  return '{' + keys.map((k) => JSON.stringify(k) + ':' + canonicalJson(obj[k])).join(',') + '}';
}

/** SPEC 11: hash = SHA-256(prev_hash || canonical_json(payload || ts || action || actor || dataset)). */
export function computeAuditHash(prevHash: Uint8Array, e: AuditHashInput): Uint8Array<ArrayBuffer> {
  const body = canonicalJson({
    payload: e.payload,
    ts: e.ts.toISOString(),
    action: e.action,
    actor: e.actorId,
    dataset: e.datasetId,
  });
  return new Uint8Array(createHash('sha256').update(prevHash).update(body, 'utf8').digest());
}

export interface VerifyResult {
  ok: boolean;
  checked: number;
  /** id of the first row whose link or hash does not match (or whose predecessor is missing). */
  firstBrokenId: bigint | null;
  reason?: 'PREV_HASH_MISMATCH' | 'HASH_MISMATCH';
}

/**
 * Walks the rows in id order and returns the first thing that doesn't add up. `expectedPrev` is
 * the hash the first row must link to, GENESIS_HASH if you start from the beginning.
 * An altered row fails on itself (HASH_MISMATCH), a deleted one shows up on the row after it
 * (PREV_HASH_MISMATCH).
 */
export function verifyChain(rows: Iterable<ChainRow>, expectedPrev: Uint8Array = GENESIS_HASH): VerifyResult & { lastHash: Uint8Array } {
  let prev = expectedPrev;
  let checked = 0;
  for (const r of rows) {
    if (!Buffer.from(r.prevHash).equals(Buffer.from(prev))) {
      return { ok: false, checked, firstBrokenId: r.id, reason: 'PREV_HASH_MISMATCH', lastHash: prev };
    }
    const h = computeAuditHash(r.prevHash, r);
    if (!Buffer.from(h).equals(Buffer.from(r.hash))) {
      return { ok: false, checked, firstBrokenId: r.id, reason: 'HASH_MISMATCH', lastHash: prev };
    }
    prev = r.hash;
    checked++;
  }
  return { ok: true, checked, firstBrokenId: null, lastHash: prev };
}
