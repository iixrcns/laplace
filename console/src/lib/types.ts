import type { OrgRole } from './roles';

/** BigInt budgets arrive as JSON numbers when safe, else as decimal strings. */
export type Big = number | string;

export interface Org {
  id: string;
  name: string;
  memberships: { userId: string; role: OrgRole }[];
}
export interface UserRow {
  id: string;
  email: string;
  isAdmin: boolean;
  blockedAt: string | null;
  createdAt: string;
}
export interface Policy {
  datasetId: string;
  maxEpsilonPerQuery: Big;
  autoApproveEpsilon: Big;
  defaultMaxGroups: number;
  defaultMaxRows: number;
  defaultEpsilonMicro: Big;
  version: number;
}
export interface Dataset {
  id: string;
  orgId: string;
  name: string;
  privacyUnit: string;
  epsilonTotalMicro: Big;
  deltaTotalPico: Big;
  shardCount: number;
  floatGranularity: string | number;
  status: string;
  createdAt: string;
  policy?: Policy | null;
}
export interface Budget {
  epsilonTotalMicro: Big;
  epsilonSpentMicro: Big;
  deltaTotalPico: Big;
  deltaSpentPico: Big;
  epsilonRemainingMicro: Big;
  deltaRemainingPico: Big;
}
export type ColumnType = 'BOOL' | 'INT64' | 'FLOAT64' | 'STRING' | 'DATE';
export const COLUMN_TYPES: ColumnType[] = ['BOOL', 'INT64', 'FLOAT64', 'STRING', 'DATE'];
export interface Column {
  id?: string;
  name: string;
  type: ColumnType;
  isPrivacyUnit: boolean;
  lowerBound: string | null;
  upperBound: string | null;
  /** JSON scalars typed by the column type (dates as "YYYY-MM-DD"); null = none */
  publicDomain: (string | number | boolean)[] | null;
}
export type ImportState = 'PENDING' | 'RUNNING' | 'DONE' | 'FAILED';
export interface Table {
  id: string;
  datasetId: string;
  name: string;
  rowCount?: Big | null;
  importStatus: ImportState;
  sourceUri?: string | null;
  columns: Column[];
}
export interface Grant {
  userId: string;
  grantedBy: string | null;
  user: { email: string };
}
export interface QueryLogRow {
  id: string;
  datasetId: string;
  userId: string;
  sqlText: string;
  epsilonCostMicro: Big;
  status: 'OK' | 'REJECTED' | 'ERROR';
  errorCode: string | null;
  durationMs: number | null;
  createdAt: string;
}
export type ApprovalStatus = 'PENDING' | 'APPROVED' | 'REJECTED' | 'USED' | 'EXPIRED';
export interface Approval {
  id: string;
  datasetId: string;
  analystId: string;
  sqlText: string;
  epsilonCostMicro: Big;
  deltaCostPico: Big;
  status: ApprovalStatus;
  comment: string | null;
  decidedAt: string | null;
  expiresAt: string | null;
  createdAt: string;
  dataset?: { name: string };
  analyst?: { email: string };
}
export interface ApiTokenRow {
  id: string;
  name: string;
  expiresAt: string;
  revokedAt: string | null;
  createdAt: string;
}
export interface AuditRow {
  id: string;
  ts: string;
  actorId: string | null;
  /** e-mail of the actor, for display; filters still take the user id */
  actorEmail?: string | null;
  action: string;
  datasetId: string | null;
  payload: unknown;
}
export interface ClusterStatus {
  nodes: { id: string; role?: string; address: string; state: 'UP' | 'DOWN' | 'DEGRADED'; shards: number[] }[];
}
/** One privacy mechanism of a query (engine Mechanism message). */
export interface Mechanism {
  mechanism: string;
  aggregate: string;
  sensitivity: Big;
  epsilonMicro: Big;
  deltaPico: Big;
  noiseScale: number;
  /** half-width of the 95% CI in output units */
  ci95: number;
  /** index of the result column it applies to, -1 if none */
  outputColumn: number;
}
export interface ExplainResult {
  mechanisms: Mechanism[];
  epsilonCostMicro: Big;
  deltaCostPico: Big;
  epsilonRemainingMicro?: Big;
  deltaRemainingPico?: Big;
  requiresApproval: boolean;
  sqlHash?: string;
  /** tau of threshold group selection, 0 = none */
  selectionThreshold?: number;
}
export interface OrgMember {
  userId: string;
  email: string;
  blocked: boolean;
  roles: OrgRole[];
}
export interface BudgetHistoryPoint {
  ts: string;
  queries: number;
  epsilonMicro: Big;
  /** cumulative epsilon spent up to and including this point */
  epsilonSpentMicro: Big;
}
export interface BudgetHistory {
  bucket: 'hour' | 'query';
  points: BudgetHistoryPoint[];
}
export interface AppConfig {
  enginePgHost: string;
  enginePgPort: number;
}
export interface WsEvents {
  'approval.requested': { id: string; datasetId: string; analystId: string; epsilonCostMicro: string };
  'approval.decided': { id: string; datasetId: string; analystId: string; decision: 'APPROVED' | 'REJECTED'; comment: string | null };
  'import.progress': { datasetId: string; table: string; state: ImportState; rows?: string };
  'query.executed': { queryId: string; datasetId: string; status: string; epsilonCostMicro?: string };
}
