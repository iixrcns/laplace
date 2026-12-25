import { Injectable } from '@nestjs/common';
import { createHash } from 'node:crypto';
import {
  Approval, AuthSnapshot, Budget, ClusterStatus, CreateDatasetReq, CreateDatasetResp, type EngineClient,
  EngineEvent, ExplainResp, ImportJob, InferSchemaReq, InferSchemaResp, Mechanism, PolicySnapshot, QueryReq,
  QueryResp, StartImportReq,
} from './engine-client';
import { uuidv7 } from '../common/hash';

/** What the real engine does: hash over canonical SQL and the query parameters (stub: trimmed SQL + epsilon). */
export function stubSqlHash(sql: string, epsilonMicro: bigint): string {
  return createHash('sha256').update(`${sql.trim().replace(/[;\s]+$/, '')}|${epsilonMicro}`).digest('hex');
}

interface DatasetState { total: bigint; deltaTotal: bigint; spent: bigint; deltaSpent: bigint }

/** In-memory EngineClient for development/tests. Enforces policy/budget roughly like the real engine. */
@Injectable()
export class EngineClientStub implements EngineClient {
  nextEngineId = 1n;
  datasets = new Map<bigint, DatasetState>();
  policies = new Map<bigint, PolicySnapshot>();
  approvals = new Map<string, Approval>();
  authSnapshot: AuthSnapshot | null = null;
  authPushes: AuthSnapshot[] = [];
  policyPushes: PolicySnapshot[] = [];
  jobs = new Map<string, ImportJob>();
  private events: EngineEvent[] = [];
  private waiters: (() => void)[] = [];
  private reconnectCbs: (() => void)[] = [];

  async createDataset(req: CreateDatasetReq): Promise<CreateDatasetResp> {
    const engineId = this.nextEngineId++;
    this.datasets.set(engineId, { total: req.epsilonTotalMicro, deltaTotal: req.deltaTotalPico, spent: 0n, deltaSpent: 0n });
    return { engineId };
  }

  async inferSchema(req: InferSchemaReq): Promise<InferSchemaResp> {
    if (!req.sourceUri) throw new Error('sourceUri required');
    return { columns: [{ name: 'id', type: 'INT64', isPrivacyUnit: true }, { name: 'value', type: 'FLOAT64', lowerBound: '0', upperBound: '100' }] };
  }

  async startImport(req: StartImportReq): Promise<ImportJob> {
    const job: ImportJob = { jobId: `job-${this.jobs.size + 1}`, state: 'DONE', rowsImported: 1000n, datasetEngineId: req.datasetEngineId, table: req.table };
    this.jobs.set(job.jobId, job);
    this.emit({ type: 'IMPORT_PROGRESS', datasetEngineId: req.datasetEngineId, importJobId: job.jobId, rows: 1000n });
    return job;
  }

  async getImportStatus(jobId: string): Promise<ImportJob> {
    const j = this.jobs.get(jobId);
    if (!j) throw new Error('unknown job');
    return j;
  }

  async pushAuth(snapshot: AuthSnapshot): Promise<void> {
    this.authSnapshot = snapshot;
    this.authPushes.push(snapshot);
  }

  async pushPolicy(snapshot: PolicySnapshot): Promise<void> {
    this.policies.set(snapshot.datasetEngineId, snapshot);
    this.policyPushes.push(snapshot);
  }

  async grantApproval(approval: Approval): Promise<void> {
    this.approvals.set(approval.id, approval);
  }

  private estimate(req: QueryReq): { eps: bigint; policy?: PolicySnapshot } {
    const policy = this.policies.get(req.datasetEngineId);
    return { eps: req.settings.epsilonMicro ?? policy?.defaultEpsilonMicro ?? 100_000n, policy };
  }

  private mechanisms(eps: bigint): Mechanism[] {
    const scale = 1_000_000 / Number(eps);
    return [{ mechanism: 'discrete laplace', aggregate: 'count(*)', sensitivity: 1n, epsilonMicro: eps, deltaPico: 0n, noiseScale: scale, ci95: scale * Math.log(20), outputColumn: 0 }];
  }

  private fail(req: QueryReq, sqlstate: string, message: string, extra: { hint?: string; approvalId?: string; sqlHash?: string } = {}, eps = 0n, status: 'REJECTED' | 'ERROR' = 'REJECTED'): QueryResp {
    const ds = this.datasets.get(req.datasetEngineId);
    this.emit({
      type: status === 'ERROR' ? 'QUERY_FAILED' : 'QUERY_REJECTED', datasetEngineId: req.datasetEngineId, userId: req.userId, queryId: req.queryId,
      sql: req.sql, sqlstate, message, epsilonMicro: eps, ...(extra.sqlHash ? { sqlHash: extra.sqlHash } : {}),
    });
    return {
      queryId: req.queryId, status, columns: [], rows: [], mechanisms: [], epsilonSpentMicro: 0n, deltaSpentPico: 0n,
      epsilonRemainingMicro: ds ? ds.total - ds.spent : 0n, notices: [], error: { sqlstate, message, ...extra }, durationMs: 1,
    };
  }

