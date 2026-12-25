/**
 * Converts between proto messages and our types for EngineAdmin (engine/proto/engine_admin.proto).
 * proto-loader runs with `longs: String, enums: String, defaults: true, oneofs: true, keepCase: false`,
 * so 64-bit integers arrive as decimal strings and names are camelCase. Never put a uint64 into a
 * JS number, it loses digits.
 */
import {
  Approval, AuthSnapshot, Budget, ClusterStatus, ColumnSpec, ColumnType, DomainValue, EngineError, EngineEvent,
  ExplainResp, ImportJob, ImportState, Mechanism, PolicySnapshot, QueryReq, QueryResp, QueryStatusName, StartImportReq,
} from './engine-client';

export const U64_MAX = 18446744073709551615n;

/** bigint -> decimal string for a uint64 field; rejects negatives and values over 2^64-1. */
export function u64(v: bigint | number | string, what = 'uint64'): string {
  const b = typeof v === 'bigint' ? v : BigInt(v);
  if (b < 0n || b > U64_MAX) throw new RangeError(`${what} out of uint64 range: ${b}`);
  return b.toString();
}

/** proto uint64/int64 (string | number | Long-like | undefined) -> bigint. */
export function toBig(v: unknown): bigint {
  if (v === undefined || v === null || v === '') return 0n;
  if (typeof v === 'bigint') return v;
  if (typeof v === 'string' || typeof v === 'number') return BigInt(v);
  const long = v as { low: number; high: number; unsigned?: boolean };
  if (typeof long.low === 'number' && typeof long.high === 'number') {
    const raw = (BigInt(long.high >>> 0) << 32n) | BigInt(long.low >>> 0);
    return long.unsigned ? raw : BigInt.asIntN(64, raw);
  }
  throw new TypeError(`cannot convert ${String(v)} to bigint`);
}

/** int64 that is small by nature (unix seconds, tau) -> number, refusing to lose precision. */
export function toSafeNumber(v: unknown): number {
  const b = toBig(v);
  if (b > BigInt(Number.MAX_SAFE_INTEGER) || b < -BigInt(Number.MAX_SAFE_INTEGER)) throw new RangeError(`${b} is not a safe integer`);
  return Number(b);
}

/** Plain JSON-ish value for rows: numbers when safe, decimal strings for larger int64. */
function plainInt(v: unknown): number | string {
  const b = toBig(v);
  return b <= BigInt(Number.MAX_SAFE_INTEGER) && b >= -BigInt(Number.MAX_SAFE_INTEGER) ? Number(b) : b.toString();
}

export interface WireValue {
  kind?: string;
  isNull?: boolean;
  boolValue?: boolean;
  intValue?: unknown;
  doubleValue?: number;
  stringValue?: string;
}

export function valueFromProto(v: WireValue | null | undefined): unknown {
  switch (v?.kind) {
    case 'boolValue': return v.boolValue ?? false;
    case 'intValue': return plainInt(v.intValue);
    case 'doubleValue': return v.doubleValue ?? 0;
    case 'stringValue': return v.stringValue ?? '';
    default: return null; // isNull or unset
  }
}

const DATE_RE = /^\d{4}-\d{2}-\d{2}$/;

/** Domain scalar -> proto Value, typed by the column type. */
export function valueToProto(type: ColumnType, v: DomainValue): Record<string, unknown> {
  switch (type) {
    case 'BOOL':
      if (typeof v !== 'boolean') throw new TypeError(`BOOL domain value must be boolean, got ${typeof v}`);
      return { boolValue: v };
    case 'INT64':
      if (typeof v !== 'number' || !Number.isSafeInteger(v)) throw new TypeError('INT64 domain value must be a safe integer');
      return { intValue: String(v) };
    case 'FLOAT64':
      if (typeof v !== 'number' || !Number.isFinite(v)) throw new TypeError('FLOAT64 domain value must be a finite number');
      return { doubleValue: v };
    case 'DATE':
      if (typeof v !== 'string' || !DATE_RE.test(v)) throw new TypeError('DATE domain value must be "YYYY-MM-DD"');
      return { stringValue: v };
    case 'STRING':
      if (typeof v !== 'string') throw new TypeError('STRING domain value must be a string');
      return { stringValue: v };
    default:
      throw new TypeError(`unsupported column type ${String(type)}`);
  }
}

/** proto Value -> domain scalar for a public domain (typed by the column type). */
export function domainValueFromProto(type: ColumnType, v: WireValue): DomainValue {
  const x = valueFromProto(v);
  if (type === 'INT64') {
    const n = typeof x === 'string' ? Number(x) : x;
    if (typeof n !== 'number' || !Number.isSafeInteger(n)) throw new RangeError('INT64 domain value outside the safe integer range');
    return n;
  }
  if (type === 'FLOAT64') return typeof x === 'number' ? x : Number(x);
  if (type === 'BOOL') return Boolean(x);
  return String(x ?? '');
}

