/**
 * SPEC section 10 (EngineAdmin gRPC) in TypeScript. Budgets are integers: epsilon in micro-units
 * (x10^6), delta in pico-units (x10^12). Dataset ids come from the engine: bigint here, uint64 on
 * the wire, see grpc-mapping.ts.
 */
export const ENGINE_CLIENT = Symbol('ENGINE_CLIENT');

export type ColumnType = 'BOOL' | 'INT64' | 'FLOAT64' | 'STRING' | 'DATE';

/** JSON scalar of a public domain, typed by the column type (dates as "YYYY-MM-DD"). */
export type DomainValue = string | number | boolean;

export interface ColumnSpec {
  name: string;
  type: ColumnType;
  isPrivacyUnit?: boolean;
  lowerBound?: string | null;
  upperBound?: string | null;
  /** null/undefined/empty = no public domain */
  publicDomain?: DomainValue[] | null;
}

export interface CreateDatasetReq {
  name: string;
  privacyUnit: string;
  epsilonTotalMicro: bigint;
  deltaTotalPico: bigint;
  shardCount: number;
  floatGranularity?: number;
}
export interface CreateDatasetResp { engineId: bigint }

export interface InferSchemaReq { sourceUri: string; sampleRows?: number }
export interface InferSchemaResp { columns: ColumnSpec[] }

export interface StartImportReq {
  datasetEngineId: bigint;
  table: string;
  sourceUri: string;
  columns: ColumnSpec[];
}
export type ImportState = 'PENDING' | 'RUNNING' | 'DONE' | 'FAILED';
export interface ImportJob {
  jobId: string;
  state: ImportState;
  rowsImported: bigint;
  /** First failure message(s) joined, for convenience. */
  error?: string;
  datasetEngineId?: bigint;
  table?: string;
  bytesRead?: bigint;
  rowsRejected?: bigint;
  errors?: string[];
}

export interface AuthSnapshot {
  /** Full replacement: the engine drops anything not listed here. */
  tokens: { tokenHash: string /* hex sha256 */; userId: string; userName: string; expiresAt: Date }[];
  grants: { datasetEngineId: bigint; userId: string }[];
  /** Monotonic; stale snapshots are ignored by the engine. */
  generation: number;
}
export interface PolicySnapshot {
  datasetEngineId: bigint;
  maxEpsilonPerQueryMicro: bigint;
  autoApproveEpsilonMicro: bigint;
  defaultMaxGroups: number; // k
  defaultMaxRows: number; // m
  defaultEpsilonMicro: bigint;
  defaultDeltaPico: bigint;
  version: number;
}
/** Only the engine computes sqlHash. For us it's an opaque string that we hand back as is. */
export interface Approval {
  id: string;
  datasetEngineId: bigint;
  userId: string;
  sqlHash: string;
  expiresAt: Date;
}
export interface QueryReq {
  queryId: string;
  userId: string;
  datasetEngineId: bigint;
  sql: string;
  settings: { epsilonMicro?: bigint; deltaPico?: bigint; approvalId?: string };
}
export type QueryStatusName = 'OK' | 'REJECTED' | 'ERROR';
export interface ResultColumn { name: string; type: ColumnType }
export interface Mechanism {
  mechanism: string;
  aggregate: string;
  sensitivity: bigint;
  epsilonMicro: bigint;
  deltaPico: bigint;
  noiseScale: number;
  /** Half-width of the 95% confidence interval in output units. */
  ci95: number;
  /** Index of the result column the mechanism applies to, -1 if none. */
  outputColumn: number;
}
export interface EngineError {
  /** LDB01..LDB05 or a PostgreSQL SQLSTATE */
  sqlstate: string;
  message: string;
  hint?: string;
  /** Set for LDB03 */
  approvalId?: string;
  /** Set for LDB03 (computed by the engine) */
  sqlHash?: string;
}
export interface QueryResp {
  queryId: string;
  status: QueryStatusName;
  columns: ResultColumn[];
  /** Plain values: null, boolean, number (int64 as string when beyond 2^53), string. */
  rows: unknown[][];
  mechanisms: Mechanism[];
  epsilonSpentMicro: bigint;
  deltaSpentPico: bigint;
  epsilonRemainingMicro: bigint;
  notices: string[];
  error?: EngineError;
  /** Measured by the caller (wall clock of the call). */
  durationMs: number;
}
export interface ExplainResp {
  mechanisms: Mechanism[];
  epsilonCostMicro: bigint;
  deltaCostPico: bigint;
  epsilonRemainingMicro: bigint;
  deltaRemainingPico: bigint;
  requiresApproval: boolean;
  sqlHash: string;
  /** tau, 0 if no threshold selection */
  selectionThreshold: number;
  error?: EngineError;
}
export interface Budget {
  epsilonTotalMicro: bigint;
  epsilonSpentMicro: bigint;
  epsilonReservedMicro: bigint;
  deltaTotalPico: bigint;
  deltaSpentPico: bigint;
}
export interface ClusterStatus {
  nodes: { id: string; role: string; address: string; state: 'UP' | 'DOWN'; shards: number[]; lastSeenMs: number }[];
  datasets: bigint;
  queriesTotal: bigint;
}
export type EngineEventType =
  | 'QUERY_EXECUTED'
  | 'QUERY_REJECTED'
  | 'QUERY_FAILED'
  | 'APPROVAL_REQUESTED'
  | 'APPROVAL_USED'
  | 'IMPORT_PROGRESS';
export interface EngineEvent {
  seq: bigint;
  type: EngineEventType | string;
  tsMs: number;
  /** 0n when the event is not tied to a dataset */
  datasetEngineId: bigint;
  userId?: string;
  queryId?: string;
  approvalId?: string;
  sql?: string;
  sqlHash?: string;
  epsilonMicro?: bigint;
  deltaPico?: bigint;
  sqlstate?: string;
  message?: string;
  durationMs?: number;
  importJobId?: string;
  rows?: bigint;
}

export interface EngineClient {
  createDataset(req: CreateDatasetReq): Promise<CreateDatasetResp>;
  inferSchema(req: InferSchemaReq): Promise<InferSchemaResp>;
  startImport(req: StartImportReq): Promise<ImportJob>;
  getImportStatus(jobId: string): Promise<ImportJob>;
  pushAuth(snapshot: AuthSnapshot): Promise<void>;
  pushPolicy(snapshot: PolicySnapshot): Promise<void>;
  grantApproval(approval: Approval): Promise<void>;
  /** Engine-side rejections come back as `status` REJECTED/ERROR with `error`; transport failures throw. */
  executeQuery(req: QueryReq): Promise<QueryResp>;
  explainPrivacy(req: QueryReq): Promise<ExplainResp>;
  getBudget(datasetEngineId: bigint): Promise<Budget>;
  clusterStatus(): Promise<ClusterStatus>;
  /**
   * Events with seq > afterSeq, then live ones. This is a single attempt: it ends or throws when the
   * connection drops, and the consumer reconnects from its saved cursor. Events may repeat.
   */
  streamEvents(afterSeq: bigint, signal?: AbortSignal): AsyncIterable<EngineEvent>;
  /** Called every time the engine connection (re)becomes ready: a full auth+policy push is needed. */
  onReconnect(cb: () => void): void;
}