  async executeQuery(req: QueryReq): Promise<QueryResp> {
    const ds = this.datasets.get(req.datasetEngineId);
    if (!ds) return this.fail(req, 'XX000', 'unknown dataset', {}, 0n, 'ERROR');
    if (!/^\s*select\b/i.test(req.sql)) return this.fail(req, '42601', 'syntax error', { hint: 'only SELECT is supported' }, 0n, 'ERROR');
    const { eps, policy } = this.estimate(req);
    if (policy && eps > policy.maxEpsilonPerQueryMicro) return this.fail(req, 'LDB04', 'epsilon too large', { hint: `max is ${policy.maxEpsilonPerQueryMicro}` });
    if (ds.spent + eps > ds.total) return this.fail(req, 'LDB02', 'budget exhausted');
    if (policy && eps > policy.autoApproveEpsilonMicro) {
      const id = req.settings.approvalId;
      const hash = stubSqlHash(req.sql, eps);
      if (!id) {
        const approvalId = uuidv7();
        this.emit({ type: 'APPROVAL_REQUESTED', datasetEngineId: req.datasetEngineId, userId: req.userId, queryId: req.queryId, approvalId, sql: req.sql, sqlHash: hash, epsilonMicro: eps });
        return this.fail(req, 'LDB03', 'approval required', { approvalId, sqlHash: hash }, eps);
      }
      const a = this.approvals.get(id);
      const ok = a && a.userId === req.userId && a.datasetEngineId === req.datasetEngineId && a.sqlHash === hash && a.expiresAt > new Date();
      if (!ok) return this.fail(req, 'LDB05', 'approval invalid');
      this.approvals.delete(id);
      this.emit({ type: 'APPROVAL_USED', datasetEngineId: req.datasetEngineId, userId: req.userId, approvalId: id });
    }
    ds.spent += eps;
    this.emit({ type: 'QUERY_EXECUTED', datasetEngineId: req.datasetEngineId, userId: req.userId, queryId: req.queryId, sql: req.sql, epsilonMicro: eps, durationMs: 1 });
    return {
      queryId: req.queryId, status: 'OK', columns: [{ name: 'count', type: 'INT64' }], rows: [[42]], mechanisms: this.mechanisms(eps),
      epsilonSpentMicro: eps, deltaSpentPico: 0n, epsilonRemainingMicro: ds.total - ds.spent, notices: [], durationMs: 1,
    };
  }

  async explainPrivacy(req: QueryReq): Promise<ExplainResp> {
    const { eps, policy } = this.estimate(req);
    const ds = this.datasets.get(req.datasetEngineId);
    return {
      mechanisms: this.mechanisms(eps), epsilonCostMicro: eps, deltaCostPico: 0n,
      epsilonRemainingMicro: ds ? ds.total - ds.spent : 0n, deltaRemainingPico: ds ? ds.deltaTotal - ds.deltaSpent : 0n,
      requiresApproval: !!policy && eps > policy.autoApproveEpsilonMicro, sqlHash: stubSqlHash(req.sql, eps), selectionThreshold: 0,
    };
  }

  async getBudget(id: bigint): Promise<Budget> {
    const d = this.datasets.get(id);
    if (!d) throw new Error('unknown dataset');
    return { epsilonTotalMicro: d.total, epsilonSpentMicro: d.spent, epsilonReservedMicro: 0n, deltaTotalPico: d.deltaTotal, deltaSpentPico: d.deltaSpent };
  }

  async clusterStatus(): Promise<ClusterStatus> {
    return { nodes: [{ id: 'stub-1', role: 'coordinator', address: 'in-memory', state: 'UP', shards: [0], lastSeenMs: Date.now() }], datasets: BigInt(this.datasets.size), queriesTotal: 0n };
  }

  /** Test helper: inject an event as if emitted by the engine. */
  emit(e: Partial<EngineEvent> & Pick<EngineEvent, 'type' | 'datasetEngineId'>) {
    this.events.push({ tsMs: Date.now(), ...e, seq: BigInt(this.events.length + 1) });
    this.waiters.splice(0).forEach((w) => w());
  }

  triggerReconnect() {
    this.reconnectCbs.forEach((cb) => cb());
  }

  onReconnect(cb: () => void) {
    this.reconnectCbs.push(cb);
  }

  async *streamEvents(afterSeq: bigint, signal?: AbortSignal): AsyncIterable<EngineEvent> {
    let cursor = Number(afterSeq);
    while (!signal?.aborted) {
      while (cursor < this.events.length) yield this.events[cursor++];
      await new Promise<void>((resolve) => {
        this.waiters.push(resolve);
        signal?.addEventListener('abort', () => resolve(), { once: true });
      });
    }
  }
}