const TYPES: ColumnType[] = ['BOOL', 'INT64', 'FLOAT64', 'STRING', 'DATE'];

export function columnTypeFromProto(t: unknown): ColumnType {
  if (typeof t === 'string' && (TYPES as string[]).includes(t)) return t as ColumnType;
  if (typeof t === 'number' && t >= 1 && t <= TYPES.length) return TYPES[t - 1];
  throw new TypeError(`unknown column type ${String(t)}`);
}

export function columnSpecToProto(c: ColumnSpec): Record<string, unknown> {
  return {
    name: c.name,
    type: c.type,
    isPrivacyUnit: !!c.isPrivacyUnit,
    ...(c.lowerBound != null ? { lowerBound: Number(c.lowerBound) } : {}),
    ...(c.upperBound != null ? { upperBound: Number(c.upperBound) } : {}),
    publicDomain: (c.publicDomain ?? []).map((v) => valueToProto(c.type, v)),
  };
}

export function columnSpecFromProto(c: any): ColumnSpec {
  const type = columnTypeFromProto(c.type);
  const domain: WireValue[] = c.publicDomain ?? [];
  return {
    name: c.name,
    type,
    isPrivacyUnit: !!c.isPrivacyUnit,
    lowerBound: c.lowerBound == null ? null : String(c.lowerBound),
    upperBound: c.upperBound == null ? null : String(c.upperBound),
    publicDomain: domain.length ? domain.map((v) => domainValueFromProto(type, v)) : null,
  };
}

/** Exact decimal rendering of an integer scaled by 10^scale ("100000", 6 -> "0.1"). */
export function formatScaled(v: bigint, scale: number): string {
  const unit = 10n ** BigInt(scale);
  const whole = v / unit;
  const frac = (v % unit).toString().padStart(scale, '0').replace(/0+$/, '');
  return frac ? `${whole}.${frac}` : whole.toString();
}

export function queryReqToProto(r: QueryReq): Record<string, unknown> {
  const settings: Record<string, string> = {};
  if (r.settings.epsilonMicro !== undefined) settings['laplace.epsilon'] = formatScaled(r.settings.epsilonMicro, 6);
  if (r.settings.deltaPico !== undefined) settings['laplace.delta'] = formatScaled(r.settings.deltaPico, 12);
  if (r.settings.approvalId) settings['laplace.approval'] = r.settings.approvalId;
  return { userId: r.userId, datasetId: u64(r.datasetEngineId, 'dataset_id'), sql: r.sql, settings };
}

export function mechanismFromProto(m: any): Mechanism {
  return {
    mechanism: m.mechanism ?? '',
    aggregate: m.aggregate ?? '',
    sensitivity: toBig(m.sensitivity),
    epsilonMicro: toBig(m.epsilonMicro),
    deltaPico: toBig(m.deltaPico),
    noiseScale: Number(m.noiseScale ?? 0),
    ci95: Number(m.ci95 ?? 0),
    outputColumn: Number(m.outputColumn ?? -1),
  };
}

export function errorFromProto(e: any): EngineError | undefined {
  if (!e || !e.sqlstate) return undefined;
  return {
    sqlstate: e.sqlstate,
    message: e.message ?? '',
    ...(e.hint ? { hint: e.hint } : {}),
    ...(e.approvalId ? { approvalId: e.approvalId } : {}),
    ...(e.sqlHash ? { sqlHash: e.sqlHash } : {}),
  };
}

/** LDB* = privacy-layer rejection; any other SQLSTATE = failure. */
export function statusOfError(e: EngineError | undefined): QueryStatusName {
  if (!e) return 'OK';
  return /^LDB\d+$/.test(e.sqlstate) ? 'REJECTED' : 'ERROR';
}

export function queryRespFromProto(r: any, queryIdFallback: string, durationMs: number): QueryResp {
  const error = errorFromProto(r.error);
  return {
    queryId: r.queryId || queryIdFallback,
    status: statusOfError(error),
    columns: (r.columns ?? []).map((c: any) => ({ name: c.name, type: columnTypeFromProto(c.type) })),
    rows: (r.rows ?? []).map((row: any) => (row.values ?? []).map(valueFromProto)),
    mechanisms: (r.mechanisms ?? []).map(mechanismFromProto),
    epsilonSpentMicro: toBig(r.epsilonSpentMicro),
    deltaSpentPico: toBig(r.deltaSpentPico),
    epsilonRemainingMicro: toBig(r.epsilonRemainingMicro),
    notices: r.notices ?? [],
    ...(error ? { error } : {}),
    durationMs,
  };
}

export function explainFromProto(r: any): ExplainResp {
  const error = errorFromProto(r.error);
  return {
    mechanisms: (r.mechanisms ?? []).map(mechanismFromProto),
    epsilonCostMicro: toBig(r.epsilonCostMicro),
    deltaCostPico: toBig(r.deltaCostPico),
    epsilonRemainingMicro: toBig(r.epsilonRemainingMicro),
    deltaRemainingPico: toBig(r.deltaRemainingPico),
    requiresApproval: !!r.requiresApproval,
    sqlHash: r.sqlHash ?? '',
    selectionThreshold: toSafeNumber(r.selectionThreshold),
    ...(error ? { error } : {}),
  };
}

const IMPORT_STATES: Record<string, ImportState> = { PENDING: 'PENDING', RUNNING: 'RUNNING', DONE: 'DONE', FAILED: 'FAILED' };

export function importJobFromProto(j: any): ImportJob {
  const errors: string[] = j.errors ?? [];
  return {
    jobId: j.jobId,
    state: IMPORT_STATES[j.state] ?? 'PENDING',
    rowsImported: toBig(j.rowsImported),
    ...(errors.length ? { error: errors.join('; ') } : {}),
    datasetEngineId: toBig(j.datasetId),
    table: j.table,
    bytesRead: toBig(j.bytesRead),
    rowsRejected: toBig(j.rowsRejected),
    errors,
  };
}

export function startImportToProto(r: StartImportReq): Record<string, unknown> {
  return { datasetId: u64(r.datasetEngineId, 'dataset_id'), table: r.table, sourceUri: r.sourceUri, columns: r.columns.map(columnSpecToProto) };
}

export function authToProto(s: AuthSnapshot): Record<string, unknown> {
  const byUser = new Map<string, string[]>();
  for (const g of s.grants) {
    const ids = byUser.get(g.userId) ?? [];
    ids.push(u64(g.datasetEngineId, 'dataset_id'));
    byUser.set(g.userId, ids);
  }
  return {
    version: u64(s.generation, 'version'),
    tokens: s.tokens.map((t) => ({
      tokenSha256Hex: t.tokenHash,
      userId: t.userId,
      userName: t.userName,
      expiresAtUnix: String(Math.floor(t.expiresAt.getTime() / 1000)),
    })),
    grants: [...byUser].map(([userId, datasetIds]) => ({ userId, datasetIds })),
  };
}

export function policyToProto(p: PolicySnapshot): Record<string, unknown> {
  return {
    datasetId: u64(p.datasetEngineId, 'dataset_id'),
    version: u64(p.version, 'version'),
    maxEpsilonMicro: u64(p.maxEpsilonPerQueryMicro),
    autoApproveEpsilonMicro: u64(p.autoApproveEpsilonMicro),
    defaultEpsilonMicro: u64(p.defaultEpsilonMicro),
    defaultDeltaPico: u64(p.defaultDeltaPico),
    maxGroups: p.defaultMaxGroups,
    maxRows: p.defaultMaxRows,
  };
}

export function approvalToProto(a: Approval): Record<string, unknown> {
  return {
    approvalId: a.id,
    datasetId: u64(a.datasetEngineId, 'dataset_id'),
    userId: a.userId,
    sqlHash: a.sqlHash,
    expiresAtUnix: String(Math.floor(a.expiresAt.getTime() / 1000)),
  };
}

export function budgetFromProto(b: any): Budget {
  return {
    epsilonTotalMicro: toBig(b.epsilonTotalMicro),
    epsilonSpentMicro: toBig(b.epsilonSpentMicro),
    epsilonReservedMicro: toBig(b.epsilonReservedMicro),
    deltaTotalPico: toBig(b.deltaTotalPico),
    deltaSpentPico: toBig(b.deltaSpentPico),
  };
}

export function clusterFromProto(c: any): ClusterStatus {
  return {
    nodes: (c.nodes ?? []).map((n: any) => ({
      id: n.id, role: n.role, address: n.address, state: n.up ? 'UP' : 'DOWN',
      shards: n.shards ?? [], lastSeenMs: toSafeNumber(n.lastSeenUnixMs),
    })),
    datasets: toBig(c.datasets),
    queriesTotal: toBig(c.queriesTotal),
  };
}

export function eventFromProto(e: any): EngineEvent {
  const s = (v: unknown) => (v ? String(v) : undefined);
  return {
    seq: toBig(e.seq),
    type: e.type,
    tsMs: toSafeNumber(e.tsUnixMs),
    datasetEngineId: toBig(e.datasetId),
    userId: s(e.userId),
    queryId: s(e.queryId),
    approvalId: s(e.approvalId),
    sql: s(e.sql),
    sqlHash: s(e.sqlHash),
    epsilonMicro: toBig(e.epsilonMicro),
    deltaPico: toBig(e.deltaPico),
    sqlstate: s(e.sqlstate),
    message: s(e.message),
    durationMs: toSafeNumber(e.durationMs),
    importJobId: s(e.importJobId),
    rows: toBig(e.rows),
  };
}
